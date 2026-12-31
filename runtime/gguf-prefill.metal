// Dedicated Qwen4 batched linear prefill kernels (n = 9..256, interior chunks).
// Uses P_SLOT = 2097152 (256 * 8192 floats) in a lazily allocated prefillWork
// buffer, leaving the 8-row decode graph and its 14.24 MiB work buffer intact.
#define P_SLOT 2097152u
#define PS(slot) (a + (slot) * P_SLOT + g.y * 8192u)
#define QARGS                                                                  \
  constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],            \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint i [[thread_index_in_threadgroup]],                                  \
      uint l [[thread_index_in_simdgroup]]
#define QW(N, T, B) device T *N [[buffer(B)]]

kernel void q4_pre_router(QARGS, QW(w, ushort, 2)) {
  uint row = g.x * 4 + i / 32;
  if (p.m == 1 && row != 0)
    return;
  // Four tokens share each FP32 router weight. The 256-row scratch
  // always has space for the final group, even for a partial tile.
  uint first = g.y * 4;
  float4 v = 0;
  for (uint j = l; j < 2048; j += 32) {
    float weight = q4_value(w, row * 2048 + j, p.k);
    for (uint r = 0; r < 4; ++r)
      v[r] += a[4u * P_SLOT + (first + r) * 8192u + j] * weight;
  }
  v = simd_sum(v);
  if (!l) {
    uint base = (p.m == 1 ? 14u : 18u) * P_SLOT + row;
    for (uint r = 0; r < 4 && first + r < p.n; ++r)
      a[base + (first + r) * 8192u] = v[r];
  }
}

kernel void q4_pre_top(QARGS) {
  float v[8];
  for (uint j = 0; j < 8; j++)
    v[j] = PS(18)[32 * j + l];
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
      PS(19)[r] = float(id);
      PS(19)[8 + r] = weight;
    }
    if (id % 32 == l)
      v[idx] = -INFINITY;
  }
  if (!l)
    for (uint j = 0; j < 8; j++)
      PS(19)[8 + j] /= sum;
}

kernel void q4_pre_act(QARGS) {
  uint j = g.x * 128 + i;
  float v = PS(10)[j];
  PS(10)[j] = v * qs(v) * PS(11)[j];
}

kernel void q4_pre_reduce(QARGS) {
  uint j = g.x * 128 + i;
  float v = qs(PS(14)[0]) * PS(15)[j];
  device const float *down = a + 12u * P_SLOT + g.y * 16384u;
  for (uint r = 0; r < 8; r++)
    v += PS(19)[8 + r] * down[r * 2048u + j];
  PS(9)[j] = v;
}

kernel void q4_pre_norm(QARGS, QW(w, ushort, 2)) {
  uint start = g.x * 2048;
  float sum = 0;
  for (uint j = l; j < 2048; j += 32) {
    float v = PS(0)[start + j];
    sum += v * v;
  }
  float inv = qr(sum, 2048);
  for (uint j = l; j < 2048; j += 32)
    PS(1)[start + j] = PS(0)[start + j] * inv * q4_value(w, start + j, p.k);
}

kernel void q4_pre_low(QARGS) {
  float x = PS(2)[i] * 0.25f;
  PS(2)[i] = x * qs(x);
}

kernel void q4_pre_mix(QARGS) {
  uint j = g.x * 128 + i;
  float v = 0;
  for (uint r = 0; r < 4; r++)
    v += PS(1)[r * 2048 + j] * qs(PS(3)[r * 2048 + j]);
  PS(4)[j] = v * 0.25f;
}

kernel void q4_pre_add(QARGS) {
  uint j = g.x * 128 + i;
  PS(0)[j] += 2 * qs(0.25f * PS(2)[256 + j / 2048]) * PS(9)[j % 2048];
}

kernel void q4_pre_conv_eval(QARGS, QW(w, ushort, 2), QW(hist, float, 3)) {
  uint j = g.x * 128 + i;
  uint pos = p.pos + g.y;
  float v = 0;
  for (uint t = 0; t < 4; t++) {
    uint lag = (3 - t) * p.mode;
    if (pos >= lag)
      v += q4_value(w, j * 4 + t, p.k) *
           (lag <= g.y ? a[5u * P_SLOT + (g.y - lag) * 8192u + j]
                       : hist[((pos - lag) % 32u) * 8192u + j]);
  }
  if (p.mode == 3)
    PS(0)[j] += PS(6)[j] + v * qs(v);
  else
    PS(6)[j] = v * qs(v);
}

kernel void q4_pre_conv_commit(QARGS, QW(hist, float, 2)) {
  uint j = g.x * 128 + i;
  uint start = p.n > 32u ? p.n - 32u : 0u;
  uint t = start + g.y;
  if (t < p.n)
    hist[((p.pos + t) % 32u) * 8192u + j] = a[5u * P_SLOT + t * 8192u + j];
}

kernel void q4_pre_l2(QARGS, QW(al, ushort, 2), QW(dt, ushort, 3)) {
  if (!l) {
    uint h = g.x;
    float z = PS(8)[h] + q4_value(dt, h, p.k);
    PS(8)[h] = exp(-exp(q4_value(al, h, p.k)) *
                   (max(z, 0.f) + log(1.f + exp(-abs(z)))));
    PS(16)[h] = qs(PS(16)[h]);
  }
  device float4 *v = (device float4 *)(PS(6) + 128 * g.x);
  float4 x = v[l];
  v[l] = x * rsqrt(simd_sum(dot(x, x)) + 1e-6f) *
         (g.x < 16 ? rsqrt(128.f) : 1.f);
}

kernel void q4_pre_delta(QARGS, QW(state, float4, 2)) {
  uint row = g.x * 4 + i / 32, h = row / 128, idx = row * 32 + l;
  float4 s = p.pos ? state[p.prev * 131072u + idx] : float4(0);
  for (uint t = 0; t < p.n; t++) {
    device float *x = a + 6u * P_SLOT + 8192u * t;
    uint key = p.k == 1 ? h % 16 : h / 2;
    float4 q = ((device float4 *)x)[key * 32 + l],
           k = ((device float4 *)x)[512 + key * 32 + l];
    float4 next = s * a[8u * P_SLOT + t * 8192u + h];
    next += k * ((x[4096 + row] - simd_sum(dot(next, k))) *
                 a[16u * P_SLOT + t * 8192u + h]);
    s = next;
    float y = simd_sum(dot(next, q));
    if (!l)
      a[17u * P_SLOT + t * 8192u + row] = y;
  }
  state[1u * 131072u + idx] = s;
}

kernel void q4_pre_delta_bf16(QARGS, QW(state, ushort4, 2)) {
  uint row = g.x * 4 + i / 32, h = row / 128, idx = row * 32 + l;
  float4 s = p.pos ? q4_bf16_expand(state[p.prev * 131072u + idx]) : float4(0);
  for (uint t = 0; t < p.n; t++) {
    device float *x = a + 6u * P_SLOT + 8192u * t;
    uint key = p.k == 1 ? h % 16 : h / 2;
    float4 q = ((device float4 *)x)[key * 32 + l],
           k = ((device float4 *)x)[512 + key * 32 + l];
    float4 next = s * a[8u * P_SLOT + t * 8192u + h];
    next += k * ((x[4096 + row] - simd_sum(dot(next, k))) *
                 a[16u * P_SLOT + t * 8192u + h]);
    s = next;
    float y = simd_sum(dot(next, q));
    if (!l)
      a[17u * P_SLOT + t * 8192u + row] = y;
  }
  state[131072u + idx] = q4_bf16_pack(s);
}

kernel void q4_pre_gate(QARGS, QW(w, ushort, 2)) {
  uint base = g.x * 128;
  float sum = 0;
  for (uint j = l; j < 128; j += 32) {
    float v = PS(17)[base + j];
    sum += v * v;
  }
  float inv = qr(sum, 128);
  for (uint j = l; j < 128; j += 32)
    PS(17)[base + j] *= inv * q4_value(w, j, p.k) * qs(PS(7)[base + j]);
}

kernel void q4_pre_ple(QARGS, QW(wk, ushort, 2), QW(wq, ushort, 3),
                       QW(wc, ushort, 4)) {
  uint start = g.x * 2048;
  float kk = 0, qq = 0, kq = 0;
  for (uint j = start + l; j < start + 2048; j += 32) {
    float k = PS(5)[j], q = PS(0)[j];
    kk += k * k;
    qq += q * q;
    kq += k * q * q4_value(wk, j, p.k) * q4_value(wq, j, p.k);
  }
  float score = simd_sum(kq) * qr(kk, 2048) * qr(qq, 2048) * rsqrt(2048.f);
  float gate = qs(sign(score) * sqrt(max(abs(score), 1e-6f)));
  float sum = 0;
  for (uint j = l; j < 2048; j += 32) {
    float v = gate * PS(7)[j];
    PS(6)[start + j] = v;
    sum += v * v;
  }
  float inv = qr(sum, 2048);
  for (uint j = start + l; j < start + 2048; j += 32)
    PS(5)[j] = PS(6)[j] * inv * q4_value(wc, j, p.k);
}

kernel void q4_pre_rope(QARGS, QW(wq, ushort, 2), QW(wk, ushort, 3),
                        QW(kv, float, 4)) {
  bool query = g.x < 16;
  uint pos = p.pos + g.y;
  device float *src = query ? PS(5) + g.x * 512 : PS(6) + (g.x - 16) * 256;
  bool narrow = !query && p.mode;
  uint base = query ? 0 : pos * 1024 + (g.x - 16) * 256;
  device float *dst = query ? src : kv;
  device ushort *w = query ? wq : wk;
  float sum = 0;
  for (uint j = l; j < 256; j += 32)
    sum += src[j] * src[j];
  float inv = qr(sum, 256);
  float angle = float(pos) * pow(1e7f, -float(l) / 32.f);
  float u = src[l] * inv * q4_value(w, l, p.k),
        v = src[l + 32] * inv * q4_value(w, l + 32, p.k);
  q4_kv_store(dst, base + l, u * cos(angle) - v * sin(angle), narrow);
  q4_kv_store(dst, base + l + 32, v * cos(angle) + u * sin(angle), narrow);
  for (uint j = l + 64; j < 256; j += 32)
    q4_kv_store(dst, base + j, src[j] * inv * q4_value(w, j, p.k), narrow);
  if (!query)
    for (uint j = l; j < 256; j += 32)
      q4_kv_store(dst, base + 512 + j, PS(7)[(g.x - 16) * 256 + j], narrow);
}

