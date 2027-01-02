// A dispatch spans at most eight consecutive positions of one sequence.
// Slots 0..23 are 8192-wide, slot 24 holds vocabulary scores.
struct QParams {
  uint n, pos, prev, k, m, x, y, mode, branch;
};
#define QARGS                                                                  \
  constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],            \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint i [[thread_index_in_threadgroup]],                                  \
      uint l [[thread_index_in_simdgroup]]
#define QW(N, T, B) device T *N [[buffer(B)]]
#define S(slot) (a + (slot) * (p.prev == 6656 ? 131072u : 65536u) + g.y * 8192)
inline float qs(float x) { return 1.f / (1.f + exp(-x)); }
inline float qr(float v, uint n) {
  return rsqrt(simd_sum(v) / float(n) + 1e-6f);
}

kernel void q4_embed(QARGS, QW(w, uint, 2), QW(sc, ushort, 3),
                     QW(b, ushort, 4)) {
  uint j = g.x * 128 + i, u = uint(S(23)[0]) * 2048 + j % 2048;
  S(0)[j] = float((w[u / 8] >> (4 * (u % 8))) & 15) * q_bf16(sc[u / 64]) +
        q_bf16(b[u / 64]);
}

inline float q4_value(device ushort *w, uint j, uint packed) {
  return packed == 1 ? ((device float *)w)[j] : q_bf16(w[j]);
}
kernel void q4_router(QARGS, QW(w, ushort, 2)) {
  uint row = g.x * 4 + i / 32;
  if (p.m == 1 && row != 0) return;
  float v = 0;
  for (uint j = l; j < 2048; j += 32)
    v += S(4)[j] * q4_value(w, row * 2048 + j, p.k);
  v = simd_sum(v);
  if (!l) {
    if (p.m == 1) S(14)[0] = v;
    else S(18)[row] = v;
  }
}

// Single-pass multi-token router (reads 1 MB router weights ONCE for all n tokens).
template <uint N>
inline void q4_router_tile(constant QParams &p, device float *a,
                           device ushort *w, uint row, uint l) {
  float v[N] = {};
  device float *x = a + 4 * 65536;
  uint base = row * 2048;
#pragma unroll 4
  for (uint j = l; j < 2048; j += 32) {
    float wv = q4_value(w, base + j, p.k);
#pragma unroll
    for (uint t = 0; t < N; ++t)
      v[t] += x[t * 8192 + j] * wv;
  }
#pragma unroll
  for (uint t = 0; t < N; ++t) {
    float s = simd_sum(v[t]);
    if (!l)
      a[18 * 65536 + t * 8192 + row] = s;
  }
}

kernel void q4_router_multi(QARGS, QW(w, ushort, 2)) {
  uint row = g.x * 4 + i / 32;
  if (p.n == 2) q4_router_tile<2>(p, a, w, row, l);
  else if (p.n == 3) q4_router_tile<3>(p, a, w, row, l);
  else if (p.n == 4) q4_router_tile<4>(p, a, w, row, l);
  else if (p.n == 5) q4_router_tile<5>(p, a, w, row, l);
  else if (p.n == 6) q4_router_tile<6>(p, a, w, row, l);
  else if (p.n == 7) q4_router_tile<7>(p, a, w, row, l);
  else q4_router_tile<8>(p, a, w, row, l);
}

// Fused q4_reduce + q4_add: avoids S(9) DRAM round-trip and 40 barriers/cycle.
kernel void q4_reduce_add(QARGS) {
  uint j = g.x * 128 + i;
  float v = qs(S(14)[0]) * S(15)[j];
  for (uint r = 0; r < 8; r++)
    v += S(19)[8 + r] * S(12)[g.y * 8192 + r * 2048 + j];
#pragma unroll
  for (uint s = 0; s < 4; ++s)
    S(0)[s * 2048 + j] += 2 * qs(0.25f * S(2)[256 + s]) * v;
}

// Fused q4_reduce + q4_add + q4_norm + FP16 stage into soaHalf (39 layers/cycle).
// Grid: (4, 8, 1) TGs x 128 threads (1 TG per 2048-elem stream x 8 rows).
kernel void q4_reduce_add_norm_f16(QARGS, QW(w, ushort, 2),
                                   device half *soaHalf [[buffer(3)]]) {
  uint start = g.x * 2048u;
  if (g.y >= p.n) {
    for (uint j = i; j < 2048u; j += 128u)
      soaHalf[g.y * 8192u + start + j] = half(0);
    return;
  }
  float scale = 2.f * qs(0.25f * S(2)[256u + g.x]);
  float gScale = qs(S(14)[0]);
  float rw[8];
#pragma unroll
  for (uint e = 0; e < 8u; ++e)
    rw[e] = S(19)[8u + e];
  float vals[16];
  float sumSq = 0.f;
  for (uint k = 0; k < 16u; ++k) {
    uint j = k * 128u + i;
    float v = gScale * S(15)[j];
#pragma unroll
    for (uint e = 0; e < 8u; ++e)
      v += rw[e] * a[12u * 65536u + g.y * 16384u + e * 2048u + j];
    float s0 = S(0)[start + j] + scale * v;
    S(0)[start + j] = s0;
    vals[k] = s0;
    sumSq += s0 * s0;
  }
  threadgroup float sm[4];
  float sgSum = simd_sum(sumSq);
  if (!l) sm[i >> 5] = sgSum;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float inv = rsqrt((sm[0] + sm[1] + sm[2] + sm[3]) / 2048.f + 1e-6f);
  for (uint k = 0; k < 16u; ++k) {
    uint j = k * 128u + i;
    float out = vals[k] * inv * q4_value(w, start + j, p.k);
    S(1)[start + j] = out;
    soaHalf[g.y * 8192u + start + j] = half(out);
  }
}

// Fused q4_add + q4_norm: updates S(0) and writes normalized S(1) in one pass.
kernel void q4_add_norm(QARGS, QW(w, ushort, 2)) {
  uint start = g.x * 2048;
  float scale = 2 * qs(0.25f * S(2)[256 + g.x]);
  float sum = 0;
  for (uint j = l; j < 2048; j += 32) {
    float v = S(0)[start + j] + scale * S(9)[j];
    S(0)[start + j] = v;
    sum += v * v;
  }
  float inv = qr(sum, 2048);
  for (uint j = l; j < 2048; j += 32)
    S(1)[start + j] = S(0)[start + j] * inv * q4_value(w, start + j, p.k);
}