kernel void q4_pre_attention(QARGS, QW(kv, float, 2)) {
  device float *q = PS(5) + g.x * 512;
  threadgroup float scores[2048];
  uint self = p.pos + g.y;
  for (uint t = i / 32; t <= self; t += 8) {
    uint k = 1024 * t + (g.x / 8) * 256;
    float sum = 0;
    for (uint j = l; j < 256; j += 32)
      sum += q4_kv_read(kv, k + j, p.mode) * q[j];
    sum = simd_sum(sum);
    if (!l)
      scores[t] = sum / 16;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float peak = -INFINITY;
  for (uint t = l; t <= self; t += 32)
    peak = max(peak, scores[t]);
  peak = simd_max(peak);
  float sum = 0, den = 0;
  for (uint t = 0; t <= self; t++) {
    float prob = exp(scores[t] - peak);
    sum += prob * q4_kv_read(kv, t * 1024 + (g.x / 8) * 256 + 512 + i, p.mode);
    den += prob;
  }
  PS(17)[g.x * 256 + i] = sum / den * qs(q[256 + i]);
}

kernel void q4_pre_tap(QARGS) {
  uint j = g.x * 128 + i;
  a[21u * P_SLOT + g.y * 10240u + p.x * 2048u + j] = PS(4)[j];
}

// One indirect grid row per 16 assignments. A popular expert can run
// on multiple groups. Each assignment writes its original token/rank.
kernel void gg_pre_routes(constant QParams &p [[buffer(0)]],
                          device float *a [[buffer(1)]],
                          device uint *indirect [[buffer(2)]],
                          uint e [[thread_index_in_threadgroup]]) {
  threadgroup atomic_uint counts[256], liveCount;
  threadgroup uint first[256];
  uint n = p.n * 8u;
  if (!e) atomic_store_explicit(&liveCount, 0u, memory_order_relaxed);
  atomic_store_explicit(&counts[e], 0u, memory_order_relaxed);
  threadgroup_barrier(mem_flags::mem_threadgroup);

  // At most 256 tokens with eight routes apiece, over 256 threads.
  uint expert[8], rank[8];
  for (uint j = e; j < n; j += 256u) {
    uint id = min(255u, uint(a[19u * P_SLOT + (j / 8u) * 8192u + (j & 7u)]));
    expert[j / 256u] = id;
    rank[j / 256u] = atomic_fetch_add_explicit(&counts[id], 1u, memory_order_relaxed);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  uint count = atomic_load_explicit(&counts[e], memory_order_relaxed);
  device uint *table = (device uint *)(a + 18u * P_SLOT);
  if (count) {
    uint tiles = (count + 15u) / 16u;
    uint base = atomic_fetch_add_explicit(&liveCount, tiles, memory_order_relaxed);
    first[e] = base;
    for (uint t = 0; t < tiles; ++t) {
      device uint *entry = table + (base + t) * 18u;
      entry[0] = e;
      entry[1] = min(count - t * 16u, 16u);
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint j = e; j < n; j += 256u) {
    uint k = rank[j / 256u];
    uint tile = first[expert[j / 256u]] + k / 16u;
    table[tile * 18u + 2u + k % 16u] = j;
  }
  if (!e) {
    uint live = atomic_load_explicit(&liveCount, memory_order_relaxed);
    // Vector: Gate/up (64, live, 1) @0; Down (256, live, 1) @16B
    // MPP:    Gate/up (4, live, 1)  @32B; Down (16, live, 1) @48B
    indirect[0] = 64u;
    indirect[1] = live;
    indirect[2] = 1u;
    indirect[3] = 0u;
    indirect[4] = 256u;
    indirect[5] = live;
    indirect[6] = 1u;
    indirect[7] = 0u;
    indirect[8] = 4u;
    indirect[9] = live;
    indirect[10] = 1u;
    indirect[11] = 0u;
    indirect[12] = 16u;
    indirect[13] = live;
    indirect[14] = 1u;
    indirect[15] = 0u;
    indirect[16] = 8u;
    indirect[17] = live;
    indirect[18] = 1u;
    indirect[19] = 0u;
  }
}

// Phase 0 route-trace bitmap recorder (zero cost when disabled).
// p.x = layer (0..39), p.k = slot stride (65536 decode / P_SLOT prefill).
kernel void gg_trace_routes(constant QParams &p [[buffer(0)]],
                            device float *a [[buffer(1)]],
                            device atomic_uint *bitmap [[buffer(2)]],
                            uint i [[thread_index_in_threadgroup]]) {
  uint n = p.n * 8u;
  for (uint j = i; j < n; j += 64u) {
    uint e = min(255u, uint(a[19u * p.k + (j / 8u) * 8192u + (j & 7u)]));
    uint bit = p.x * 256u + e;
    atomic_fetch_or_explicit(&bitmap[bit >> 5], 1u << (bit & 31u),
                             memory_order_relaxed);
  }
}

template <uint Type, bool Prepared = false>
inline void gg_pre_graph(constant QParams &p, device float *a,
                         device const uchar *w, uint3 g, uint row, uint lane) {
  device const float *x = a + p.x * P_SLOT;
  device float *y = a + p.y * P_SLOT;
  gg_tile<Type, 8, Prepared>(w, x, y, p.k, p.m, p.n, row, g.y * 8u, lane,
                             8192u, 8192u);
}

#define GG_PRE_GRAPH(T)                                                        \
  kernel void gg_pre_graph_##T(                                                \
      constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],        \
      device const uchar *w [[buffer(2)]],                                     \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint i [[thread_index_in_threadgroup]],                                  \
      uint l [[thread_index_in_simdgroup]]) {                                  \
    gg_pre_graph<T>(p, a, w, g, g.x * 4 + i / 32, l);                          \
  }
GG_PRE_GRAPH(8)
GG_PRE_GRAPH(11)
GG_PRE_GRAPH(12)
GG_PRE_GRAPH(13)
GG_PRE_GRAPH(14)
GG_PRE_GRAPH(20)
GG_PRE_GRAPH(21)
GG_PRE_GRAPH(23)
GG_PRE_GRAPH(30)
#undef GG_PRE_GRAPH

kernel void gg_pre_graph_p8(constant QParams &p [[buffer(0)]],
                            device float *a [[buffer(1)]],
                            device const uchar *w [[buffer(2)]],
                            uint3 g [[threadgroup_position_in_grid]],
                            uint i [[thread_index_in_threadgroup]],
                            uint l [[thread_index_in_simdgroup]]) {
  gg_pre_graph<8, true>(p, a, w, g, g.x * 4 + i / 32, l);
}

template <uint Type, uint K, uint M, uint N>
inline void gg_pre_expert_tile(device const uchar *w, device const float *x,
                               device float *y, device const uint *ids,
                               uint used, uint row, uint lane) {
  const uint stride = (256u / gg_width(Type)) * gg_stride(Type);
  const uint pitch = (K / 256u) * stride;
  w += ulong(row) * ulong(pitch);
  for (uint start = 0; start < used; start += N) {
    uint in[N], out[N];
    float2 acc[N] = {};
#pragma unroll
    for (uint t = 0; t < N; ++t) {
      uint id = ids[min(start + t, used - 1u)];
      in[t] = (id / 8u) * 8192u + (K == 512u ? (id & 7u) * 512u : 0u);
      out[t] = (id / 8u) * (K == 512u ? 16384u : 8192u) + (id & 7u) * M;
    }
#pragma unroll
    for (uint j = 0; j < K / 256u; ++j) {
      uint i, step;
      float4 u0, v0, u1, v1;
      gg_eight<Type>(w + j * stride, lane, i, step, u0, v0);
      gg_eight<Type>(w + j * stride + pitch, lane, i, step, u1, v1);
#pragma unroll
      for (uint t = 0; t < N; ++t) {
        device const float *src = x + in[t] + j * 256u + i;
        float4 lo = *(device const float4 *)src;
        float4 hi = *(device const float4 *)(src + step);
        acc[t] += float2(dot(u0, lo) + dot(v0, hi), dot(u1, lo) + dot(v1, hi));
      }
    }
#pragma unroll
    for (uint t = 0; t < N; ++t) {
      float2 val = simd_sum(acc[t]);
      if (!lane && start + t < used)
        *(device float2 *)(y + out[t] + row) = val;
    }
  }
}

template <uint Type>
inline void gg_pre_expert(constant QParams &p, device float *a,
                          device const uchar *w, uint3 g, uint row, uint lane) {
  device const uint *entry = (device const uint *)(a + 18u * P_SLOT) + g.y * 18u;
  uint expert = entry[0];
  uint used = entry[1];
  if (!used)
    return;
  device const uint *ids = entry + 2u;
  device const float *x = a + p.x * P_SLOT;
  device float *y = a + p.y * P_SLOT;
  ulong expertBytes = ulong(p.m) * ulong(p.k / gg_width(Type)) * ulong(gg_stride(Type));
  w += ulong(expert) * expertBytes;
  if (p.mode == 3) {
    if (used == 1)
      gg_pre_expert_tile<Type, 512, 2048, 1>(w, x, y, ids, used, row * 2, lane);
    else if (used == 2)
      gg_pre_expert_tile<Type, 512, 2048, 2>(w, x, y, ids, used, row * 2, lane);
    else if (used == 3)
      gg_pre_expert_tile<Type, 512, 2048, 3>(w, x, y, ids, used, row * 2, lane);
    else if (used == 4)
      gg_pre_expert_tile<Type, 512, 2048, 4>(w, x, y, ids, used, row * 2, lane);
    else
      gg_pre_expert_tile<Type, 512, 2048, 8>(w, x, y, ids, used, row * 2, lane);
  } else {
    if (used == 1)
      gg_pre_expert_tile<Type, 2048, 512, 1>(w, x, y, ids, used, row * 2, lane);
    else if (used == 2)
      gg_pre_expert_tile<Type, 2048, 512, 2>(w, x, y, ids, used, row * 2, lane);
    else if (used == 3)
      gg_pre_expert_tile<Type, 2048, 512, 3>(w, x, y, ids, used, row * 2, lane);
    else if (used == 4)
      gg_pre_expert_tile<Type, 2048, 512, 4>(w, x, y, ids, used, row * 2, lane);
    else
      gg_pre_expert_tile<Type, 2048, 512, 8>(w, x, y, ids, used, row * 2, lane);
  }
}

#define GG_PRE_EXPERT(T)                                                       \
  kernel void gg_pre_expert_##T(                                               \
      constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],        \
      device const uchar *w [[buffer(2)]],                                     \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint i [[thread_index_in_threadgroup]],                                  \
      uint l [[thread_index_in_simdgroup]]) {                                  \
    gg_pre_expert<T>(p, a, w, g, g.x * 4 + i / 32, l);                         \
  }
GG_PRE_EXPERT(8)
GG_PRE_EXPERT(11)
GG_PRE_EXPERT(12)
GG_PRE_EXPERT(13)
GG_PRE_EXPERT(14)
GG_PRE_EXPERT(20)
GG_PRE_EXPERT(21)
GG_PRE_EXPERT(23)
GG_PRE_EXPERT(30)
#undef GG_PRE_EXPERT

#if __METAL_VERSION__ >= 400 &&                                                \
    __has_include(<MetalPerformancePrimitives/MetalPerformancePrimitives.h>)
template <uint T, uint K, uint M>
inline void gg_pre_expert_mpp_impl(device const uchar *w, device float *a,
                                   threadgroup half *tgX, uint xSlot,
                                   uint ySlot, uint3 g, uint tid, uint sg,
                                   uint l) {
  device const uint *entry =
      (device const uint *)(a + 18u * P_SLOT) + g.y * 18u;
  uint expert = entry[0];
  uint used = entry[1];
  if (!used)
    return;
  device const uint *ids = entry + 2u;
  device const float *x = a + xSlot * P_SLOT;
  device float *y = a + ySlot * P_SLOT;
  constexpr uint size = T == 12   ? 144
                        : T == 13 ? 176
                        : T == 14 ? 210
                                  : 136;
  constexpr uint pitch = (K / 256u) * size;
  w += ulong(expert) * ulong(M) * ulong(pitch);
  uint row = g.x * 128u + sg * 32u;
  uint r = ((l >> 1) & 3u) + ((l >> 2) & 4u);
  uint c = (l & 1u) + ((l >> 2) & 2u);
  constexpr auto desc =
      matmul2d_descriptor(16, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(tgX + p, extents<int, 16, 16>(), array<int, 2>{1, 256});
  };
  auto a0 = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, a0, b);

  for (uint start = 0; start < used; start += 16u) {
    uint batch = min(16u, used - start);
#pragma unroll
    for (uint t = 0; t < acc.get_capacity(); t++)
      acc[t] = 0;
    for (uint col = 0; col < K; col += 256u) {
      for (uint idx = tid; idx < 1024u; idx += 128u) {
        uint t = idx >> 6;
        uint c4 = idx & 63u;
        half4 h = half4(0);
        if (t < batch) {
          uint id = ids[start + t];
          uint inOff = (id / 8u) * 8192u + (K == 512u ? (id & 7u) * 512u : 0u);
          h = half4(*(device const float4 *)(x + inOff + col + c4 * 4u));
        }
        *(threadgroup half4 *)(tgX + t * 256u + c4 * 4u) = h;
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);

      uint2 iqHeader[4];
      if constexpr (T == 23) {
#pragma unroll
        for (uint z = 0; z < 4; ++z) {
          uint out = 8 * z + r;
          device const uchar *header =
              w + (row + out) * pitch + (col / 256u) * size;
          iqHeader[z] = uint2(*(device const packed_uint2 *)header);
        }
      }
      for (uint j = 0; j < 8u; ++j) {
        auto second =
            op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
        for (uint z = 0; z < 4; ++z) {
          uint out = 8 * z + r;
          device const uchar *meta =
              w + (row + out) * pitch + (col / 256u) * size;
          if constexpr (T == 23) {
            uint v = (iqHeader[z].y >> (4 * j)) & 15;
            uint h = (iqHeader[z].x >> (16 + 2 * j)) & 3;
            float scale =
                float(as_type<half2>(iqHeader[z].x).x) * (int(v | (h << 4)) - 32);
            uchar4 codes = ((device const uchar4 *)(meta + 8))[j * 4 + c];
#pragma unroll
            for (uint k = 0; k < 4; k++) {
              float2 pair = float2(gg_pairs[codes[k]]) * scale;
              b[4 * z + k] = half(pair.x);
              second[4 * z + k] = half(pair.y);
            }
          } else if constexpr (T == 14) {
            float d = gg_half(meta + 208);
            float scale = d * (int(meta[192 + j * 2] ^ 128) - 128);
            float upperScale = d * (int(meta[193 + j * 2] ^ 128) - 128);
            auto low = (device const uchar2 *)(meta + (j / 4) * 64 +
                                               (j & 1) * 32 + c * 4);
            auto high =
                (device const uchar2 *)(meta + 128 + (j / 4) * 32 + c * 4);
            ushort4 lo, hi;
            for (uint h = 0; h < 2; h++) {
              ushort4 av = ushort4(uchar4(low[h * 8], low[h * 8 + 1]));
              ushort4 dv = ushort4(uchar4(high[h * 8], high[h * 8 + 1]));
              ushort4 vv = ((av >> (4 * ((j / 2) & 1))) & 15) |
                           (((dv >> (2 * (j % 4))) & 3) << 4);
              if (h)
                hi = vv - 32;
              else
                lo = vv - 32;
            }
#pragma unroll
            for (uint k = 0; k < 4; k++) {
              b[4 * z + k] = half(float(short(lo[k])) * scale);
              second[4 * z + k] = half(float(short(hi[k])) * upperScale);
            }
          } else {
            uint4 header = uint4(*(device const packed_uint4 *)meta);
            float2 factors = float2(as_type<half2>(header.x));
            uint shift = 8 * (j & 3);
            uint sc = header.y >> shift, mn = header.z >> shift;
            uint extra = header.w >> shift;
            if (j < 4) {
              sc &= 63;
              mn &= 63;
            } else {
              sc = (extra & 15) | ((sc & 192) >> 2);
              mn = ((extra >> 4) & 15) | ((mn & 192) >> 2);
            }
            float scale = factors.x * sc;
            float bias = factors.y * mn;
            device const uchar *src = meta + (T == 12 ? 16 : 48);
            uint idx = (j / 2) * 8 + c;
            ushort4 lo =
                (ushort4(((device const uchar4 *)src)[idx]) >> (4 * (j % 2))) &
                15;
            ushort4 hi = (ushort4(((device const uchar4 *)src)[idx + 4]) >>
                          (4 * (j % 2))) &
                         15;
            if constexpr (T == 13) {
              lo |= ((ushort4(((device const uchar4 *)(meta + 16))[c]) >> j) &
                     1)
                    << 4;
              hi |=
                  ((ushort4(((device const uchar4 *)(meta + 16))[c + 4]) >> j) &
                   1)
                  << 4;
            }
#pragma unroll
            for (uint k = 0; k < 4; k++) {
              b[4 * z + k] = half(float(short(lo[k])) * scale - bias);
              second[4 * z + k] = half(float(short(hi[k])) * scale - bias);
            }
          }
        }
        auto s0 = left(j * 32u);
        auto s1 = left(j * 32u + 16u);
        op.run(s0, b, acc);
        op.run(s1, second, acc);
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);
    }
#pragma unroll
    for (uint halfRow = 0; halfRow < 2; ++halfRow) {
      uint localRow = r + halfRow * 8u;
      if (localRow >= batch)
        continue;
      uint id = ids[start + localRow];
      uint outOff = (id / 8u) * (K == 512u ? 16384u : 8192u) + (id & 7u) * M;
#pragma unroll
      for (uint t = 0; t < 2; t++) {
        float4 val;
#pragma unroll
        for (uint k = 0; k < 4; k++)
          val[k] = acc[t * 8 + halfRow * 4 + k];
        *(device float4 *)(y + outOff + row + 16u * t + 4u * c) = val;
      }
    }
  }
}

#define GG_PRE_EXPERT_MPP(T)                                                   \
  kernel void gg_pre_expert_mpp_##T(                                           \
      constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],        \
      device const uchar *w [[buffer(2)]],                                     \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint i [[thread_index_in_threadgroup]],                                  \
      uint l [[thread_index_in_simdgroup]]) {                                  \
    threadgroup half tgX[16 * 256];                                            \
    if (p.mode == 3)                                                           \
      gg_pre_expert_mpp_impl<T, 512, 2048>(w, a, tgX, p.x, p.y, g, i, i / 32,  \
                                           l);                                 \
    else                                                                       \
      gg_pre_expert_mpp_impl<T, 2048, 512>(w, a, tgX, p.x, p.y, g, i, i / 32,  \
                                           l);                                 \
  }
GG_PRE_EXPERT_MPP(12)
GG_PRE_EXPERT_MPP(13)
GG_PRE_EXPERT_MPP(14)
GG_PRE_EXPERT_MPP(23)
#undef GG_PRE_EXPERT_MPP
#endif

// A live expert owns up to eight routes. Issue pairs independently so
// popular experts do not hold up the last threadgroups of a projection.
// Slot 18 starts with 64 ten-word expert records for the other kernels.
inline device uint4 *gg_route_pairs(device float *a) {
  return (device uint4 *)(a + 18u * 65536u + 64u * 10u);
}

inline void gg_emit_pairs(device float *a, device const uint *entry,
                          threadgroup atomic_uint *batches) {
  uint count = entry[1];
  uint first = atomic_fetch_add_explicit(batches, (count + 1u) / 2u, memory_order_relaxed);
  for (uint j = 0; j < count; j += 2u) {
    uint used = min(2u, count - j);
    gg_route_pairs(a)[first++] = uint4(entry[0], used, entry[2 + j],
                                       used == 2u ? entry[3 + j] : 0u);
  }
}

// Each indirect dispatch occupies one aligned 16-byte record.
inline void gg_route_grids(device uint *indirect, uint live, uint pairs) {
  device uint4 *grid = (device uint4 *)indirect;
  grid[0] = uint4(64, live, 1, 0);
  grid[1] = uint4(128, live, 1, 0);
  grid[2] = uint4(4, live, 1, 0);
  grid[3] = uint4(16, live, 1, 0);
  grid[4] = uint4(8, live, 1, 0);
  grid[5] = uint4(16, pairs, 1, 0);
}