// Fused q4_add + q4_norm + FP16 stage into soaHalf (eliminates gg_cast_f16_2d).
kernel void q4_add_norm_f16(QARGS, QW(w, ushort, 2),
                            device half *soaHalf [[buffer(3)]]) {
  uint start = g.x * 2048u;
  if (g.y >= p.n) {
    for (uint j = i; j < 2048; j += 128)
      soaHalf[g.y * 8192u + start + j] = half(0);
    return;
  }
  threadgroup float values[2048];
  threadgroup float factor;
  float scale = 2 * qs(0.25f * S(2)[256 + g.x]);
  for (uint j = i; j < 2048; j += 128) {
    float v = S(0)[start + j] + scale * S(9)[j];
    S(0)[start + j] = v;
    values[j] = v;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  // Keep the original 32-lane RMS reduction order for bitwise parity.
  if (i < 32) {
    float sum = 0;
    for (uint j = l; j < 2048; j += 32)
      sum += values[j] * values[j];
    float inv = qr(sum, 2048);
    if (!l) factor = inv;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint j = i; j < 2048; j += 128) {
    float out = values[j] * factor * q4_value(w, start + j, p.k);
    S(1)[start + j] = out;
    soaHalf[g.y * 8192u + start + j] = half(out);
  }
}
kernel void q4_top(QARGS) {
  float v[8];
  for (uint j = 0; j < 8; j++)
    v[j] = S(18)[32 * j + l];
  float sum = 0, peak = 0;
  for (uint r = 0; r < 8; r++) {
    float best = -INFINITY;
    uint idx = 0;
    for (uint j = 0; j < 8; j++)
      if (v[j] > best) {
        best = v[j];
        idx = j;
      }
    float mx = simd_max(best);
    uint id = simd_min(best == mx ? 32 * idx + l : 256u);
    if (!r)
      peak = mx;
    float weight = exp(mx - peak);
    sum += weight;
    if (!l) {
      S(19)[r] = float(id);
      S(19)[8 + r] = weight;
    }
    if (id % 32 == l)
      v[idx] = -INFINITY;
  }
  if (!l)
    for (uint j = 0; j < 8; j++)
      S(19)[8 + j] /= sum;
}
kernel void q4_act(QARGS) {
  uint j = g.x * 128 + i;
  if (p.prev == 5120 || p.prev == 6656) {
    uint ss = p.prev == 6656 ? 131072u : 65536u;
    uint ffn = p.prev == 6656 ? 19968u : 17408u;
    uint idx = g.y * ffn + j;
    float v = a[10 * ss + idx];
    a[10 * ss + idx] = v * qs(v) * a[13 * ss + idx];
  } else {
    float v = S(10)[j];
    S(10)[j] = v * qs(v) * S(11)[j];
  }
}
kernel void q4_act_f16(QARGS, device half *dst [[buffer(2)]]) {
  uint j = g.x * 128 + i;
  uint ss = p.prev == 6656 ? 131072u : 65536u;
  uint ffn = p.prev == 6656 ? 19968u : 17408u;
  uint idx = g.y * ffn + j;
  float v = a[10 * ss + idx];
  dst[idx] = half(v * qs(v) * a[13 * ss + idx]);
}
kernel void q4_reduce(QARGS) {
  uint j = g.x * 128 + i;
  float v = qs(S(14)[0]) * S(15)[j];
  for (uint r = 0; r < 8; r++)
    v += S(19)[8 + r] * S(12)[g.y * 8192 + r * 2048 + j];
  S(9)[j] = v;
}
kernel void q4_norm(QARGS, QW(w, ushort, 2)) {
  uint start = g.x * 2048;
  float sum = 0;
  for (uint j = l; j < 2048; j += 32) {
    float v = S(0)[start + j];
    sum += v * v;
  }
  float inv = qr(sum, 2048);
  for (uint j = l; j < 2048; j += 32)
    S(1)[start + j] = S(0)[start + j] * inv * q4_value(w, start + j, p.k);
}
kernel void q4_norm_f16(QARGS, QW(w, ushort, 2),
                        device half *soaHalf [[buffer(3)]]) {
  uint start = g.x * 2048;
  if (g.y < p.n) {
    float sum = 0;
    for (uint j = l; j < 2048; j += 32) {
      float v = S(0)[start + j];
      sum += v * v;
    }
    float inv = qr(sum, 2048);
    for (uint j = l; j < 2048; j += 32) {
      float out = S(0)[start + j] * inv * q4_value(w, start + j, p.k);
      S(1)[start + j] = out;
      soaHalf[g.y * 8192u + start + j] = half(out);
    }
  } else {
    for (uint j = l; j < 2048; j += 32)
      soaHalf[g.y * 8192u + start + j] = half(0);
  }
}
kernel void q4_low(QARGS) {
  float x = S(2)[i] * 0.25f;
  S(2)[i] = x * qs(x);
}
kernel void q4_low_f16(QARGS, device half *soaHalf [[buffer(2)]]) {
  if (g.y < p.n) {
    float x = S(2)[i] * 0.25f;
    float out = x * qs(x);
    S(2)[i] = out;
    soaHalf[g.y * 256u + i] = half(out);
  } else {
    soaHalf[g.y * 256u + i] = half(0);
  }
}
kernel void q4_mix(QARGS) {
  uint j = g.x * 128 + i;
  float v = 0;
  for (uint r = 0; r < 4; r++)
    v += S(1)[r * 2048 + j] * qs(S(3)[r * 2048 + j]);
  S(4)[j] = v * 0.25f;
}
kernel void q4_mix_f16(QARGS, device half *soaHalf [[buffer(2)]]) {
  uint j = g.x * 128 + i;
  if (g.y < p.n) {
    float v = 0;
    for (uint r = 0; r < 4; r++)
      v += S(1)[r * 2048 + j] * qs(S(3)[r * 2048 + j]);
    float out = v * 0.25f;
    S(4)[j] = out;
    soaHalf[g.y * 2048u + j] = half(out);
  } else {
    soaHalf[g.y * 2048u + j] = half(0);
  }
}
kernel void q4_add(QARGS) {
  uint j = g.x * 128 + i;
  S(0)[j] += 2 * qs(0.25f * S(2)[256 + j / 2048]) * S(9)[j % 2048];
}

// Packed 8-node verification tree helpers (bit 21 = tree mode, bits 0..20 = 7 x 3-bit parents).
inline uint tree_parent(uint branch, uint n, uint i) {
  if (i == 0u) return 0u;
  if (branch & 0x200000u) return (branch >> ((i - 1u) * 3u)) & 7u;
  if (branch && i + 1u == n) return branch - 1u;
  return i - 1u;
}
inline uint tree_depth(uint branch, uint n, uint i) {
  if (!(branch & 0x200000u))
    return (branch && i + 1u == n) ? branch : i;
  uint d = 0u, cur = i;
  while (cur != 0u && d < 8u) {
    cur = (branch >> ((cur - 1u) * 3u)) & 7u;
    d++;
  }
  return d;
}
inline uint tree_ancestor(uint branch, uint n, uint i, uint lag) {
  uint cur = i;
  for (uint s = 0u; s < lag; ++s)
    cur = tree_parent(branch, n, cur);
  return cur;
}

// Convolution input history is indexed by absolute position. Read the new
// block from scratch to avoid inter-threadgroup dependencies.
kernel void q4_conv(QARGS, QW(w, ushort, 2), QW(hist, float, 3)) {
  uint j = g.x * 128 + i;
  uint depth = tree_depth(p.branch, p.n, g.y);
  uint pos = p.pos + depth;
  hist[((p.pos + g.y) % 32) * 8192 + j] = S(5)[j];
  float v = 0;
  for (uint t = 0; t < 4; t++) {
    uint lag = (3 - t) * p.mode;
    if (pos >= lag)
      v += q4_value(w, j * 4 + t, p.k) *
           (lag <= depth
                ? a[5 * 65536 + tree_ancestor(p.branch, p.n, g.y, lag) * 8192 + j]
                : hist[((pos - lag) % 32) * 8192 + j]);
  }
  if (p.mode == 3)
    S(0)[j] += S(6)[j] + v * qs(v);
  else
    S(6)[j] = v * qs(v);
}
kernel void q4_conv_l2(QARGS, QW(w, ushort, 2), QW(hist, float, 3),
                       QW(al, ushort, 4), QW(dt, ushort, 5)) {
  uint j = g.x * 128 + i;
  uint depth = tree_depth(p.branch, p.n, g.y);
  uint pos = p.pos + depth;
  hist[((p.pos + g.y) % 32) * 8192 + j] = S(5)[j];
  float v = 0;
  for (uint t = 0; t < 4; t++) {
    uint lag = (3 - t);
    if (pos >= lag)
      v += q4_value(w, j * 4 + t, p.k) *
           (lag <= depth
                ? a[5 * 65536 + tree_ancestor(p.branch, p.n, g.y, lag) * 8192 + j]
                : hist[((pos - lag) % 32) * 8192 + j]);
  }
  float val = v * qs(v);
  if (g.x >= 32) {
    S(6)[j] = val;
    return;
  }
  threadgroup float sm[128];
  sm[i] = val;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (i < 32) {
    if (!l) {
      uint h = g.x;
      float z = S(8)[h] + q4_value(dt, h, p.k);
      S(8)[h] = exp(-exp(q4_value(al, h, p.k)) * (max(z, 0.f) + log(1.f + exp(-abs(z)))));
      S(16)[h] = qs(S(16)[h]);
    }
    float4 x = ((threadgroup float4 *)sm)[l];
    ((device float4 *)(S(6) + 128 * g.x))[l] =
        x * rsqrt(simd_sum(dot(x, x)) + 1e-6f) * (g.x < 16 ? rsqrt(128.f) : 1.f);
  }
}
kernel void q4_l2(QARGS, QW(al, ushort, 2), QW(dt, ushort, 3)) {
  if (!l) {
    uint h = g.x;
    float z = S(8)[h] + q4_value(dt, h, p.k);
    S(8)[h] = exp(-exp(q4_value(al, h, p.k)) * (max(z, 0.f) + log(1.f + exp(-abs(z)))));
    S(16)[h] = qs(S(16)[h]);
  }
  device float4 *v = (device float4 *)(S(6) + 128 * g.x);
  float4 x = v[l];
  v[l] =
      x * rsqrt(simd_sum(dot(x, x)) + 1e-6f) * (g.x < 16 ? rsqrt(128.f) : 1.f);
}
// Each SIMD group owns a complete recurrent state row, including all its
// checkpoints. Keep the primary path register-resident and reload only on
// branch switches.
kernel void q4_delta(QARGS, QW(state, float4, 2)) {
  uint row = g.x * 4 + i / 32, h = row / 128, idx = row * 32 + l;
  float4 s = p.pos ? state[p.prev * 131072 + idx] : float4(0);
  if (p.branch & 0x200000u) {
    uint curParent = 0u;
    for (uint t = 0u; t < p.n; ++t) {
      if (t > 0u) {
        uint par = tree_parent(p.branch, p.n, t);
        if (par != curParent)
          s = state[(par + 1u) * 131072 + idx];
      }
      device float *x = S(6) + 8192 * t;
      uint key = p.k == 1 ? h % 16 : h / 2;
      float4 q = ((device float4 *)x)[key * 32 + l],
             k = ((device float4 *)x)[512 + key * 32 + l];
      float4 next = s * S(8)[t * 8192 + h];
      next += k * ((x[4096 + row] - simd_sum(dot(next, k))) * S(16)[t * 8192 + h]);
      state[(t + 1u) * 131072 + idx] = next;
      s = next;
      curParent = t;
      float y = simd_sum(dot(next, q));
      if (!l)
        S(17)[t * 8192 + row] = y;
    }
    return;
  }
  // Visit the sibling before its peer without advancing the main state.
  for (uint step = 0; step < p.n; step++) {
    bool leaf = p.branch && step == p.branch;
    uint t = leaf ? p.n-1 : step - uint(p.branch && step > p.branch);
    device float *x = S(6) + 8192 * t;
    uint key = p.k == 1 ? h % 16 : h / 2;
    float4 q = ((device float4 *)x)[key * 32 + l],
           k = ((device float4 *)x)[512 + key * 32 + l];
    float4 next = s * S(8)[t * 8192 + h];
    next += k * ((x[4096 + row] - simd_sum(dot(next, k))) * S(16)[t * 8192 + h]);
    if (!leaf) s = next;
    if (!p.mode || t + 1 == p.n)
      state[(t + 1) * 131072 + idx] = next;
    float y = simd_sum(dot(next, q));
    if (!l)
      S(17)[t * 8192 + row] = y;
  }
}

inline float4 q4_bf16_expand(ushort4 u) {
  return float4(q_bf16(u.x), q_bf16(u.y), q_bf16(u.z), q_bf16(u.w));
}
inline ushort4 q4_bf16_pack(float4 v) {
  return ushort4(f32_to_bf16_u16(v.x), f32_to_bf16_u16(v.y),
                 f32_to_bf16_u16(v.z), f32_to_bf16_u16(v.w));
}

// Emit the current token from the FP32 update. Every verified child
// starts from its parent's BF16 checkpoint, just like a new decode call.
kernel void q4_delta_bf16(QARGS, QW(state, ushort4, 2)) {
  uint row = g.x * 4 + i / 32, h = row / 128, idx = row * 32 + l;
  float4 s = p.pos ? q4_bf16_expand(state[p.prev * 131072 + idx]) : float4(0);
  if (p.branch & 0x200000u) {
    for (uint t = 0u; t < p.n; ++t) {
      if (t > 0u) {
        uint par = tree_parent(p.branch, p.n, t);
        // A consecutive edge already has the rounded checkpoint in s.
        if (par + 1u != t)
          s = q4_bf16_expand(state[(par + 1u) * 131072 + idx]);
      }
      device float *x = S(6) + 8192 * t;
      uint key = p.k == 1 ? h % 16 : h / 2;
      float4 q = ((device float4 *)x)[key * 32 + l],
             k = ((device float4 *)x)[512 + key * 32 + l];
      float4 next = s * S(8)[t * 8192 + h];
      next += k * ((x[4096 + row] - simd_sum(dot(next, k))) * S(16)[t * 8192 + h]);
      ushort4 checkpoint = q4_bf16_pack(next);
      state[(t + 1u) * 131072 + idx] = checkpoint;
      s = q4_bf16_expand(checkpoint);
      float y = simd_sum(dot(next, q));
      if (!l)
        S(17)[t * 8192 + row] = y;
    }
    return;
  }
  for (uint step = 0; step < p.n; step++) {
    bool leaf = p.branch && step == p.branch;
    uint t = leaf ? p.n-1 : step - uint(p.branch && step > p.branch);
    device float *x = S(6) + 8192 * t;
    uint key = p.k == 1 ? h % 16 : h / 2;
    float4 q = ((device float4 *)x)[key * 32 + l],
           k = ((device float4 *)x)[512 + key * 32 + l];
    float4 next = s * S(8)[t * 8192 + h];
    next += k * ((x[4096 + row] - simd_sum(dot(next, k))) * S(16)[t * 8192 + h]);
    ushort4 checkpoint = q4_bf16_pack(next);
    if (!p.mode || t + 1 == p.n)
      state[(t + 1) * 131072 + idx] = checkpoint;
    if (!leaf)
      s = p.mode ? next : q4_bf16_expand(checkpoint);
    float y = simd_sum(dot(next, q));
    if (!l)
      S(17)[t * 8192 + row] = y;
  }
}
kernel void q4_gate(QARGS, QW(w, ushort, 2)) {
  uint base = g.x * 128;
  float sum = 0;
  for (uint j = l; j < 128; j += 32) {
    float v = S(17)[base + j];
    sum += v * v;
  }
  float inv = qr(sum, 128);
  for (uint j = l; j < 128; j += 32)
    S(17)[base + j] *= inv * q4_value(w, j, p.k) * qs(S(7)[base + j]);
}
kernel void q4_gate_f16(QARGS, QW(w, ushort, 2),
                        device half *soaHalf [[buffer(3)]]) {
  uint base = g.x * 128;
  if (g.y < p.n) {
    float sum = 0;
    for (uint j = l; j < 128; j += 32) {
      float v = S(17)[base + j];
      sum += v * v;
    }
    float inv = qr(sum, 128);
    for (uint j = l; j < 128; j += 32) {
      float out = S(17)[base + j] * (inv * q4_value(w, j, p.k) * qs(S(7)[base + j]));
      soaHalf[g.y * 4096u + base + j] = half(out);
    }
  } else {
    for (uint j = l; j < 128; j += 32)
      soaHalf[g.y * 4096u + base + j] = half(0);
  }
}

kernel void q4_ple(QARGS, QW(wk, ushort, 2), QW(wq, ushort, 3),
                   QW(wc, ushort, 4)) {
  uint start = g.x * 2048;
  float kk = 0, qq = 0, kq = 0;
  for (uint j = start + l; j < start + 2048; j += 32) {
    float k = S(5)[j], q = S(0)[j];
    kk += k * k;
    qq += q * q;
    kq += k * q * q4_value(wk, j, p.k) * q4_value(wq, j, p.k);
  }
  float score = simd_sum(kq) * qr(kk, 2048) * qr(qq, 2048) * rsqrt(2048.f);
  float gate = qs(sign(score) * sqrt(max(abs(score), 1e-6f)));
  float sum = 0;
  for (uint j = l; j < 2048; j += 32) {
    float v = gate * S(7)[j];
    S(6)[start + j] = v;
    sum += v * v;
  }
  float inv = qr(sum, 2048);
  for (uint j = start + l; j < start + 2048; j += 32)
    S(5)[j] = S(6)[j] * inv * q4_value(wc, j, p.k);
}
inline void q4_kv_store(device float *dst, uint j, float v, bool bf16) {
  if (bf16) ((device ushort *)dst)[j] = f32_to_bf16_u16(v);
  else dst[j] = v;
}
inline float q4_kv_read(device float *src, uint j, bool bf16) {
  return bf16 ? q_bf16(((device ushort *)src)[j]) : src[j];
}
kernel void q4_rope(QARGS, QW(wq, ushort, 2), QW(wk, ushort, 3),
                    QW(kv, float, 4)) {
  bool query = g.x < 16;
  uint pos = p.pos + g.y;
  device float *src = query ? S(5) + g.x * 512 : S(6) + (g.x - 16) * 256;
  bool narrow = !query && p.mode;
  uint base = query ? 0 : pos * 1024 + (g.x - 16) * 256;
  device float *dst = query ? src : kv;
  device ushort *w = query ? wq : wk;
  float sum = 0;
  for (uint j = l; j < 256; j += 32)
    sum += src[j] * src[j];
  float inv = qr(sum, 256);
  uint logical = p.pos + tree_depth(p.branch, p.n, g.y);
  float angle = float(logical) * pow(1e7f, -float(l) / 32.f);
  float u = src[l] * inv * q4_value(w, l, p.k),
        v = src[l + 32] * inv * q4_value(w, l + 32, p.k);
  q4_kv_store(dst, base + l, u * cos(angle) - v * sin(angle), narrow);
  q4_kv_store(dst, base + l + 32, v * cos(angle) + u * sin(angle), narrow);
  for (uint j = l + 64; j < 256; j += 32)
    q4_kv_store(dst, base + j, src[j] * inv * q4_value(w, j, p.k), narrow);
  if (!query)
    for (uint j = l; j < 256; j += 32)
      q4_kv_store(dst, base + 512 + j, S(7)[(g.x - 16) * 256 + j], narrow);
}
kernel void q4_attention(QARGS, QW(kv, float, 2)) {
  device float *q = S(5) + g.x * 512;
  threadgroup float scores[2048];
  uint depth = tree_depth(p.branch, p.n, g.y);
  uint anc[8];
  uint cur = g.y;
  for (int d = int(depth); d >= 0; --d) {
    anc[d] = cur;
    cur = tree_parent(p.branch, p.n, cur);
  }
  uint last = p.pos + depth;
  for (uint t = i / 32; t <= last; t += 8) {
    uint phys = t < p.pos ? t : p.pos + anc[t - p.pos];
    uint k = 1024 * phys + (g.x / 8) * 256;
    float sum = 0;
    for (uint j = l; j < 256; j += 32)
      sum += q4_kv_read(kv, k + j, p.mode) * q[j];
    sum = simd_sum(sum);
    if (!l)
      scores[t] = sum / 16;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float peak = -INFINITY;
  for (uint t = l; t <= last; t += 32)
    peak = max(peak, scores[t]);
  peak = simd_max(peak);
  float sum = 0, den = 0;
  for (uint t = 0; t <= last; t++) {
    uint phys = t < p.pos ? t : p.pos + anc[t - p.pos];
    float prob = exp(scores[t] - peak);
    sum += prob * q4_kv_read(kv, phys * 1024 + (g.x / 8) * 256 + 512 + i, p.mode);
    den += prob;
  }
  S(17)[g.x * 256 + i] = sum / den * qs(q[256 + i]);
}
kernel void q4_attention_f16(QARGS, QW(kv, float, 2),
                             device half *soaHalf [[buffer(3)]]) {
  if (g.y >= p.n) {
    soaHalf[g.y * 4096u + g.x * 256u + i] = half(0);
    return;
  }
  device float *q = S(5) + g.x * 512;
  threadgroup float scores[2048];
  uint depth = tree_depth(p.branch, p.n, g.y);
  uint anc[8];
  uint cur = g.y;
  for (int d = int(depth); d >= 0; --d) {
    anc[d] = cur;
    cur = tree_parent(p.branch, p.n, cur);
  }
  uint last = p.pos + depth;
  for (uint t = i / 32; t <= last; t += 8) {
    uint phys = t < p.pos ? t : p.pos + anc[t - p.pos];
    uint k = 1024 * phys + (g.x / 8) * 256;
    float sum = 0;
    for (uint j = l; j < 256; j += 32)
      sum += q4_kv_read(kv, k + j, p.mode) * q[j];
    sum = simd_sum(sum);
    if (!l)
      scores[t] = sum / 16;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float peak = -INFINITY;
  for (uint t = l; t <= last; t += 32)
    peak = max(peak, scores[t]);
  peak = simd_max(peak);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float localDen = 0.f;
  for (uint t = i; t <= last; t += 256) {
    float p0 = exp(scores[t] - peak);
    scores[t] = p0;
    localDen += p0;
  }
  threadgroup float smDen[8];
  float sgDen = simd_sum(localDen);
  if (!l) smDen[i >> 5] = sgDen;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float den = smDen[0] + smDen[1] + smDen[2] + smDen[3] +
              smDen[4] + smDen[5] + smDen[6] + smDen[7];
  float sum = 0.f;
  uint headOff = (g.x / 8) * 256 + 512 + i;
#pragma unroll 4
  for (uint t = 0; t < p.pos; t++)
    sum += scores[t] * q4_kv_read(kv, t * 1024 + headOff, p.mode);
  for (uint t = p.pos; t <= last; t++) {
    uint phys = p.pos + anc[t - p.pos];
    sum += scores[t] * q4_kv_read(kv, phys * 1024 + headOff, p.mode);
  }
  soaHalf[g.y * 4096u + g.x * 256u + i] = half(sum / den * qs(q[256 + i]));
}
// A first pass exposes enough threadgroups to stream the complete head.
// Each partial carries its original index so ties still prefer the lower ID.
kernel void q4_partials(QARGS) {
  uint row = g.x * 1024 + i;
  float best = -INFINITY;
  uint winner = 248320;
  for (uint j = row; j < min(p.k == 1 ? 248077u : 248320u, (g.x + 1) * 1024); j += 256) {
    float v = a[24 * 65536 + 248320 * g.y + j];
    if (v > best) {
      best = v;
      winner = j;
    }
  }
  float peak = simd_max(best);
  uint id = simd_min(best == peak ? winner : 248320u);
  if (!l) {
    uint offset = g.x * 8 + i / 32;
    S(18)[offset] = peak;
    S(18)[2048 + offset] = float(id);
  }
}

kernel void q4_best(QARGS) {
  threadgroup float vals[8];
  threadgroup uint ids[8];
  float top = -INFINITY;
  uint id = 248320;
  for (uint j = i; j < 243 * 8; j += 256) {
    float v = S(18)[j];
    uint candidate = uint(S(18)[2048 + j]);
    if (v > top || (v == top && candidate < id)) {
      top = v;
      id = candidate;
    }
  }
  float mx = simd_max(top);
  uint win = simd_min(top == mx ? id : 248320u);
  if (!l) {
    vals[i / 32] = mx;
    ids[i / 32] = win;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (i < 32) {
    float v = l < 8 ? vals[l] : -INFINITY;
    float best = simd_max(v);
    uint result = simd_min(l < 8 && v == best ? ids[l] : 248320u);
    if (!i)
      S(23)[1] = float(result);
  }
}

// Decode a pair of output rows once for every group of input positions.
// Products use FP32 for both single-token and block verification paths.
inline float4 q4_unpack(ushort w, float scale, float bias) {
  ushort4 mask(15, 240, 3840, 61440);
  float4 factor(1, 1.f / 16, 1.f / 256, 1.f / 4096);
  return fma(float4(ushort4(w) & mask), factor * scale, float4(bias));
}
// Dense projections use scratch slots. The vocabulary head (mode 3)
// writes vocabulary scores. Every N uses the same reduction order. An exact
// tile knows that all N positions are live and drops the per-row bounds test.
template <uint N, bool Exact = false>
inline void q4_tile(constant QParams &p, device float *a, uint3 g, uint i,
                    uint l, device uint *w, device ushort *sc,
                    device ushort *b) {
  uint row = g.x * 8 + 2 * (i / 32);
  if (row >= p.m)
    return;
  uint t0 = g.y * N;
  uint stride = p.k / 8;
  uint base = row * stride;
  uint next = row + 1 < p.m ? stride : 0;
  device float4 *src = (device float4 *)(a + p.x * 65536 + t0 * 8192);
  float2 acc[N] = {};
  for (uint j = base + l; j < base + stride; j += 32) {
    uint u = w[j], v = w[j + next];
    float2 scale = float2(q_bf16(sc[j / 8]), q_bf16(sc[(j + next) / 8]));
    float2 bias = float2(q_bf16(b[j / 8]), q_bf16(b[(j + next) / 8]));
    float4 u0 = q4_unpack(ushort(u), scale.x, bias.x);
    float4 u1 = q4_unpack(ushort(u >> 16), scale.x, bias.x);
    float4 v0 = q4_unpack(ushort(v), scale.y, bias.y);
    float4 v1 = q4_unpack(ushort(v >> 16), scale.y, bias.y);
#pragma unroll
    for (uint t = 0; t < N; t++) {
      if (!Exact && t0 + t >= p.n)
        break;
      device float4 *x = src + t * 2048 + (j - base) * 2;
      acc[t] +=
          float2(dot(u0, x[0]) + dot(u1, x[1]), dot(v0, x[0]) + dot(v1, x[1]));
    }
  }
  for (uint t = 0; t < N; t++) {
    if (!Exact && t0 + t >= p.n)
      break;
    float2 result = simd_sum(acc[t]);
    if (!l) {
      device float *dst = p.mode == 3 ? a + 24 * 65536 + (t0 + t) * 248320
                                      : a + p.y * 65536 + (t0 + t) * 8192;
      dst[row] = result.x;
      if (next)
        dst[row + 1] = result.y;
    }
  }
}
// Fixed expert shapes. One BF16 scale/bias pair covers every four lanes,
// so each lane can consume two words with the same affine parameters.
template <uint K, uint M>
inline void q4_expert(constant QParams &p, device float *a, uint3 g, uint i,
                      uint l, device uint *w, device ushort *sc,
                      device ushort *b) {
  uint row = g.x * 8 + (i / 32) * 2;
  uint expert = min(255u, uint(S(19)[g.z]));
  uint base = (expert * M + row) * (K / 16);
  device float4 *src = (device float4 *)(S(p.x) + (K == 512 ? g.z * K : 0));
  device uint2 *words = (device uint2 *)w;
  float2 acc = 0;
#pragma unroll
  for (uint j = 0; j < K / 512; j++) {
    uint offset = l + j * 32;
    uint first = base + offset, second = first + K / 16;
    uint2 u = words[first], v = words[second];
    float2 scale(q_bf16(sc[first / 4]), q_bf16(sc[second / 4]));
    float2 bias(q_bf16(b[first / 4]), q_bf16(b[second / 4]));
    float2 q = 0;
    float4 sum = 0;
#pragma unroll
    for (uint k = 0; k < 2; k++) {
      device float4 *x = src + offset * 4 + k * 2;
      sum += x[0] + x[1];
      q += float2(q_dot8_fast(u[k], x[0], x[1]), q_dot8_fast(v[k], x[0], x[1]));
    }
    acc = fma(q, scale, fma(float2(dot(sum, float4(1))), bias, acc));
  }
  float2 result = simd_sum(acc);
  if (!l) {
    device float *out = S(p.y) + (K == 512 ? g.y * 8192 : 0) + g.z * M + row;
    out[0] = result.x;
    out[1] = result.y;
  }
}

kernel void q4_expand(QARGS, QW(w, uint, 2), QW(sc, ushort, 3),
                      QW(b, ushort, 4)) {
  q4_expert<2048, 512>(p, a, g, i, l, w, sc, b);
}
kernel void q4_contract(QARGS, QW(w, uint, 2), QW(sc, ushort, 3),
                        QW(b, ushort, 4)) {
  q4_expert<512, 2048>(p, a, g, i, l, w, sc, b);
}
kernel void q4_single(QARGS, QW(w, uint, 2), QW(sc, ushort, 3),
                      QW(b, ushort, 4)) {
  q4_tile<1>(p, a, g, i, l, w, sc, b);
}
kernel void q4_multi(QARGS, QW(w, uint, 2), QW(sc, ushort, 3),
                     QW(b, ushort, 4)) {
  q4_tile<4>(p, a, g, i, l, w, sc, b);
}
kernel void q4_wide(QARGS, QW(w, uint, 2), QW(sc, ushort, 3),
                    QW(b, ushort, 4)) {
  q4_tile<8>(p, a, g, i, l, w, sc, b);
}
// Dispatch only with exactly N live positions, as a single row of tiles.
#define Q4_EXACT(N)                                                            \
  kernel void q4_exact##N(QARGS, QW(w, uint, 2), QW(sc, ushort, 3),            \
                          QW(b, ushort, 4)) {                                  \
    q4_tile<N, true>(p, a, g, i, l, w, sc, b);                                 \
  }
Q4_EXACT(2)
Q4_EXACT(3)
Q4_EXACT(4)
Q4_EXACT(5)
Q4_EXACT(6)
Q4_EXACT(7)
Q4_EXACT(8)
#undef Q4_EXACT

// DFlash2 uses its own KV, populated from projected target features. Mask
// positions overwrite the speculative suffix, never the accepted prefix.
kernel void q4_tap(QARGS) {
  uint j = g.x * 128 + i;
  a[21 * 65536 + g.y * 10240 + p.x * 2048 + j] = S(4)[j];
}
// N=0 takes the number of live positions from the parameters.
template <uint N>
inline void q4_bf_rows(constant QParams &p, device float *a, uint3 g, uint i,
                       uint l, device ushort4 *w) {
  uint live = min(N ? N : p.n, N ? N : 16u);
  uint row = g.x * 4 + i / 32;
  float acc[N ? N : 16] = {};
  uint ss = p.prev == 6656 ? 131072u : 65536u;
  uint stride = p.k > 8192 ? p.k : 8192;
  uint base = (p.k == 25600 || p.k == 33280) ? 24 : p.x;
  for (uint j = l; j < p.k / 4; j += 32) {
    float4 v = as_type<float4>(uint4(w[row * (p.k / 4) + j]) << 16);
    for (uint t = 0; t < live; t++) {
      device float4 *x = (device float4 *)(a + base * ss + t * stride);
      acc[t] += dot(v, x[j]);
    }
  }
  for (uint t = 0; t < live; t++) {
    float v = simd_sum(acc[t]);
    if (!l)
      a[p.y * ss + t * max(8192u, p.m) + row] = v;
  }
}
#define Q4_BF(name, N)                                                         \
  kernel void name(QARGS, QW(w, ushort4, 2)) {                                 \
    q4_bf_rows<N>(p, a, g, i, l, w);                                           \
  }
Q4_BF(q4_bf, 0)
Q4_BF(q4_bf2, 2)
Q4_BF(q4_bf3, 3)
Q4_BF(q4_bf4, 4)
Q4_BF(q4_bf5, 5)
Q4_BF(q4_bf6, 6)
Q4_BF(q4_bf7, 7)
Q4_BF(q4_bf8, 8)
#undef Q4_BF
kernel void q4_dn(QARGS, QW(w, ushort, 2)) {
  uint width = p.prev == 6656 ? 6656u : (p.prev == 5120 ? 5120u : 2048u);
  float v = 0;
  for (uint j = l; j < width; j += 32)
    v += S(p.x)[j] * S(p.x)[j];
  float inv = rsqrt(simd_sum(v) / float(width) + (p.prev == 6656 ? 1e-5f : 1e-6f));
  for (uint j = l; j < width; j += 32)
    S(p.y)[j] = S(p.x)[j] * inv * q_bf16(w[j]);
}
kernel void q4_dn_f16(QARGS, QW(w, ushort, 2), device half *dstHalf [[buffer(3)]]) {
  uint width = p.prev == 6656 ? 6656u : (p.prev == 5120 ? 5120u : 2048u);
  float v = 0;
  for (uint j = l; j < width; j += 32)
    v += S(p.x)[j] * S(p.x)[j];
  float inv = rsqrt(simd_sum(v) / float(width) + (p.prev == 6656 ? 1e-5f : 1e-6f));
  for (uint j = l; j < width; j += 32) {
    float out = S(p.x)[j] * inv * q_bf16(w[j]);
    S(p.y)[j] = out;
    dstHalf[g.y * width + j] = half(out);
  }
}
inline float q4_dc_value(device float *a, device ushort *w, uint3 g, uint j,
                         uint width, uint mode) {
  uint ss = width == 6656 ? 131072u : 65536u;
  uint offset = mode * 2 * width;
  device float *s2 = a + 2 * ss + g.y * 8192;
  device float *s1 = a + 1 * ss + g.y * 8192;
  float u = q_bf16(w[offset + j]) + s2[offset / 16 + j / 16];
  float v = q_bf16(w[offset + width + j]) + s2[offset / 16 + width / 16 + j / 16];
  return u * s1[j] + (g.y ? v * s1[int(j) - 8192] : 0.f);
}

kernel void q4_dc_f16(QARGS, QW(w, ushort, 2), device half *dst [[buffer(3)]]) {
  uint j = g.x * 128 + i;
  uint width = p.prev == 6656 ? 6656u : (p.prev == 5120 ? 5120u : 2048u);
  float y = q4_dc_value(a, w, g, j, width, 0);
  S(3)[j] = y;
  dst[g.y * width + j] = half(y);
}

kernel void q4_dc(QARGS, QW(w, ushort, 2)) {
  uint j = g.x * 128 + i;
  uint width = p.prev == 6656 ? 6656u : (p.prev == 5120 ? 5120u : 2048u);
  float y = q4_dc_value(a, w, g, j, width, p.mode);
  if (p.mode)
    S(0)[j] += y;
  else
    S(3)[j] = y;
}
kernel void q4_dr(QARGS, QW(wk, ushort, 2), QW(kv, float, 3),
                  QW(wq, ushort, 4)) {
  uint heads = (p.prev == 5120 || p.prev == 6656) ? 8u : 2u;
  bool query = g.x >= heads;
  uint pos = p.pos + g.y;
  device float *x = query ? S(5) + (g.x - heads) * 128 : S(6) + g.x * 128;
  device float *dst = query ? x : kv + pos * heads * 256 + g.x * 128;
  float sum = 0;
  for (uint j = l; j < 128; j += 32)
    sum += x[j] * x[j];
  float inv = rsqrt(simd_sum(sum) / 128.f + (p.prev == 6656 ? 1e-5f : 1e-6f));
  float theta = p.prev == 6656 ? 5e5f : 1e7f;
  device ushort *w = query ? wq : wk;
  for (uint j = l; j < 64; j += 32) {
    float angle = float(pos) * pow(theta, -float(j) / 64.f);
    float u = x[j] * inv * q_bf16(w[j]),
          v = x[j + 64] * inv * q_bf16(w[j + 64]);
    dst[j] = u * cos(angle) - v * sin(angle);
    dst[j + 64] = v * cos(angle) + u * sin(angle);
    if (!query) {
      dst[heads * 128 + j] = S(7)[g.x * 128 + j];
      dst[heads * 128 + 64 + j] = S(7)[g.x * 128 + 64 + j];
    }
  }
}
kernel void q4_da(QARGS, QW(kv, float, 2)) {
  device float *q = S(5) + g.x * 128;
  threadgroup float scores[2048];
  bool dense = (p.prev == 5120 || p.prev == 6656);
  uint last = p.pos + (dense ? p.n - 1 : g.y);
  uint stride = dense ? 2048 : 512;
  uint head = (g.x / (dense ? 4 : 8)) * 128;
  for (uint t = i / 32; t <= last; t += 4) {
    device float *k = kv + stride * t + head;
    float sum = 0;
    for (uint j = l; j < 128; j += 32)
      sum += k[j] * q[j];
    sum = simd_sum(sum);
    if (!l)
      scores[t] = sum * rsqrt(128.f);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float peak = -INFINITY;
  for (uint t = l; t <= last; t += 32)
    peak = max(peak, scores[t]);
  peak = simd_max(peak);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float localDen = 0.f;
  for (uint t = i; t <= last; t += 128) {
    float p0 = exp(scores[t] - peak);
    scores[t] = p0;
    localDen += p0;
  }
  threadgroup float smDen[4];
  float sgDen = simd_sum(localDen);
  if (!l) smDen[i >> 5] = sgDen;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float den = smDen[0] + smDen[1] + smDen[2] + smDen[3];
  float sum = 0.f;
  uint valOff = head + stride / 2 + i;
  for (uint t = 0; t <= last; t++)
    sum += scores[t] * kv[t * stride + valOff];
  S(8)[g.x * 128 + i] = sum / den;
}

// A candidate outside its shard's top 16 cannot reach the global top 16.
// Reduce each of 256 interleaved shards in one SIMD group. Slot 17 is
// unused by the proposal graph. Entries within each shard are sorted.
kernel void q4_shortlist(QARGS) {
  if (!g.y)
    return;
  uint ss = p.prev == 6656 ? 131072u : 65536u;
  device float *scores = a + 24 * ss + g.y * 248320;
  if (p.prev == 6656) {
    float v[25];
    for (uint j = 0; j < 25; j++) {
      uint id = (j * 32 + l) * 256 + g.x;
      v[j] = id < 202048u ? scores[id] : -INFINITY;
    }
    for (uint r = 0; r < 16; r++) {
      float best = -INFINITY;
      uint pick = 0;
      for (uint j = 0; j < 25; j++)
        if (v[j] > best) {
          best = v[j];
          pick = j;
        }
      float peak = simd_max(best);
      uint index = simd_min(best == peak ? pick * 32 + l : 800u);
      if (!l) {
        S(17)[r * 256 + g.x] = peak;
        S(17)[4096 + r * 256 + g.x] = float(index * 256 + g.x);
      }
      for (uint j = 0; j < 25; j++)
        if (index == j * 32 + l)
          v[j] = -INFINITY;
    }
    return;
  }
  float v[12];
#pragma unroll
  for (uint j = 0; j < 12; j++) {
    uint id = (j * 32 + l) * 256 + g.x;
    v[j] = id < 96064 ? scores[id] : -INFINITY;
  }
  for (uint r = 0; r < 16; r++) {
    float best = -INFINITY;
    uint pick = 0;
#pragma unroll
    for (uint j = 0; j < 12; j++)
      if (v[j] > best) {
        best = v[j];
        pick = j;
      }
    float peak = simd_max(best);
    uint index = simd_min(best == peak ? pick * 32 + l : 384u);
    if (!l) {
      S(17)[r * 256 + g.x] = peak;
      S(17)[4096 + r * 256 + g.x] = float(index * 256 + g.x);
    }
#pragma unroll
    for (uint j = 0; j < 12; j++)
      if (index == j * 32 + l)
        v[j] = -INFINITY;
  }
}

// Retain the strongest 16 candidates from the draft shortlist.
kernel void q4_candidates(QARGS) {
  if (!g.y)
    return;
  threadgroup float vals[8];
  threadgroup uint ids[8], winner;
  uint ss = p.prev == 6656 ? 131072u : 65536u;
  device float *scores = a + 24 * ss + g.y * 248320;
  bool sharded = p.prev >= 2048;
  uint limit = p.prev == 6656 ? 202048u : (sharded ? 96064u : 32768u);
  uint rank = i;
  float best = -INFINITY;
  uint id = 0;
  for (uint r = 0; r < 16; r++) {
    if (!r || (sharded ? (best > -INFINITY && id == winner) : (i == winner % 256))) {
      if (sharded) {
        best = S(17)[rank];
        id = uint(S(17)[4096 + rank]);
        rank += 256;
      } else {
        best = -INFINITY;
        for (uint j = i; j < limit; j += 256)
          if (scores[j] > best) {
            best = scores[j];
            id = j;
          }
      }
    }
    float mx = simd_max(best);
    uint win = simd_min(best == mx ? id : limit);
    if (!l) {
      vals[i / 32] = mx;
      ids[i / 32] = win;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (i < 32) {
      float v = l < 8 ? vals[l] : -INFINITY;
      float peak = simd_max(v);
      uint pick = simd_min(l < 8 && v == peak ? ids[l] : limit);
      if (!i) {
        winner = pick;
        S(18)[r] = float(p.prev == 6656 ? pick : (pick < 95744 ? pick : 248000 + pick - 95744));
        S(18)[16 + r] = peak;
      }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (!sharded && i == winner % 256)
      scores[winner] = -INFINITY;
    threadgroup_barrier(mem_flags::mem_device | mem_flags::mem_threadgroup);
  }
}
inline float q4_pair_score_2048(device float *a, QW(before, ushort, 2),
                                QW(after, ushort, 3), uint t, uint prevTok,
                                uint l) {
  device float *candidates = a + 18 * 65536 + t * 8192;
  uint index = l & 15;
  uint candidate = uint(candidates[index]);
  float partial = 0;
  for (uint j = l >> 4; j < 256; j += 2)
    partial += q_bf16(after[candidate * 256 + j]) *
               a[9 * 65536 + t * 8192 + j] *
               q_bf16(before[prevTok * 256 + j]);
  float edge = partial + simd_shuffle_xor(partial, 16);
  return l < 16 ? (candidates[16 + l] + edge) : -INFINITY;
}

inline float q4_pair_score_2048_i8(device float *a, device const uchar *before,
                                   device const uchar *after, uint t,
                                   uint prevTok, uint l) {
  device float *candidates = a + 18 * 65536 + t * 8192;
  uint index = l & 15;
  uint candidate = uint(candidates[index]);
  device const uchar *bRow = before + ulong(prevTok) * 260ul;
  device const uchar *aRow = after + ulong(candidate) * 260ul;
  float bScale = *(device const float *)(bRow + 256u);
  float aScale = *(device const float *)(aRow + 256u);
  device const char *bq = (device const char *)bRow;
  device const char *aq = (device const char *)aRow;
  float partial = 0.f;
  for (uint j = l >> 4; j < 256u; j += 2u)
    partial += float(aq[j]) * a[9 * 65536 + t * 8192 + j] * float(bq[j]);
  float edge = (partial + simd_shuffle_xor(partial, 16)) * (bScale * aScale);
  return l < 16 ? (candidates[16 + l] + edge) : -INFINITY;
}

kernel void q4_pair_i8(QARGS, device const uchar *before [[buffer(2)]],
                       device const uchar *after [[buffer(3)]]) {
  uint last = uint(S(23)[0]);
  uint n = min(p.n, 8u);
  float calScale = S(23)[3];
  if (!(calScale >= 0.30f && calScale <= 0.90f)) calScale = 0.52f;
  uint primTok[8];
  float primConf[8];
  uint altTok[8];
  float altConf[8];
  primTok[0] = last;
  primConf[0] = 1.f;
  for (uint i = 0; i < 8; ++i) { altTok[i] = 248320u; altConf[i] = 0.f; }
  float conf = 1.f;
  uint bestFork = 0u, secondFork = 0u;
  float bestAlt = 0.f, secondAlt = 0.f;
  for (uint t = 1u; t < n; ++t) {
    device float *candidates = S(18) + t * 8192;
    float v = q4_pair_score_2048_i8(a, before, after, t, last, l);
    float peak = simd_max(v);
    uint best = simd_min(v == peak && l < 16 ? uint(candidates[l]) : 248320u);
    best = min(248319u, best);
    float denom = simd_sum(exp(v - peak));
    float pBest = 1.f / denom;
    float nextConf = conf * pBest;
    primTok[t] = best;
    primConf[t] = nextConf;
    uint cid = l < 16 ? uint(candidates[l]) : 248320u;
    float runner = simd_max(cid != best ? v : -INFINITY);
    uint rtok = simd_min(cid != best && v == runner ? cid : 248320u);
    float rmass = conf * exp(runner - peak) / denom;
    if (rtok < 248077u) {
      altTok[t] = rtok;
      altConf[t] = rmass;
      if (rmass > bestAlt) {
        secondAlt = bestAlt; secondFork = bestFork;
        bestAlt = rmass; bestFork = t;
      } else if (rmass > secondAlt) {
        secondAlt = rmass; secondFork = t;
      }
    }
    last = best;
    conf = nextConf;
  }
  uint bTok[4];
  float bConf[4];
  uint bLen = 0u;
  if (bestFork > 0u && bestAlt >= 0.05f) {
    bTok[0] = altTok[bestFork];
    bConf[0] = bestAlt;
    bLen = 1u;
    uint aLast = bTok[0];
    float aConf = bConf[0];
    for (uint k = 1u; k < 4u && bestFork + k < n; ++k) {
      uint t = bestFork + k;
      device float *candidates = S(18) + t * 8192;
      float v = q4_pair_score_2048_i8(a, before, after, t, aLast, l);
      float peak = simd_max(v);
      uint best = simd_min(v == peak && l < 16 ? uint(candidates[l]) : 248320u);
      if (best >= 248077u) break;
      aConf /= simd_sum(exp(v - peak));
      bTok[bLen] = best;
      bConf[bLen] = aConf;
      bLen++;
      aLast = best;
    }
  }
  if (!l) {
    uint nodeTok[8], nodePar[8];
    uint primNode[8], altNode[4];
    nodeTok[0] = primTok[0];
    nodePar[0] = 0u;
    primNode[0] = 0u;
    uint cnt = 1u, pi = 1u, bi = 0u;
    bool sUsed = false;
    float cumE = 1.f;
    float rawMass = 0.f, bestRawMass = 0.f;
    // Compare expected tokens per unit of verification work. These
    // relative costs are fitted for paired expert reads (report §22).
    constexpr float rootCost = 42.2f, extraRow = 4.8f;
    float bestRate = 1.f / rootCost;
    uint bestCnt = 1u;
    while (cnt < n) {
      int pick = -1;
      float pickM = 0.f;
      if (pi < n && primTok[pi] < 248077u && primConf[pi] > pickM) {
        pick = 0; pickM = primConf[pi];
      }
      if (bi < bLen && (bi == 0u ? (pi > bestFork - 1u) : true) &&
          bConf[bi] > pickM) {
        pick = 1; pickM = bConf[bi];
      }
      if (!sUsed && secondFork > 0u && pi > secondFork - 1u &&
          altTok[secondFork] < 248077u && altConf[secondFork] > pickM) {
        pick = 2; pickM = altConf[secondFork];
      }
      if (pick < 0 || pickM < 0.02f) break;
      if (pick == 0) {
        nodeTok[cnt] = primTok[pi];
        nodePar[cnt] = primNode[pi - 1u];
        primNode[pi] = cnt;
        pi++;
      } else if (pick == 1) {
        nodeTok[cnt] = bTok[bi];
        nodePar[cnt] = bi == 0u ? primNode[bestFork - 1u] : altNode[bi - 1u];
        altNode[bi] = cnt;
        bi++;
      } else {
        nodeTok[cnt] = altTok[secondFork];
        nodePar[cnt] = primNode[secondFork - 1u];
        sUsed = true;
      }
      rawMass += pickM;
      cumE += pickM * calScale;
      cnt++;
      float cost = rootCost + extraRow * (cnt - 1u);
      float rate = cumE / cost;
      if (rate > bestRate) {
        bestRate = rate;
        bestCnt = cnt;
        bestRawMass = rawMass;
      }
    }
    bool linear = true;
    for (uint k = 1u; k < bestCnt; ++k) {
      S(23)[8192 * k + 1] = float(nodeTok[k]);
      if (nodePar[k] != k - 1u) linear = false;
    }
    uint mask = 0u;
    if (!linear) {
      mask = 0x200000u;
      for (uint k = 1u; k < bestCnt; ++k)
        mask |= (nodePar[k] & 7u) << ((k - 1u) * 3u);
    }
    S(23)[1] = float(bestCnt - 1u);
    S(23)[2] = float(mask);
    S(23)[4] = bestRawMass;
  }
}

kernel void q4_pair(QARGS, QW(before, ushort, 2), QW(after, ushort, 3)) {
  uint last = uint(S(23)[0]);
  if (p.prev == 2048) {
    // Phase 3+4 multi-branch tree + online-calibrated width-cost planner.
    // Measured Step 2 cycle cost curve (ms, target + draft + commit).
    uint n = min(p.n, 8u);
    const float kCost[9] = {0.f, 42.2f, 43.5f, 46.3f, 49.9f, 52.4f, 55.8f, 59.2f, 61.8f};
    float calScale = S(23)[3];
    if (!(calScale >= 0.30f && calScale <= 0.90f)) calScale = 0.52f;
    uint primTok[8];
    float primConf[8];
    uint altTok[8];
    float altConf[8];
    primTok[0] = last;
    primConf[0] = 1.f;
    for (uint i = 0; i < 8; ++i) { altTok[i] = 248320u; altConf[i] = 0.f; }
    float conf = 1.f;
    uint bestFork = 0u, secondFork = 0u;
    float bestAlt = 0.f, secondAlt = 0.f;
    for (uint t = 1u; t < n; ++t) {
      device float *candidates = S(18) + t * 8192;
      float v = q4_pair_score_2048(a, before, after, t, last, l);
      float peak = simd_max(v);
      uint best = simd_min(v == peak && l < 16 ? uint(candidates[l]) : 248320u);
      best = min(248319u, best);
      float denom = simd_sum(exp(v - peak));
      float pBest = 1.f / denom;
      float nextConf = conf * pBest;
      primTok[t] = best;
      primConf[t] = nextConf;
      uint cid = l < 16 ? uint(candidates[l]) : 248320u;
      float runner = simd_max(cid != best ? v : -INFINITY);
      uint rtok = simd_min(cid != best && v == runner ? cid : 248320u);
      float rmass = conf * exp(runner - peak) / denom;
      if (rtok < 248077u) {
        altTok[t] = rtok;
        altConf[t] = rmass;
        if (rmass > bestAlt) {
          secondAlt = bestAlt; secondFork = bestFork;
          bestAlt = rmass; bestFork = t;
        } else if (rmass > secondAlt) {
          secondAlt = rmass; secondFork = t;
        }
      }
      last = best;
      conf = nextConf;
    }
    // Score up to 3 continuation children under the best alternate parent.
    uint bTok[4];
    float bConf[4];
    uint bLen = 0u;
    if (bestFork > 0u && bestAlt >= 0.05f) {
      bTok[0] = altTok[bestFork];
      bConf[0] = bestAlt;
      bLen = 1u;
      uint aLast = bTok[0];
      float aConf = bConf[0];
      for (uint k = 1u; k < 4u && bestFork + k < n; ++k) {
        uint t = bestFork + k;
        device float *candidates = S(18) + t * 8192;
        float v = q4_pair_score_2048(a, before, after, t, aLast, l);
        float peak = simd_max(v);
        uint best = simd_min(v == peak && l < 16 ? uint(candidates[l]) : 248320u);
        if (best >= 248077u) break;
        aConf /= simd_sum(exp(v - peak));
        bTok[bLen] = best;
        bConf[bLen] = aConf;
        bLen++;
        aLast = best;
      }
    }
    if (!l) {
      uint nodeTok[8], nodePar[8];
      uint primNode[8], altNode[4];
      nodeTok[0] = primTok[0];
      nodePar[0] = 0u;
      primNode[0] = 0u;
      uint cnt = 1u, pi = 1u, bi = 0u;
      bool sUsed = false;
      float cumE = 1.f;
      float rawMass = 0.f, bestRawMass = 0.f;
      float bestRate = 1.f / kCost[1];
      uint bestCnt = 1u;
      while (cnt < n) {
        int pick = -1;
        float pickM = 0.f;
        if (pi < n && primTok[pi] < 248077u && primConf[pi] > pickM) {
          pick = 0; pickM = primConf[pi];
        }
        if (bi < bLen && (bi == 0u ? (pi > bestFork - 1u) : true) &&
            bConf[bi] > pickM) {
          pick = 1; pickM = bConf[bi];
        }
        if (!sUsed && secondFork > 0u && pi > secondFork - 1u &&
            altTok[secondFork] < 248077u && altConf[secondFork] > pickM) {
          pick = 2; pickM = altConf[secondFork];
        }
        if (pick < 0 || pickM < 0.02f) break;
        if (pick == 0) {
          nodeTok[cnt] = primTok[pi];
          nodePar[cnt] = primNode[pi - 1u];
          primNode[pi] = cnt;
          pi++;
        } else if (pick == 1) {
          nodeTok[cnt] = bTok[bi];
          nodePar[cnt] = bi == 0u ? primNode[bestFork - 1u] : altNode[bi - 1u];
          altNode[bi] = cnt;
          bi++;
        } else {
          nodeTok[cnt] = altTok[secondFork];
          nodePar[cnt] = primNode[secondFork - 1u];
          sUsed = true;
        }
        rawMass += pickM;
        cumE += pickM * calScale;
        cnt++;
        float rate = cumE / kCost[cnt];
        if (rate > bestRate) {
          bestRate = rate;
          bestCnt = cnt;
          bestRawMass = rawMass;
        }
      }
      bool linear = true;
      for (uint k = 1u; k < bestCnt; ++k) {
        S(23)[8192 * k + 1] = float(nodeTok[k]);
        if (nodePar[k] != k - 1u) linear = false;
      }
      uint mask = 0u;
      if (!linear) {
        mask = 0x200000u;
        for (uint k = 1u; k < bestCnt; ++k)
          mask |= (nodePar[k] & 7u) << ((k - 1u) * 3u);
      }
      S(23)[1] = float(bestCnt - 1u);
      S(23)[2] = float(mask);
      S(23)[4] = bestRawMass;
    }
    return;
  }
  if (p.prev == 6656) {
    // Provably optimal best-first 16-node tree planner for dense verification.
    // Maximizes E[accepted] = sum_{u in Tree} P(path to u) by always adding
    // the highest-probability valid child across all expanded nodes.
    uint ss = 131072u;
    uint n = min(p.n, 16u);
    threadgroup uint nodeTok[16];
    threadgroup uint nodePar[16];
    threadgroup uint nodeDepth[16];
    threadgroup float nodeProb[16];
    threadgroup uint childTok[16][8];
    threadgroup float childProb[16][8];
    threadgroup uint childNext[16];
    threadgroup uint childCnt[16];
    if (!l) {
      nodeTok[0] = last;
      nodePar[0] = 0u;
      nodeDepth[0] = 0u;
      nodeProb[0] = 1.f;
      for (uint u = 0u; u < 16u; ++u) {
        childNext[u] = 0u;
        childCnt[u] = 0u;
      }
    }
    simdgroup_barrier(mem_flags::mem_threadgroup);
    const float invT = 0.65f;
    // Helper lambda-style expansion of node `expNode` (scores its children at depth+1).
    uint expNode = 0u;
    uint cnt = 1u;
    while (true) {
      uint d = nodeDepth[expNode];
      uint t = d + 1u;
      if (t < n) {
        uint prevTok = nodeTok[expNode];
        float pProb = nodeProb[expNode];
        device float *candidates = a + 18u * ss + t * 8192u;
        uint index = l & 15u;
        uint cand = uint(candidates[index]);
        float partial = 0.f;
        for (uint j = l >> 4; j < 256u; j += 2u)
          partial += q_bf16(after[cand * 256u + j]) *
                     a[9u * ss + t * 8192u + j] *
                     q_bf16(before[prevTok * 256u + j]);
        float edge = partial + simd_shuffle_xor(partial, 16);
        float v = l < 16u ? (candidates[16u + l] + edge) : -INFINITY;
        float peak = simd_max(v);
        float denom = simd_sum(exp((v - peak) * invT));
        uint cid = l < 16u ? uint(candidates[l]) : 202048u;
        float rem = v;
        uint maxK = 8u;
        uint kWritten = 0u;
        for (uint rk = 0u; rk < maxK; ++rk) {
          float sc = simd_max(rem);
          uint rtok = simd_min(rem == sc ? cid : 202048u);
          if (rtok >= 202048u) break;
          if (rk == 0u || (peak - sc) < 6.0f) {
            float rprob = pProb * exp((sc - peak) * invT) / denom;
            if (!l) {
              childTok[expNode][kWritten] = rtok;
              childProb[expNode][kWritten] = rprob;
            }
            kWritten++;
          }
          if (cid == rtok) rem = -INFINITY;
        }
        if (!l) childCnt[expNode] = kWritten;
      }
      simdgroup_barrier(mem_flags::mem_threadgroup);
      if (cnt >= n) break;
      // Pick the highest-probability unexpanded child across all nodes 0..cnt-1.
      int bestU = -1;
      float bestP = -1.f;
      if (!l) {
        for (uint u = 0u; u < cnt; ++u) {
          uint ni = childNext[u];
          if (ni < childCnt[u] && childProb[u][ni] > bestP) {
            bestP = childProb[u][ni];
            bestU = int(u);
          }
        }
        if (bestU >= 0) {
          uint u = uint(bestU);
          uint ni = childNext[u]++;
          nodeTok[cnt] = childTok[u][ni];
          nodePar[cnt] = u;
          nodeDepth[cnt] = nodeDepth[u] + 1u;
          nodeProb[cnt] = childProb[u][ni];
        }
      }
      bestU = simd_broadcast_first(bestU);
      if (bestU < 0) break;
      expNode = cnt;
      cnt++;
      simdgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (!l) {
      bool linear = true;
      for (uint k = 1u; k < cnt; ++k) {
        S(23)[8192u * k + 1u] = float(nodeTok[k]);
        S(23)[8192u * k + 2u] = float(nodePar[k]);
        if (nodePar[k] != k - 1u) linear = false;
      }
      S(23)[1] = float(cnt - 1u);
      S(23)[2] = linear ? 0.f : 1.f;
    }
    return;
  }
  // Dense verification already pays for a 16-row tile. Keep low-mass
  // alternatives when they fit beside the seven prediction positions.
  uint vocab = p.prev == 6656 ? 202048u : 248320u;
  uint maxTok = p.prev == 6656 ? 202048u : 248077u;
  float confidence = 1.f;
  uint length = 0;
  for (uint t = 1; t < p.n; t++) {
    device float *candidates = S(18) + t * 8192;
    float v = -INFINITY;
    if (l < 16) {
      uint id = uint(candidates[l]);
      v = candidates[16 + l];
      for (uint j = 0; j < 256; j++)
        v += q_bf16(after[id * 256 + j]) * S(9)[t * 8192 + j] *
             q_bf16(before[last * 256 + j]);
    }
    float peak = simd_max(v);
    last = simd_min(v == peak && l < 16 ? uint(candidates[l]) : vocab);
    last = min(vocab - 1u, last);
    confidence /= simd_sum(exp(v - peak));
    float threshold = (t >= 8u) ? 0.05f : 0.005f;
    if (!l) S(23)[8192 * t + 2] = -1.f;
    if (confidence >= threshold) {
      length++;
      uint id = l < 16 ? uint(candidates[l]) : vocab;
      // Score siblings conditioned on the same primary prefix. Break ties
      // by token ID, then exclude that token from the next reduction.
      float remaining = id == last ? -INFINITY : v;
      for (uint rank = 0; rank < 3; ++rank) {
        float score = simd_max(remaining);
        uint token = simd_min(remaining == score ? id : vocab);
        float mass = confidence * exp(score - peak);
        if (!l) {
          S(23)[8192 * t + 2 + rank] = token < maxTok && mass >= 0.002f ? float(token) : -1.f;
          S(23)[8192 * t + 2 + 3 + rank] = mass;
        }
        if (id == token) remaining = -INFINITY;
      }
    }
    if (!l)
      S(23)[8192 * t + 1] = float(last);
  }
  if (!l) {
    S(23)[1] = float(length);
    S(23)[2] = 0.f;
  }
}

#undef S
#undef QW
#undef QARGS