// Compact indirect routing and expert dispatch for decode (n = 3..8).
// Eliminates empty duplicate-route threadgroups while preserving exact FP32
// dot order of gg_routed. Uses slot 18 with stride 10 uints per live expert:
// [expert_id, count, id_0, ..., id_{count-1}].
kernel void gg_routes_compact(constant QParams &p [[buffer(0)]],
                              device float *a [[buffer(1)]],
                              device uint *indirect [[buffer(2)]],
                              uint i [[thread_index_in_threadgroup]]) {
  threadgroup uint ids[64];
  threadgroup atomic_uint liveCount, batches;
  uint n = p.n * 8u;
  if (!i) {
    atomic_store_explicit(&batches, 0u, memory_order_relaxed);
    atomic_store_explicit(&liveCount, 0u, memory_order_relaxed);
  }
  if (i < n)
    ids[i] = min(255u, uint(a[19u * 65536u + (i / 8u) * 8192u + (i & 7u)]));
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (i < n) {
    bool first = true;
    for (uint j = 0; j < i; ++j)
      if (ids[i] == ids[j]) {
        first = false;
        break;
      }
    if (first) {
      uint idx = atomic_fetch_add_explicit(&liveCount, 1u, memory_order_relaxed);
      device uint *entry = (device uint *)(a + 18u * 65536u) + idx * 10u;
      entry[0] = ids[i];
      uint count = 0;
      for (uint j = i; j < n && count < 8u; ++j)
        if (ids[i] == ids[j])
          entry[2u + count++] = j;
      entry[1] = count;
      gg_emit_pairs(a, entry, &batches);
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (!i)
    gg_route_grids(indirect, atomic_load_explicit(&liveCount, memory_order_relaxed),
                   atomic_load_explicit(&batches, memory_order_relaxed));
}

// Fused q4_top + gg_routes_compact: 1 TG of 256 threads (8 simdgroups, 1/token).
// Reads router logits from slot 18, writes top-8 IDs + weights to slot 19,
// compacts unique experts directly into slot 18, and writes decodeIndirect.
kernel void gg_top_compact(constant QParams &p [[buffer(0)]],
                           device float *a [[buffer(1)]],
                           device uint *indirect [[buffer(2)]],
                           uint i [[thread_index_in_threadgroup]],
                           uint l [[thread_index_in_simdgroup]],
                           uint sg [[simdgroup_index_in_threadgroup]]) {
  // Each expert has one four-bit rank per token. Zero means absent.
  // Each token selects an expert at most once and owns its own nibble.
  threadgroup atomic_uint ranks[256];
  atomic_store_explicit(ranks + i, 0u, memory_order_relaxed);
  threadgroup atomic_uint liveCount, batches;
  if (!i) {
    atomic_store_explicit(&batches, 0u, memory_order_relaxed);
    atomic_store_explicit(&liveCount, 0u, memory_order_relaxed);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg < p.n) {
    device float *s18 = a + 18u * 65536u + sg * 8192u;
    device float *s19 = a + 19u * 65536u + sg * 8192u;
    float v[8];
#pragma unroll
    for (uint j = 0; j < 8u; ++j)
      v[j] = s18[32u * j + l];
    float sum = 0.f, peak = 0.f;
    for (uint r = 0; r < 8u; ++r) {
      float best = -INFINITY;
      uint idx = 0u;
#pragma unroll
      for (uint j = 0; j < 8u; ++j) {
        if (v[j] > best) {
          best = v[j];
          idx = j;
        }
      }
      float mx = simd_max(best);
      uint id = simd_min(best == mx ? 32u * idx + l : 256u);
      if (!r) peak = mx;
      float weight = exp(mx - peak);
      sum += weight;
      if (!l) {
        s19[r] = float(id);
        s19[8u + r] = weight;
        atomic_fetch_or_explicit(ranks + min(255u, id), (r + 1u) << (4u * sg),
                                 memory_order_relaxed);
      }
      if ((id & 31u) == l)
        v[idx] = -INFINITY;
    }
    if (!l) {
#pragma unroll
      for (uint j = 0; j < 8u; ++j)
        s19[8u + j] /= sum;
    }
  }
  threadgroup_barrier(mem_flags::mem_device | mem_flags::mem_threadgroup);
  uint bits = atomic_load_explicit(ranks + i, memory_order_relaxed);
  if (bits) {
    uint idx = atomic_fetch_add_explicit(&liveCount, 1u, memory_order_relaxed);
    device uint *entry = (device uint *)(a + 18u * 65536u) + idx * 10u;
    entry[0] = i;
    uint count = 0u;
    for (uint t = 0; t < p.n; ++t) {
      uint rank = (bits >> (t * 4u)) & 15u;
      if (rank)
        entry[2u + count++] = 8u * t + ((rank - 1u) & 7u);
    }
    entry[1] = count;
    gg_emit_pairs(a, entry, &batches);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (!i)
    gg_route_grids(indirect, atomic_load_explicit(&liveCount, memory_order_relaxed),
                   atomic_load_explicit(&batches, memory_order_relaxed));
}

template <uint Type, uint K, uint M, uint N>
inline void gg_expert_down_r4(device const uchar *w, device const float *x,
                              device float *y, device const uint *slots,
                              uint row, uint lane) {
  const uint stride = (256 / gg_width(Type)) * gg_stride(Type);
  const uint pitch = (K / 256) * stride;
  uint used = slots[0];
  uint in[N], out[N];
#pragma unroll
  for (uint t = 0; t < N; ++t) {
    uint id = slots[1 + min(t, used - 1)];
    in[t] = (id / 8) * 8192 + (id % 8) * 512;
    out[t] = (id / 8) * 16384 + (id % 8) * M;
  }
  w += ulong(row) * pitch;
  float4 acc[N] = {};
#pragma unroll
  for (uint j = 0; j < K / 256; ++j) {
    uint i, step;
    float4 u0, v0, u1, v1, u2, v2, u3, v3;
    gg_eight<Type>(w + j * stride, lane, i, step, u0, v0);
    gg_eight<Type>(w + j * stride + pitch, lane, i, step, u1, v1);
    gg_eight<Type>(w + j * stride + 2 * pitch, lane, i, step, u2, v2);
    gg_eight<Type>(w + j * stride + 3 * pitch, lane, i, step, u3, v3);
#pragma unroll
    for (uint t = 0; t < N; ++t) {
      device const float *src = x + in[t] + j * 256 + i;
      float4 lo = *(device const float4 *)src;
      float4 hi = *(device const float4 *)(src + step);
      acc[t] += float4(dot(u0, lo) + dot(v0, hi), dot(u1, lo) + dot(v1, hi),
                       dot(u2, lo) + dot(v2, hi), dot(u3, lo) + dot(v3, hi));
    }
  }
#pragma unroll
  for (uint t = 0; t < N; ++t) {
    float4 val = simd_sum(acc[t]);
    if (!lane && t < used)
      *(device float4 *)(y + out[t] + row) = val;
  }
}

template <uint Type>
inline void gg_decode_expert(constant QParams &p, device float *a,
                             device const uchar *w, uint3 g, uint row,
                             uint lane) {
  device const uint *entry = (device const uint *)(a + 18u * 65536u) + g.y * 10u;
  uint route = entry[0];
  device const uint *slots = entry + 1u;
  if (!slots[0])
    return;
  device const float *x = a + p.x * 65536u;
  device float *y = a + p.y * 65536u;
  w += ulong(route) * ulong(p.m) * ulong(p.k / gg_width(Type)) *
       ulong(gg_stride(Type));
  if (p.mode == 3) {
    uint r4 = row * 4;
    if (slots[0] == 1)
      gg_expert_down_r4<Type, 512, 2048, 1>(w, x, y, slots, r4, lane);
    else if (slots[0] == 2)
      gg_expert_down_r4<Type, 512, 2048, 2>(w, x, y, slots, r4, lane);
    else if (slots[0] == 3)
      gg_expert_down_r4<Type, 512, 2048, 3>(w, x, y, slots, r4, lane);
    else if (slots[0] == 4)
      gg_expert_down_r4<Type, 512, 2048, 4>(w, x, y, slots, r4, lane);
    else {
      gg_routed<Type, 512, 2048>(w, x, y, slots, r4, lane);
      gg_routed<Type, 512, 2048>(w, x, y, slots, r4 + 2, lane);
    }
  } else
    gg_routed<Type, 2048, 512>(w, x, y, slots, row * 2, lane);
}

#define GG_DECODE_EXPERT(T)                                                    \
  kernel void gg_decode_expert_##T(                                            \
      constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],        \
      device const uchar *w [[buffer(2)]],                                     \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint i [[thread_index_in_threadgroup]],                                  \
      uint l [[thread_index_in_simdgroup]]) {                                  \
    gg_decode_expert<T>(p, a, w, g, g.x * 4 + i / 32, l);                      \
  }
GG_DECODE_EXPERT(8)
GG_DECODE_EXPERT(11)
GG_DECODE_EXPERT(12)
GG_DECODE_EXPERT(13)
GG_DECODE_EXPERT(14)
GG_DECODE_EXPERT(20)
GG_DECODE_EXPERT(21)
GG_DECODE_EXPERT(23)
GG_DECODE_EXPERT(30)
#undef GG_DECODE_EXPERT

// Fused routed expert gate + up + SwiGLU: reads x and route slots once,
// skips writing/reading slot 11 and eliminates 80 dispatches per decode cycle.
template <uint Type, uint K, uint M, uint N>
inline void gg_expert_gu(device const uchar *wg, device const uchar *wu,
                         device const float *x, device float *y,
                         device const uint *slots, uint row, uint lane) {
  const uint stride = (256 / gg_width(Type)) * gg_stride(Type);
  const uint pitch = (K / 256) * stride;
  uint used = slots[0];
  if (!used)
    return;
  wg += row * pitch;
  wu += row * pitch;
  for (uint start = 0; start < used; start += N) {
    uint in[N], out[N];
    float2 ga[N] = {}, ua[N] = {};
#pragma unroll
    for (uint t = 0; t < N; ++t) {
      uint id = slots[1 + min(start + t, used - 1)];
      in[t] = (id / 8) * 8192;
      out[t] = (id / 8) * 8192 + (id % 8) * M;
    }
#pragma unroll
    for (uint j = 0; j < K / 256; ++j) {
      uint i, step;
      float4 g0, g1, g2, g3, u0, u1, u2, u3;
      gg_eight<Type>(wg + j * stride, lane, i, step, g0, g1);
      gg_eight<Type>(wg + j * stride + pitch, lane, i, step, g2, g3);
      gg_eight<Type>(wu + j * stride, lane, i, step, u0, u1);
      gg_eight<Type>(wu + j * stride + pitch, lane, i, step, u2, u3);
#pragma unroll
      for (uint t = 0; t < N; ++t) {
        device const float *src = x + in[t] + j * 256 + i;
        float4 lo = *(device const float4 *)src;
        float4 hi = *(device const float4 *)(src + step);
        ga[t] += float2(dot(g0, lo) + dot(g1, hi), dot(g2, lo) + dot(g3, hi));
        ua[t] += float2(dot(u0, lo) + dot(u1, hi), dot(u2, lo) + dot(u3, hi));
      }
    }
#pragma unroll
    for (uint t = 0; t < N; ++t) {
      float2 gv = simd_sum(ga[t]);
      float2 uv = simd_sum(ua[t]);
      if (!lane && start + t < used) {
        float2 act = gv * (1.f / (1.f + exp(-gv))) * uv;
        *(device float2 *)(y + out[t] + row) = act;
      }
    }
  }
}

template <uint Type, uint K, uint M, uint N>
inline void gg_expert_gu_r1(device const uchar *wg, device const uchar *wu,
                            device const float *x, device float *y,
                            device const uint *slots, uint row, uint lane) {
  const uint stride = (256 / gg_width(Type)) * gg_stride(Type);
  const uint pitch = (K / 256) * stride;
  uint used = slots[0];
  uint in[N], out[N];
#pragma unroll
  for (uint t = 0; t < N; ++t) {
    uint id = slots[1 + min(t, used - 1)];
    in[t] = (id / 8) * 8192;
    out[t] = (id / 8) * 8192 + (id % 8) * M;
  }
#pragma unroll
  for (uint r0 = 0; r0 < 2; ++r0) {
    device const uchar *wgr = wg + (row + r0) * pitch;
    device const uchar *wur = wu + (row + r0) * pitch;
    float ga[N] = {}, ua[N] = {};
#pragma unroll
    for (uint j = 0; j < K / 256; ++j) {
      uint i, step;
      float4 g0, g1, u0, u1;
      gg_eight<Type>(wgr + j * stride, lane, i, step, g0, g1);
      gg_eight<Type>(wur + j * stride, lane, i, step, u0, u1);
#pragma unroll
      for (uint t = 0; t < N; ++t) {
        device const float *src = x + in[t] + j * 256 + i;
        float4 lo = *(device const float4 *)src;
        float4 hi = *(device const float4 *)(src + step);
        ga[t] += dot(g0, lo) + dot(g1, hi);
        ua[t] += dot(u0, lo) + dot(u1, hi);
      }
    }
#pragma unroll
    for (uint t = 0; t < N; ++t) {
      float gv = simd_sum(ga[t]);
      float uv = simd_sum(ua[t]);
      if (!lane && t < used)
        y[out[t] + row + r0] = gv * (1.f / (1.f + exp(-gv))) * uv;
    }
  }
}

template <uint Type>
inline void gg_decode_expert_gu(constant QParams &p, device float *a,
                                device const uchar *wg, device const uchar *wu,
                                uint3 g, uint row, uint lane) {
  device const uint *entry = (device const uint *)(a + 18u * 65536u) + g.y * 10u;
  uint route = entry[0];
  device const uint *slots = entry + 1u;
  if (!slots[0])
    return;
  device const float *x = a + p.x * 65536u;
  device float *y = a + p.y * 65536u;
  ulong off = ulong(route) * ulong(p.m) * ulong(p.k / gg_width(Type)) *
              ulong(gg_stride(Type));
  wg += off;
  wu += off;
  if (slots[0] == 1)
    gg_expert_gu<Type, 2048, 512, 1>(wg, wu, x, y, slots, row * 2, lane);
  else if (slots[0] == 2)
    gg_expert_gu<Type, 2048, 512, 2>(wg, wu, x, y, slots, row * 2, lane);
  else if (slots[0] == 3)
    gg_expert_gu<Type, 2048, 512, 3>(wg, wu, x, y, slots, row * 2, lane);
  else if (slots[0] == 4)
    gg_expert_gu<Type, 2048, 512, 4>(wg, wu, x, y, slots, row * 2, lane);
  else if (slots[0] == 5)
    gg_expert_gu_r1<Type, 2048, 512, 5>(wg, wu, x, y, slots, row * 2, lane);
  else if (slots[0] == 6)
    gg_expert_gu_r1<Type, 2048, 512, 6>(wg, wu, x, y, slots, row * 2, lane);
  else if (slots[0] == 7)
    gg_expert_gu_r1<Type, 2048, 512, 7>(wg, wu, x, y, slots, row * 2, lane);
  else
    gg_expert_gu_r1<Type, 2048, 512, 8>(wg, wu, x, y, slots, row * 2, lane);
}

#define GG_DECODE_EXPERT_GU(T)                                                 \
  kernel void gg_decode_expert_gu_##T(                                         \
      constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],        \
      device const uchar *wg [[buffer(2)]],                                    \
      device const uchar *wu [[buffer(3)]],                                    \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint i [[thread_index_in_threadgroup]],                                  \
      uint l [[thread_index_in_simdgroup]]) {                                  \
    gg_decode_expert_gu<T>(p, a, wg, wu, g, g.x * 4 + i / 32, l);              \
  }
GG_DECODE_EXPERT_GU(12)
GG_DECODE_EXPERT_GU(13)
GG_DECODE_EXPERT_GU(23)
#undef GG_DECODE_EXPERT_GU

#if __METAL_VERSION__ >= 400 &&                                                \
    __has_include(<MetalPerformancePrimitives/MetalPerformancePrimitives.h>)
// Coalesced 32-row SoA (gg_rearrange layout) MPP accumulator shared by decode (M=8)
// and prefill (M=16) routed experts for Q4_K (12), Q5_K (13), and IQ4_XS (23).
template <uint T, uint M, class Op, class Acc>
inline void gg_expert_soa_mpp_acc(device const uchar *tile,
                                  threadgroup half *xTile, uint l,
                                  thread Op &op, thread Acc &acc) {
  auto left = [&](uint p) {
    return tensor(xTile + p, extents<int, 16, M>(), array<int, 2>{1, 256});
  };
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint2 iqHeader[4];
  uint4 kHeader[4];
  half q6d[4];
  if constexpr (T == 23) {
#pragma unroll
    for (uint z = 0; z < 4; ++z)
      iqHeader[z] = uint2(*(device const packed_uint2 *)(tile + 4096u + (8u * z + r) * 8u));
  } else if constexpr (T == 14) {
#pragma unroll
    for (uint z = 0; z < 4; ++z) {
      device const uchar *meta = tile + 6144u + (8u * z + r) * 18u;
      q6d[z] = ((device const half *)meta)[8];
    }
  } else if constexpr (T == 12 || T == 13) {
    constexpr uint metaOff = T == 12 ? 4096u : 5120u;
#pragma unroll
    for (uint z = 0; z < 4; ++z)
      kHeader[z] = uint4(*(device const packed_uint4 *)(tile + metaOff + (8u * z + r) * 16u));
  }
  for (uint j = 0; j < 8u; ++j) {
    auto sec = op.template get_right_input_cooperative_tensor<half, half, float>();
    uint sft = 8u * (j & 3u);
#pragma unroll
    for (uint z = 0; z < 4; ++z) {
      uint out = 8u * z + r;
      uint pos = (32u * j + out) * 4u + c;
      if constexpr (T == 23) {
        uint v = (iqHeader[z].y >> (4u * j)) & 15u;
        uint h = (iqHeader[z].x >> (16u + 2u * j)) & 3u;
        half scale = as_type<half2>(iqHeader[z].x).x * half(int(v | (h << 4)) - 32);
        uchar4 codes = ((device const uchar4 *)tile)[pos];
#pragma unroll
        for (uint k = 0; k < 4; ++k) {
          half2 pair = gg_pairs[codes[k]] * scale;
          b[4 * z + k] = pair.x;
          sec[4 * z + k] = pair.y;
        }
      } else if constexpr (T == 14) {
        device const uchar *meta = tile + 6144u + out * 18u;
        ushort scPair = ((device const ushort *)meta)[j];
        half scaleLo = q6d[z] * half(int((scPair & 255u) ^ 128u) - 128);
        half scaleHi = q6d[z] * half(int((scPair >> 8) ^ 128u) - 128);
        uint codes = ((device const uint *)tile)[pos];
        uint hbits = uint(((device const ushort *)(tile + 4096u))[pos]);
#pragma unroll
        for (uint k = 0; k < 4; ++k) {
          int vl = int(((codes >> (8u * k)) & 15u) | (((hbits >> (2u * k)) & 3u) << 4)) - 32;
          int vh = int(((codes >> (8u * k + 4u)) & 15u) | (((hbits >> (8u + 2u * k)) & 3u) << 4)) - 32;
          b[4 * z + k] = half(vl) * scaleLo;
          sec[4 * z + k] = half(vh) * scaleHi;
        }
      } else {
        half2 f = as_type<half2>(kHeader[z].x);
        uint sc = j < 4u ? ((kHeader[z].y >> sft) & 63u)
                         : (((kHeader[z].w >> sft) & 15u) | (((kHeader[z].y >> sft) & 192u) >> 2));
        uint mn = j < 4u ? ((kHeader[z].z >> sft) & 63u)
                         : ((((kHeader[z].w >> sft) >> 4) & 15u) | (((kHeader[z].z >> sft) & 192u) >> 2));
        half scale = f.x * half(sc), negBias = -(f.y * half(mn));
        uint codes = ((device const uint *)tile)[pos];
        uint low = codes & 0x0f0f0f0fu;
        uint high = (codes >> 4) & 0x0f0f0f0fu;
        if constexpr (T == 13) {
          uint bits = tile[4096u + pos];
          low |= (((bits & 15u) * 0x204081u) & 0x01010101u) << 4;
          high |= (((bits >> 4) * 0x204081u) & 0x01010101u) << 4;
        }
        uchar4 lo = as_type<uchar4>(low);
        uchar4 hi = as_type<uchar4>(high);
#pragma unroll
        for (uint k = 0; k < 4; ++k) {
          b[4 * z + k] = fma(half(lo[k]), scale, negBias);
          sec[4 * z + k] = fma(half(hi[k]), scale, negBias);
        }
      }
    }
    auto s0 = left(j * 32u);
    auto s1 = left(j * 32u + 16u);
    op.run(s0, b, acc);
    op.run(s1, sec, acc);
  }
}

template <uint T, uint K, uint M>
inline void gg_decode_expert_soa_mpp_impl(constant QParams &p, device float *a,
                                          device const uchar *w,
                                          threadgroup half *xTile,
                                          threadgroup float *smOut, uint3 g,
                                          uint tid, uint l, uint sg) {
  device const uint *entry = (device const uint *)(a + 18u * 65536u) + g.y * 10u;
  uint route = entry[0];
  device const uint *slots = entry + 1u;
  uint used = min(slots[0], 8u);
  if (!used) return;
  uint row = g.x * 128u + sg * 32u;
  if (row >= M) return;
  device const float *x = a + p.x * 65536u;
  device float *y = a + p.y * 65536u;
  constexpr uint size = T == 14 ? 210u : T == 12 ? 144u : T == 13 ? 176u : 136u;
  constexpr uint blocks = K / 256u;
  constexpr ulong tileBytes = 32ul * ulong(size);
  ulong expOff = ulong(route) * ulong(M / 32u) * ulong(blocks) * tileBytes;
  device const uchar *we = w + expOff + ulong(row / 32u) * ulong(blocks) * tileBytes;
  constexpr auto desc =
      matmul2d_descriptor(8, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto la = tensor(xTile, extents<int, 16, 8>(), array<int, 2>{1, 256});
  auto rb = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, la, rb);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); ++t) acc[t] = 0;
  for (uint blk = 0; blk < blocks; ++blk) {
    for (uint idx = tid; idx < 512u; idx += 128u) {
      uint rr = idx >> 6, cc = idx & 63u;
      if (rr < used) {
        uint id = slots[1u + rr];
        uint inOff = (id / 8u) * 8192u + (K == 512u ? (id & 7u) * 512u : 0u);
        ((threadgroup half4 *)xTile)[idx] =
            half4(*(device const float4 *)(x + inOff + blk * 256u + cc * 4u));
      } else {
        ((threadgroup half4 *)xTile)[idx] = half4(0);
      }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    gg_expert_soa_mpp_acc<T, 8u>(we + ulong(blk) * tileBytes, xTile, l, op, acc);
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  auto dst = tensor(smOut + sg * 256u, extents<int, 32, 8>(), array<int, 2>{1, 32});
  acc.store(dst);
  simdgroup_barrier(mem_flags::mem_threadgroup);
  for (uint t = 0; t < used; ++t) {
    uint id = slots[1u + t];
    uint outOff = (id / 8u) * (K == 512u ? 16384u : 8192u) + (id & 7u) * M;
    y[outOff + row + l] = smOut[sg * 256u + t * 32u + l];
  }
}

#define GG_DECODE_EXPERT_SOA_MPP(T)                                            \
  kernel void gg_decode_expert_soa_mpp_##T(                                    \
      constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],        \
      device const uchar *w [[buffer(2)]],                                     \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint tid [[thread_index_in_threadgroup]],                                \
      uint l [[thread_index_in_simdgroup]],                                    \
      uint sg [[simdgroup_index_in_threadgroup]]) {                            \
    threadgroup half xTile[2048];                                              \
    threadgroup float smOut[1024];                                             \
    if (p.mode == 2)                                                           \
      gg_decode_expert_soa_mpp_impl<T, 2048u, 512u>(p, a, w, xTile, smOut, g,  \
                                                    tid, l, sg);               \
    else                                                                       \
      gg_decode_expert_soa_mpp_impl<T, 512u, 2048u>(p, a, w, xTile, smOut, g,  \
                                                    tid, l, sg);               \
  }
GG_DECODE_EXPERT_SOA_MPP(12)
GG_DECODE_EXPERT_SOA_MPP(13)
GG_DECODE_EXPERT_SOA_MPP(14)
GG_DECODE_EXPERT_SOA_MPP(23)
#undef GG_DECODE_EXPERT_SOA_MPP

template <uint T>
inline void gg_decode_expert_soa_mpp_gu_impl(constant QParams &p, device float *a,
                                             device const uchar *wg,
                                             device const uchar *wu,
                                             threadgroup half *xTile,
                                             threadgroup float *smG,
                                             threadgroup float *smU, uint3 g,
                                             uint tid, uint l, uint sg) {
  device const uint *entry = (device const uint *)(a + 18u * 65536u) + g.y * 10u;
  uint route = entry[0];
  device const uint *slots = entry + 1u;
  uint used = min(slots[0], 8u);
  if (!used) return;
  uint row = g.x * 64u + sg * 32u;
  if (row >= 512u) return;
  device const float *x = a + p.x * 65536u;
  device float *y = a + p.y * 65536u;
  constexpr uint size = T == 12 ? 144u : T == 13 ? 176u : 136u;
  constexpr ulong tileBytes = 32ul * ulong(size);
  ulong baseOff = ulong(route) * 16ul * 8ul * tileBytes + ulong(row / 32u) * 8ul * tileBytes;
  device const uchar *weg = wg + baseOff;
  device const uchar *weu = wu + baseOff;
  constexpr auto desc =
      matmul2d_descriptor(8, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto la = tensor(xTile, extents<int, 16, 8>(), array<int, 2>{1, 256});
  auto rb = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto accG = gg_accumulator(op, la, rb);
#pragma unroll
  for (uint t = 0; t < accG.get_capacity(); ++t) accG[t] = 0;
  for (uint blk = 0; blk < 8u; ++blk) {
    for (uint idx = tid; idx < 512u; idx += 64u) {
      uint rr = idx >> 6, cc = idx & 63u;
      if (rr < used) {
        uint id = slots[1u + rr];
        uint inOff = (id / 8u) * 8192u;
        ((threadgroup half4 *)xTile)[idx] =
            half4(*(device const float4 *)(x + inOff + blk * 256u + cc * 4u));
      } else {
        ((threadgroup half4 *)xTile)[idx] = half4(0);
      }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    gg_expert_soa_mpp_acc<T, 8u>(weg + ulong(blk) * tileBytes, xTile, l, op, accG);
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  auto dstG = tensor(smG + sg * 256u, extents<int, 32, 8>(), array<int, 2>{1, 32});
  accG.store(dstG);
#pragma unroll
  for (uint t = 0; t < accG.get_capacity(); ++t) accG[t] = 0;
  for (uint blk = 0; blk < 8u; ++blk) {
    for (uint idx = tid; idx < 512u; idx += 64u) {
      uint rr = idx >> 6, cc = idx & 63u;
      if (rr < used) {
        uint id = slots[1u + rr];
        uint inOff = (id / 8u) * 8192u;
        ((threadgroup half4 *)xTile)[idx] =
            half4(*(device const float4 *)(x + inOff + blk * 256u + cc * 4u));
      } else {
        ((threadgroup half4 *)xTile)[idx] = half4(0);
      }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    gg_expert_soa_mpp_acc<T, 8u>(weu + ulong(blk) * tileBytes, xTile, l, op, accG);
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  auto dstU = tensor(smU + sg * 256u, extents<int, 32, 8>(), array<int, 2>{1, 32});
  accG.store(dstU);
  simdgroup_barrier(mem_flags::mem_threadgroup);
  for (uint t = 0; t < used; ++t) {
    uint id = slots[1u + t];
    uint outOff = (id / 8u) * 8192u + (id & 7u) * 512u;
    float gv = smG[sg * 256u + t * 32u + l];
    float uv = smU[sg * 256u + t * 32u + l];
    y[outOff + row + l] = gv * (1.f / (1.f + exp(-gv))) * uv;
  }
}

#define GG_DECODE_EXPERT_SOA_MPP_GU(T)                                         \
  kernel void gg_decode_expert_soa_mpp_gu_##T(                                 \
      constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],        \
      device const uchar *wg [[buffer(2)]],                                    \
      device const uchar *wu [[buffer(3)]],                                    \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint tid [[thread_index_in_threadgroup]],                                \
      uint l [[thread_index_in_simdgroup]],                                    \
      uint sg [[simdgroup_index_in_threadgroup]]) {                            \
    threadgroup half xTile[2048];                                              \
    threadgroup float smG[512];                                                \
    threadgroup float smU[512];                                                \
    gg_decode_expert_soa_mpp_gu_impl<T>(p, a, wg, wu, xTile, smG, smU, g, tid, \
                                        l, sg);                                \
  }
GG_DECODE_EXPERT_SOA_MPP_GU(12)
GG_DECODE_EXPERT_SOA_MPP_GU(13)
GG_DECODE_EXPERT_SOA_MPP_GU(23)
#undef GG_DECODE_EXPERT_SOA_MPP_GU

// 8-TG/expert (64-thread) single-matrix K=2048, M=512 SoA MPP kernel so gate
// and up can run concurrently with half the barriers, paired with fused SwiGLU
// inside down below.
template <uint T>
inline void gg_decode_expert_soa_mpp_up64_impl(constant QParams &p, device float *a,
                                               device const uchar *w,
                                               device const half *xHalf,
                                               threadgroup half *xTile,
                                               uint3 g, uint tid, uint l, uint sg) {
  device const uint *entry = (device const uint *)(a + 18u * 65536u) + g.y * 10u;
  uint route = entry[0];
  device const uint *slots = entry + 1u;
  uint used = min(slots[0], 8u);
  if (!used) return;
  uint row = g.x * 64u + sg * 32u;
  if (row >= 512u) return;
  device float *y = a + p.y * 65536u;
  constexpr uint size = T == 12 ? 144u : T == 13 ? 176u : 136u;
  constexpr ulong tileBytes = 32ul * ulong(size);
  device const uchar *we = w + (ulong(route) * 16ul + ulong(row / 32u)) * 8ul * tileBytes;
  constexpr auto desc =
      matmul2d_descriptor(8, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto la = tensor(xTile, extents<int, 16, 8>(), array<int, 2>{1, 256});
  auto rb = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, la, rb);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); ++t) acc[t] = 0;
  for (uint idx = used * 64u + tid; idx < 512u; idx += 64u)
    ((threadgroup half4 *)xTile)[idx] = half4(0);
  uint activeElems = used * 64u;
  for (uint blk = 0; blk < 8u; ++blk) {
    for (uint idx = tid; idx < activeElems; idx += 64u) {
      uint rr = idx >> 6, cc = idx & 63u;
      uint id = slots[1u + rr];
      ((threadgroup half4 *)xTile)[idx] =
          ((device const half4 *)xHalf)[(id / 8u) * 512u + blk * 64u + cc];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    gg_expert_soa_mpp_acc<T, 8u>(we + ulong(blk) * tileBytes, xTile, l, op, acc);
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  threadgroup float *smOut = (threadgroup float *)xTile;
  auto dst = tensor(smOut + sg * 256u, extents<int, 32, 8>(), array<int, 2>{1, 32});
  acc.store(dst);
  simdgroup_barrier(mem_flags::mem_threadgroup);
  for (uint t = 0; t < used; ++t) {
    uint id = slots[1u + t];
    uint outOff = (id / 8u) * 8192u + (id & 7u) * 512u;
    y[outOff + row + l] = smOut[sg * 256u + t * 32u + l];
  }
}

#define GG_DECODE_EXPERT_SOA_MPP_UP64(T)                                       \
  kernel void gg_decode_expert_soa_mpp_up64_##T(                               \
      constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],        \
      device const uchar *w [[buffer(2)]],                                     \
      device const half *xHalf [[buffer(3)]],                                  \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint tid [[thread_index_in_threadgroup]],                                \
      uint l [[thread_index_in_simdgroup]],                                    \
      uint sg [[simdgroup_index_in_threadgroup]]) {                            \
    threadgroup half xTile[2048];                                              \
    gg_decode_expert_soa_mpp_up64_impl<T>(p, a, w, xHalf, xTile, g, tid, l,    \
                                          sg);                                 \
  }
GG_DECODE_EXPERT_SOA_MPP_UP64(12)
GG_DECODE_EXPERT_SOA_MPP_UP64(13)
GG_DECODE_EXPERT_SOA_MPP_UP64(23)
#undef GG_DECODE_EXPERT_SOA_MPP_UP64

// Dequantize each tile once per group of routes. Keep the single-token
// dot order and FP32 SwiGLU even when several candidates share an expert.
template <uint T, uint Blocks, uint N, class Input>
inline void gg_route_dot(device const uchar *w, Input x, device float *y, uint2 ids,
                         uint route, uint tileRow, uint l) {
  constexpr uint size = T == 14 ? 210u : T == 12 ? 144u : T == 13 ? 176u : 136u;
  constexpr ulong tileBytes = 32ul * ulong(size);
  device const uchar *we =
      w + (ulong(route) * 128ul + ulong(tileRow) * Blocks) * tileBytes;
  uint r = ((l >> 1) & 3u) + ((l >> 2) & 4u);
  uint c = (l & 1u) + ((l >> 2) & 2u);
  constexpr uint width = Blocks == 8 ? 512u : 2048u;
  uint src[N], dst[N];
#pragma unroll
  for (uint i = 0; i < N; ++i) {
    uint id = ids[i];
    src[i] = Blocks == 8 ? (id / 8u) * 512u : i * 128u;
    dst[i] = (id / 8u) * (Blocks == 8 ? 8192u : 16384u) + (id & 7u) * width;
  }
  float acc[N][4] = {};
  for (uint blk = 0u; blk < Blocks; ++blk) {
    device const uchar *tile = we + ulong(blk) * tileBytes;
    uint2 iqHeader[4];
    uint4 kHeader[4];
    half q6d[4];
    if constexpr (T == 23) {
#pragma unroll
      for (uint z = 0; z < 4u; ++z)
        iqHeader[z] = uint2(*(device const packed_uint2 *)(tile + 4096u + (8u * z + r) * 8u));
    } else if constexpr (T == 14) {
#pragma unroll
      for (uint z = 0; z < 4u; ++z) {
        device const uchar *meta = tile + 6144u + (8u * z + r) * 18u;
        q6d[z] = ((device const half *)meta)[8];
      }
    } else if constexpr (T == 12 || T == 13) {
      constexpr uint metaOff = T == 12 ? 4096u : 5120u;
#pragma unroll
      for (uint z = 0; z < 4u; ++z)
        kHeader[z] = uint4(*(device const packed_uint4 *)(tile + metaOff + (8u * z + r) * 16u));
    }
#pragma unroll 2
    for (uint j = 0u; j < 8u; ++j) {
      float4 loX[N], hiX[N];
#pragma unroll
      for (uint i = 0; i < N; ++i) {
        uint off = src[i] + blk * 64u + j * 8u + c;
        loX[i] = float4(x[off]);
        hiX[i] = float4(x[off + 4u]);
      }
      uint sft = 8u * (j & 3u);
#pragma unroll
      for (uint z = 0u; z < 4u; ++z) {
        uint out = 8u * z + r;
        uint pos = (32u * j + out) * 4u + c;
        half4 wLo, wHi;
        if constexpr (T == 23) {
          uint v = (iqHeader[z].y >> (4u * j)) & 15u;
          uint h = (iqHeader[z].x >> (16u + 2u * j)) & 3u;
          half scale = as_type<half2>(iqHeader[z].x).x * half(int(v | (h << 4)) - 32);
          uchar4 codes = ((device const uchar4 *)tile)[pos];
          half2 p0 = gg_pairs[codes[0]] * scale;
          half2 p1 = gg_pairs[codes[1]] * scale;
          half2 p2 = gg_pairs[codes[2]] * scale;
          half2 p3 = gg_pairs[codes[3]] * scale;
          wLo = half4(p0.x, p1.x, p2.x, p3.x);
          wHi = half4(p0.y, p1.y, p2.y, p3.y);
        } else if constexpr (T == 14) {
          device const uchar *meta = tile + 6144u + out * 18u;
          ushort scPair = ((device const ushort *)meta)[j];
          half scaleLo = q6d[z] * half(int((scPair & 255u) ^ 128u) - 128);
          half scaleHi = q6d[z] * half(int((scPair >> 8) ^ 128u) - 128);
          uint codes = ((device const uint *)tile)[pos];
          uint hbits = uint(((device const ushort *)(tile + 4096u))[pos]);
          int4 vl = int4(int((codes & 15u) | ((hbits & 3u) << 4)) - 32,
                         int(((codes >> 8) & 15u) | (((hbits >> 2) & 3u) << 4)) - 32,
                         int(((codes >> 16) & 15u) | (((hbits >> 4) & 3u) << 4)) - 32,
                         int(((codes >> 24) & 15u) | (((hbits >> 6) & 3u) << 4)) - 32);
          int4 vh = int4(int(((codes >> 4) & 15u) | (((hbits >> 8) & 3u) << 4)) - 32,
                         int(((codes >> 12) & 15u) | (((hbits >> 10) & 3u) << 4)) - 32,
                         int(((codes >> 20) & 15u) | (((hbits >> 12) & 3u) << 4)) - 32,
                         int(((codes >> 28) & 15u) | (((hbits >> 14) & 3u) << 4)) - 32);
          wLo = half4(vl) * scaleLo;
          wHi = half4(vh) * scaleHi;
        } else {
          half2 f = as_type<half2>(kHeader[z].x);
          uint sc = j < 4u ? ((kHeader[z].y >> sft) & 63u)
                           : (((kHeader[z].w >> sft) & 15u) | (((kHeader[z].y >> sft) & 192u) >> 2));
          uint mn = j < 4u ? ((kHeader[z].z >> sft) & 63u)
                           : ((((kHeader[z].w >> sft) >> 4) & 15u) | (((kHeader[z].z >> sft) & 192u) >> 2));
          half scale = f.x * half(sc), negBias = -(f.y * half(mn));
          uint codes = ((device const uint *)tile)[pos];
          uint low = codes & 0x0f0f0f0fu;
          uint high = (codes >> 4) & 0x0f0f0f0fu;
          if constexpr (T == 13) {
            uint bits = tile[4096u + pos];
            low |= (((bits & 15u) * 0x204081u) & 0x01010101u) << 4;
            high |= (((bits >> 4) * 0x204081u) & 0x01010101u) << 4;
          }
          uchar4 lo = as_type<uchar4>(low);
          uchar4 hi = as_type<uchar4>(high);
          wLo = fma(half4(lo), scale, negBias);
          wHi = fma(half4(hi), scale, negBias);
        }
#pragma unroll
        for (uint i = 0; i < N; ++i)
          acc[i][z] += dot(float4(wLo), loX[i]) + dot(float4(wHi), hiX[i]);
      }
    }
  }
#pragma unroll
  for (uint i = 0; i < N; ++i) {
#pragma unroll
    for (uint z = 0u; z < 4u; ++z) {
      float s = acc[i][z];
      s += simd_shuffle_xor(s, 1);
      s += simd_shuffle_xor(s, 8);
      if (c == 0u)
        y[dst[i] + 8u * z + r] = s;
    }
  }
}

template <uint T>
inline void gg_decode_expert_soa_mpp_up32_impl(constant QParams &p, device float *a,
                                               device const uchar *w,
                                               device const half *xHalf,
                                               uint3 g, uint l) {
  uint4 pair = gg_route_pairs(a)[g.y];
  device const half4 *x = (device const half4 *)xHalf;
  device float *y = a + p.y * 65536u + g.x * 32u;
  if (pair.y == 2u)
    gg_route_dot<T, 8u, 2u>(w, x, y, pair.zw, pair.x, g.x, l);
  else
    gg_route_dot<T, 8u, 1u>(w, x, y, pair.zw, pair.x, g.x, l);
}

#define GG_DECODE_EXPERT_SOA_MPP_UP32(T)                                       \
  kernel void gg_decode_expert_soa_mpp_up32_##T(                               \
      constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],        \
      device const uchar *w [[buffer(2)]],                                     \
      device const half *xHalf [[buffer(3)]],                                  \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint l [[thread_index_in_simdgroup]]) {                                  \
    gg_decode_expert_soa_mpp_up32_impl<T>(p, a, w, xHalf, g, l);               \
  }
GG_DECODE_EXPERT_SOA_MPP_UP32(12)
GG_DECODE_EXPERT_SOA_MPP_UP32(13)
GG_DECODE_EXPERT_SOA_MPP_UP32(23)
#undef GG_DECODE_EXPERT_SOA_MPP_UP32

template <uint T>
inline void gg_decode_expert_soa_mpp_down_swi_impl(constant QParams &p, device float *a,
                                                   device const uchar *w,
                                                   threadgroup float4 *xTile,
                                                   uint3 g, uint tid, uint l, uint sg) {
  uint4 pair = gg_route_pairs(a)[g.y];
  for (uint i = 0; i < pair.y; ++i) {
    uint id = pair[2u + i];
    uint offset = (id / 8u) * 8192u + (id & 7u) * 512u + tid * 4u;
    float4 gate = *(device const float4 *)(a + 10u * 65536u + offset);
    float4 up = *(device const float4 *)(a + 11u * 65536u + offset);
    xTile[i * 128u + tid] = gate * (1.f / (1.f + exp(-gate))) * up;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  uint tileRow = g.x * 4u + sg;
  device float *y = a + p.y * 65536u + tileRow * 32u;
  if (pair.y == 2u)
    gg_route_dot<T, 2u, 2u>(w, xTile, y, pair.zw, pair.x, tileRow, l);
  else
    gg_route_dot<T, 2u, 1u>(w, xTile, y, pair.zw, pair.x, tileRow, l);
}

#define GG_DECODE_EXPERT_SOA_MPP_DOWN_SWI(T)                                   \
  kernel void gg_decode_expert_soa_mpp_down_swi_##T(                           \
      constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],        \
      device const uchar *w [[buffer(2)]],                                     \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint tid [[thread_index_in_threadgroup]],                                \
      uint l [[thread_index_in_simdgroup]],                                    \
      uint sg [[simdgroup_index_in_threadgroup]]) {                            \
    threadgroup float4 xTile[256];                                             \
    gg_decode_expert_soa_mpp_down_swi_impl<T>(p, a, w, xTile, g, tid, l, sg);  \
  }
GG_DECODE_EXPERT_SOA_MPP_DOWN_SWI(12)
GG_DECODE_EXPERT_SOA_MPP_DOWN_SWI(13)
GG_DECODE_EXPERT_SOA_MPP_DOWN_SWI(14)
GG_DECODE_EXPERT_SOA_MPP_DOWN_SWI(23)
#undef GG_DECODE_EXPERT_SOA_MPP_DOWN_SWI

// Prefill M=16 SoA MPP routed expert kernel (reads the same file-backed SoA cache).
template <uint T, uint K, uint M>
inline void gg_pre_expert_soa_mpp_impl(constant QParams &p, device float *a,
                                       device const uchar *w,
                                       threadgroup half *xTile,
                                       threadgroup float *smOut, uint3 g,
                                       uint tid, uint l, uint sg) {
  device const uint *entry = (device const uint *)(a + 18u * P_SLOT) + g.y * 18u;
  uint route = entry[0], count = entry[1];
  if (!count) return;
  device const uint *ids = entry + 2u;
  uint row = g.x * 128u + sg * 32u;
  if (row >= M) return;
  device const float *x = a + p.x * P_SLOT;
  device float *y = a + p.y * P_SLOT;
  constexpr uint size = T == 14 ? 210u : T == 12 ? 144u : T == 13 ? 176u : 136u;
  constexpr uint blocks = K / 256u;
  constexpr ulong tileBytes = 32ul * ulong(size);
  device const uchar *we =
      w + ulong(route) * ulong(M / 32u) * ulong(blocks) * tileBytes +
      ulong(row / 32u) * ulong(blocks) * tileBytes;
  constexpr auto desc =
      matmul2d_descriptor(16, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto la = tensor(xTile, extents<int, 16, 16>(), array<int, 2>{1, 256});
  auto rb = op.template get_right_input_cooperative_tensor<half, half, float>();
  for (uint start = 0; start < count; start += 16u) {
    uint batch = min(16u, count - start);
    auto acc = gg_accumulator(op, la, rb);
#pragma unroll
    for (uint t = 0; t < acc.get_capacity(); ++t) acc[t] = 0;
    for (uint blk = 0; blk < blocks; ++blk) {
      for (uint idx = tid; idx < 1024u; idx += 128u) {
        uint rr = idx >> 6, cc = idx & 63u;
        if (rr < batch) {
          uint id = ids[start + rr];
          uint inOff = (id / 8u) * 8192u + (K == 512u ? (id & 7u) * 512u : 0u);
          ((threadgroup half4 *)xTile)[idx] =
              half4(*(device const float4 *)(x + inOff + blk * 256u + cc * 4u));
        } else {
          ((threadgroup half4 *)xTile)[idx] = half4(0);
        }
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);
      gg_expert_soa_mpp_acc<T, 16u>(we + ulong(blk) * tileBytes, xTile, l, op, acc);
      threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    auto dst = tensor(smOut + sg * 512u, extents<int, 32, 16>(), array<int, 2>{1, 32});
    acc.store(dst);
    simdgroup_barrier(mem_flags::mem_threadgroup);
    for (uint t = 0; t < batch; ++t) {
      uint id = ids[start + t];
      uint outOff = (id / 8u) * (K == 512u ? 16384u : 8192u) + (id & 7u) * M;
      y[outOff + row + l] = smOut[sg * 512u + t * 32u + l];
    }
  }
}

#define GG_PRE_EXPERT_SOA_MPP(T)                                               \
  kernel void gg_pre_expert_soa_mpp_##T(                                       \
      constant QParams &p [[buffer(0)]], device float *a [[buffer(1)]],        \
      device const uchar *w [[buffer(2)]],                                     \
      uint3 g [[threadgroup_position_in_grid]],                                \
      uint tid [[thread_index_in_threadgroup]],                                \
      uint l [[thread_index_in_simdgroup]],                                    \
      uint sg [[simdgroup_index_in_threadgroup]]) {                            \
    threadgroup half xTile[4096];                                              \
    threadgroup float smOut[2048];                                             \
    if (p.mode == 2)                                                           \
      gg_pre_expert_soa_mpp_impl<T, 2048u, 512u>(p, a, w, xTile, smOut, g,     \
                                                 tid, l, sg);                  \
    else                                                                       \
      gg_pre_expert_soa_mpp_impl<T, 512u, 2048u>(p, a, w, xTile, smOut, g,     \
                                                 tid, l, sg);                  \
  }
GG_PRE_EXPERT_SOA_MPP(12)
GG_PRE_EXPERT_SOA_MPP(13)
GG_PRE_EXPERT_SOA_MPP(14)
GG_PRE_EXPERT_SOA_MPP(23)
#undef GG_PRE_EXPERT_SOA_MPP
#endif

// Fused shared FFN gate + up + SwiGLU (Q8_0 prepared or raw).
template <uint Tile, bool Prepared>
inline void gg_tile_gu_q8(device const uchar *wg, device const uchar *wu,
                          device const float *x, device float *y, uint cols,
                          uint rows, uint count, uint row, uint first,
                          uint lane) {
  row *= 2;
  if (row >= rows)
    return;
  const uint stride = 272u;
  uint pitch = (cols / 256) * stride;
  device const uchar *bg = wg + row * pitch;
  device const uchar *bu = wu + row * pitch;
  float ga[Tile][2] = {}, ua[Tile][2] = {};
#pragma unroll 2
  for (uint col = 0; col < cols; col += 256, bg += stride, bu += stride) {
    float4 g0, g1, g2, g3, u0, u1, u2, u3;
    uint i, step;
    gg_eight<8, Prepared>(bg, lane, i, step, g0, g1);
    gg_eight<8, Prepared>(bg + (row + 1 < rows ? pitch : 0), lane, i, step, g2, g3);
    gg_eight<8, Prepared>(bu, lane, i, step, u0, u1);
    gg_eight<8, Prepared>(bu + (row + 1 < rows ? pitch : 0), lane, i, step, u2, u3);
#pragma unroll
    for (uint k = 0; k < Tile; ++k) {
      device const float *src = x + min(first + k, count - 1) * 8192 + col + i;
      float4 lo = *(device const float4 *)src;
      float4 hi = *(device const float4 *)(src + step);
      ga[k][0] += dot(g0, lo) + dot(g1, hi);
      ga[k][1] += dot(g2, lo) + dot(g3, hi);
      ua[k][0] += dot(u0, lo) + dot(u1, hi);
      ua[k][1] += dot(u2, lo) + dot(u3, hi);
    }
  }
#pragma unroll
  for (uint k = 0; k < Tile; ++k) {
    float g0v = simd_sum(ga[k][0]), g1v = simd_sum(ga[k][1]);
    float u0v = simd_sum(ua[k][0]), u1v = simd_sum(ua[k][1]);
    if (!lane && first + k < count) {
      y[(first + k) * 8192 + row] = g0v * (1.f / (1.f + exp(-g0v))) * u0v;
      if (row + 1 < rows)
        y[(first + k) * 8192 + row + 1] = g1v * (1.f / (1.f + exp(-g1v))) * u1v;
    }
  }
}

template <bool Prepared>
inline void gg_shared_gu(constant QParams &p, device float *a,
                         device const uchar *wg, device const uchar *wu,
                         uint3 g, uint row, uint lane) {
  device const float *x = a + p.x * 65536;
  device float *y = a + p.y * 65536;
  if (p.n == 1) gg_tile_gu_q8<1, Prepared>(wg, wu, x, y, p.k, p.m, 1, row, 0, lane);
  else if (p.n == 2) gg_tile_gu_q8<2, Prepared>(wg, wu, x, y, p.k, p.m, p.n, row, 0, lane);
  else if (p.n == 3) gg_tile_gu_q8<3, Prepared>(wg, wu, x, y, p.k, p.m, p.n, row, 0, lane);
  else if (p.n == 4) gg_tile_gu_q8<4, Prepared>(wg, wu, x, y, p.k, p.m, p.n, row, 0, lane);
  else if (p.n == 5) gg_tile_gu_q8<5, Prepared>(wg, wu, x, y, p.k, p.m, p.n, row, 0, lane);
  else if (p.n == 6) gg_tile_gu_q8<3, Prepared>(wg, wu, x, y, p.k, p.m, p.n, row, g.y * 3, lane);
  else gg_tile_gu_q8<4, Prepared>(wg, wu, x, y, p.k, p.m, p.n, row, g.y * 4, lane);
}

kernel void gg_graph_gu_p8(constant QParams &p [[buffer(0)]],
                           device float *a [[buffer(1)]],
                           device const uchar *wg [[buffer(2)]],
                           device const uchar *wu [[buffer(3)]],
                           uint3 g [[threadgroup_position_in_grid]],
                           uint i [[thread_index_in_threadgroup]],
                           uint l [[thread_index_in_simdgroup]]) {
  gg_shared_gu<true>(p, a, wg, wu, g, g.x * 4 + i / 32, l);
}

kernel void gg_graph_gu_8(constant QParams &p [[buffer(0)]],
                          device float *a [[buffer(1)]],
                          device const uchar *wg [[buffer(2)]],
                          device const uchar *wu [[buffer(3)]],
                          uint3 g [[threadgroup_position_in_grid]],
                          uint i [[thread_index_in_threadgroup]],
                          uint l [[thread_index_in_simdgroup]]) {
  gg_shared_gu<false>(p, a, wg, wu, g, g.x * 4 + i / 32, l);
}

// Fused vocabulary head + per-block argmax for verify mode (Q8_0, 1944 TGs x 128 rows).
// Eliminates writing 5-8 MB of logits and running q4_partials.
template <uint Tile>
inline void gg_head_argmax_tile(device const uchar *w, device const float *x,
                                device float *a, uint cols, uint rows,
                                uint count, uint first, uint tg, uint sg,
                                uint lane, threadgroup float *sm_val,
                                threadgroup uint *sm_id) {
  const uint pitch = (cols / 256) * 272u;
  float best_v[Tile];
  uint best_i[Tile];
#pragma unroll
  for (uint k = 0; k < Tile; ++k) {
    best_v[k] = -INFINITY;
    best_i[k] = 248320u;
  }
  uint base = tg * 128u + sg * 32u;
  for (uint r0 = 0; r0 < 32u; r0 += 2u) {
    uint row = base + r0;
    if (row >= rows)
      break;
    device const uchar *b = w + ulong(row) * pitch;
    float sums[Tile][2] = {};
#pragma unroll 2
    for (uint col = 0; col < cols; col += 256, b += 272u) {
      float4 u0, v0, u1, v1;
      uint i, step;
      gg_eight<8, false>(b, lane, i, step, u0, v0);
      gg_eight<8, false>(b + (row + 1 < rows ? pitch : 0), lane, i, step, u1, v1);
#pragma unroll
      for (uint k = 0; k < Tile; ++k) {
        device const float *src = x + min(first + k, count - 1) * 8192 + col + i;
        float4 lo = *(device const float4 *)src;
        float4 hi = *(device const float4 *)(src + step);
        sums[k][0] += dot(u0, lo) + dot(v0, hi);
        sums[k][1] += dot(u1, lo) + dot(v1, hi);
      }
    }
#pragma unroll
    for (uint k = 0; k < Tile; ++k) {
      float val0 = simd_sum(sums[k][0]);
      float val1 = simd_sum(sums[k][1]);
      if (!lane) {
        if (val0 > best_v[k]) { best_v[k] = val0; best_i[k] = row; }
        if (row + 1 < rows && val1 > best_v[k]) { best_v[k] = val1; best_i[k] = row + 1; }
      }
    }
  }
  if (!lane) {
#pragma unroll
    for (uint k = 0; k < Tile; ++k) {
      sm_val[k * 4u + sg] = best_v[k];
      sm_id[k * 4u + sg] = best_i[k];
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0 && lane < Tile) {
    uint tok = first + lane;
    if (tok < count) {
      float bv = sm_val[lane * 4u];
      uint bi = sm_id[lane * 4u];
#pragma unroll
      for (uint s = 1; s < 4; ++s) {
        float v = sm_val[lane * 4u + s];
        uint id = sm_id[lane * 4u + s];
        if (v > bv || (v == bv && id < bi)) { bv = v; bi = id; }
      }
      device float *dst = a + 18u * 65536u + tok * 8192u;
      dst[tg] = bv;
      dst[2048u + tg] = float(bi);
    }
  }
}

template <uint Tile>
inline void gg_head_argmax_tile_r1(device const uchar *w, device const float *x,
                                   device float *a, uint cols, uint rows,
                                   uint count, uint tg, uint sg, uint lane,
                                   threadgroup float *sm_val,
                                   threadgroup uint *sm_id) {
  const uint pitch = (cols / 256) * 272u;
  float best_v[Tile];
  uint best_i[Tile];
#pragma unroll
  for (uint k = 0; k < Tile; ++k) {
    best_v[k] = -INFINITY;
    best_i[k] = 248320u;
  }
  uint base = tg * 128u + sg * 32u;
  for (uint r0 = 0; r0 < 32u; ++r0) {
    uint row = base + r0;
    if (row >= rows)
      break;
    device const uchar *b = w + ulong(row) * pitch;
    float sums[Tile] = {};
#pragma unroll 2
    for (uint col = 0; col < cols; col += 256, b += 272u) {
      float4 u0, v0;
      uint i, step;
      gg_eight<8, false>(b, lane, i, step, u0, v0);
#pragma unroll
      for (uint k = 0; k < Tile; ++k) {
        device const float *src = x + k * 8192 + col + i;
        float4 lo = *(device const float4 *)src;
        float4 hi = *(device const float4 *)(src + step);
        sums[k] += dot(u0, lo) + dot(v0, hi);
      }
    }
#pragma unroll
    for (uint k = 0; k < Tile; ++k) {
      float val0 = simd_sum(sums[k]);
      if (!lane && val0 > best_v[k]) {
        best_v[k] = val0;
        best_i[k] = row;
      }
    }
  }
  if (!lane) {
#pragma unroll
    for (uint k = 0; k < Tile; ++k) {
      sm_val[k * 4u + sg] = best_v[k];
      sm_id[k * 4u + sg] = best_i[k];
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0 && lane < Tile) {
    float bv = sm_val[lane * 4u];
    uint bi = sm_id[lane * 4u];
#pragma unroll
    for (uint s = 1; s < 4; ++s) {
      float v = sm_val[lane * 4u + s];
      uint id = sm_id[lane * 4u + s];
      if (v > bv || (v == bv && id < bi)) { bv = v; bi = id; }
    }
    device float *dst = a + 18u * 65536u + lane * 8192u;
    dst[tg] = bv;
    dst[2048u + tg] = float(bi);
  }
}

kernel void gg_head_argmax_8(constant QParams &p [[buffer(0)]],
                             device float *a [[buffer(1)]],
                             device const uchar *w [[buffer(2)]],
                             uint3 g [[threadgroup_position_in_grid]],
                             uint i [[thread_index_in_threadgroup]],
                             uint l [[thread_index_in_simdgroup]]) {
  threadgroup float sm_val[32];
  threadgroup uint sm_id[32];
  device const float *x = a + p.x * 65536u;
  uint sg = i / 32u;
  uint rows = min(p.m, 248077u);
  if (p.n == 1) gg_head_argmax_tile<1>(w, x, a, p.k, rows, 1, 0, g.x, sg, l, sm_val, sm_id);
  else if (p.n == 2) gg_head_argmax_tile<2>(w, x, a, p.k, rows, p.n, 0, g.x, sg, l, sm_val, sm_id);
  else if (p.n == 3) gg_head_argmax_tile<3>(w, x, a, p.k, rows, p.n, 0, g.x, sg, l, sm_val, sm_id);
  else if (p.n == 4) gg_head_argmax_tile<4>(w, x, a, p.k, rows, p.n, 0, g.x, sg, l, sm_val, sm_id);
  else if (p.n == 5) gg_head_argmax_tile<5>(w, x, a, p.k, rows, p.n, 0, g.x, sg, l, sm_val, sm_id);
  else if (p.n == 6) gg_head_argmax_tile_r1<6>(w, x, a, p.k, rows, p.n, g.x, sg, l, sm_val, sm_id);
  else if (p.n == 7) gg_head_argmax_tile_r1<7>(w, x, a, p.k, rows, p.n, g.x, sg, l, sm_val, sm_id);
  else gg_head_argmax_tile_r1<8>(w, x, a, p.k, rows, p.n, g.x, sg, l, sm_val, sm_id);
}

#undef QW
#undef QARGS
#undef PS
#undef P_SLOT
