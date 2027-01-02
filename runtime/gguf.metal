#include "gguf-blocks.h"

// One SIMD group owns one output row. A specialized entry point lets Metal
// fold the block type, stride, signed bit unpacking and lane offsets at build
// time. The generic path below also handles unaligned widths.
template <uint Type, uint Tile>
inline void gg_rows(device const uchar *weights, device const float *x,
                    device float *y, uint cols, uint rows, uint count, uint row,
                    uint first, uint lane) {
  if (row >= rows)
    return;
  const uint width = gg_width(Type);
  const uint stride = gg_stride(Type);
  device const uchar *b = weights + row * (cols / width) * stride;
  float sums[Tile] = {};
  for (uint col = 0; col < cols; col += width, b += stride) {
#pragma unroll
    for (uint j = 0; j < width; j += 32) {
      float w = gg_value(b, Type, j + lane);
#pragma unroll
      for (uint k = 0; k < Tile; ++k) {
        if (Tile == 1 || first + k < count)
          sums[k] += w * x[(first + k) * cols + col + j + lane];
      }
    }
  }
#pragma unroll
  for (uint k = 0; k < Tile; ++k) {
    float val = simd_sum(sums[k]);
    if (!lane && first + k < count)
      y[(first + k) * rows + row] = val;
  }
}

// One lane unpacks both halves of four adjacent bytes. Each SIMD group
// streams a complete 256-weight block and shares it across the token tile.
template <uint Type, bool Prepared = false>
inline void gg_eight(device const uchar *b, uint lane, thread uint &i,
                     thread uint &step, thread float4 &u, thread float4 &v) {
  uint off = lane * 4;
  if (Type == 12 || Type == 13) {
    uint g = (lane >> 3) * 2;
    uint j = off & 31;
    i = g * 32 + j;
    step = 32;
    // Unpack four codes at once. The mask keeps shifts from carrying
    // bits across byte boundaries. Both halves reuse the same header.
    uint word = ((device const uint *)(b + (Type == 12 ? 16 : 48)))[lane];
    uint low = word & 0x0f0f0f0fu, high = (word >> 4) & 0x0f0f0f0fu;
    if (Type == 13) {
      uint plane = ((device const uint *)(b + 16))[lane & 7] >> g;
      low |= (plane & 0x01010101u) << 4;
      high |= (plane & 0x02020202u) << 3;
    }
    uint4 header = uint4(*(device const packed_uint4 *)b);
    uint shift = 8 * (g & 3);
    uint a = header.y >> shift, d = header.z >> shift, c = header.w >> shift;
    uint sc = g < 4 ? a & 0x3f3f : (c & 0x0f0f) | ((a & 0xc0c0) >> 2);
    uint mn = g < 4 ? d & 0x3f3f : ((c >> 4) & 0x0f0f) | ((d & 0xc0c0) >> 2);
    float2 factors = float2(as_type<half2>(header.x));
    u = float4(as_type<uchar4>(low)) * (factors.x * (sc & 255)) -
        factors.y * (mn & 255);
    v = float4(as_type<uchar4>(high)) * (factors.x * (sc >> 8)) -
        factors.y * (mn >> 8);
  } else if (Type == 23 || Type == 20) {
    uint g = lane / 4;
    i = 32 * g + off % 16;
    step = 16;
    float scale;
    if (Type == 23) {
      uint lo = (b[4 + g / 2] >> (4 * (g % 2))) & 15;
      uint hi = (b[2 + g / 4] >> (2 * (g % 4))) & 3;
      scale = gg_half(b) * (int(lo | (hi << 4)) - 32);
      uchar4 w4 = as_type<uchar4>(*(device const uint *)(b + 8 + off));
      u = float4(gg_levels[w4[0] & 15], gg_levels[w4[1] & 15],
                 gg_levels[w4[2] & 15], gg_levels[w4[3] & 15]) * scale;
      v = float4(gg_levels[w4[0] >> 4], gg_levels[w4[1] >> 4],
                 gg_levels[w4[2] >> 4], gg_levels[w4[3] >> 4]) * scale;
      return;
    } else {
      b += g * 18;
      scale = gg_half(b);
      b += 2 + off % 16;
    }
    for (uint k = 0; k < 4; ++k) {
      u[k] = scale * gg_levels[b[k] & 15];
      v[k] = scale * gg_levels[b[k] >> 4];
    }
  } else if (Type == 14) {
    uint halfBlock = lane >> 4;
    uint j = off & 63;
    i = halfBlock * 128 + j;
    step = 64;
    uint4 q, bits;
#pragma unroll
    for (uint z = 0; z < 4; ++z) {
      q[z] = b[halfBlock * 64 + j + z];
      bits[z] = b[128 + halfBlock * 32 + (j & 31) + z] >> (2 * (j >> 5));
    }
    float scale = gg_half(b + 208);
    u = (float4((q & 15) | ((bits & 3) << 4)) - 32.f) *
        (scale * float(as_type<char>(b[192 + i / 16])));
    v = (float4((q >> 4) | (bits & 48)) - 32.f) *
        (scale * float(as_type<char>(b[196 + i / 16])));
  } else if (Type == 8) {
    i = lane * 8;
    step = 4;
    if (Prepared) {
      float scale = float(((device const half *)(b + 256))[lane / 4]);
      uint2 pair = ((device const uint2 *)b)[lane];
      u = float4(as_type<char4>(pair.x)) * scale;
      v = float4(as_type<char4>(pair.y)) * scale;
      return;
    }
    b += (lane / 4) * 34;
    float scale = float(*(device const half *)b);
    ushort4 q = *(device const packed_ushort4 *)(b + 2 + (lane & 3) * 8);
    u = float4(as_type<char4>(ushort2(q.x, q.y))) * scale;
    v = float4(as_type<char4>(ushort2(q.z, q.w))) * scale;
  } else if (Type == 30) {
    i = lane * 8;
    step = 4;
    device const ushort4 *src = (device const ushort4 *)b + 2 * lane;
    u = as_type<float4>(uint4(src[0]) << 16);
    v = as_type<float4>(uint4(src[1]) << 16);
  } else {
    i = lane * 8;
    step = 4;
    for (uint k = 0; k < 4; ++k) {
      u[k] = gg_value(b, Type, i + k);
      v[k] = gg_value(b, Type, i + k + 4);
    }
  }
}

template <uint Type, uint Tile, bool Prepared = false>
inline void gg_tile(device const uchar *weights, device const float *x,
                    device float *y, uint cols, uint rows, uint count, uint row,
                    uint first, uint lane, uint xs, uint ys) {
  // Sharing each input load across adjacent output rows reduces L1 traffic.
  const uint R = 2;
  row *= R;
  if (row >= rows)
    return;
  const uint stride = (256 / gg_width(Type)) * gg_stride(Type);
  uint pitch = (cols / 256) * stride;
  device const uchar *b = weights + row * pitch;
  float sums[Tile][R] = {};
#pragma unroll 2
  for (uint col = 0; col < cols; col += 256, b += stride) {
    float4 u[R], v[R];
    uint i, step;
#pragma unroll
    for (uint r = 0; r < R; ++r)
      gg_eight<Type, Prepared>(b + (row + r < rows ? r : 0) * pitch, lane, i,
                               step, u[r], v[r]);
#pragma unroll
    for (uint k = 0; k < Tile; ++k) {
      device const float *src = x + min(first + k, count - 1) * xs + col + i;
      float4 lo = *(device const float4 *)src;
      float4 hi = *(device const float4 *)(src + step);
#pragma unroll
      for (uint r = 0; r < R; ++r)
        sums[k][r] += dot(u[r], lo) + dot(v[r], hi);
    }
  }
#pragma unroll
  for (uint k = 0; k < Tile; ++k) {
#pragma unroll
    for (uint r = 0; r < R; ++r) {
      float val = simd_sum(sums[k][r]);
      if (!lane && first + k < count && row + r < rows)
        y[(first + k) * ys + row + r] = val;
    }
  }
}

#define GG_PROJECT(TYPE)                                                       \
  kernel void gg_project_##TYPE(                                               \
      device const uchar *w [[buffer(0)]],                                     \
      device const float *x [[buffer(1)]], device float *y [[buffer(2)]],      \
      constant uint &cols [[buffer(3)]], constant uint &rows [[buffer(4)]],    \
      constant uint &count [[buffer(5)]],                                      \
      uint2 group [[threadgroup_position_in_grid]],                            \
      uint lane [[thread_index_in_simdgroup]],                                 \
      uint sg [[simdgroup_index_in_threadgroup]]) {                            \
    uint row = group.x * 4 + sg;                                               \
    if (cols % 256 == 0) {                                                     \
      if (count == 1)                                                          \
        gg_tile<TYPE, 1>(w, x, y, cols, rows, count, row, 0, lane, cols,       \
                         rows);                                                \
      else if (count <= 4)                                                     \
        gg_tile<TYPE, 4>(w, x, y, cols, rows, count, row, 0, lane, cols,       \
                         rows);                                                \
      else if (count == 5)                                                     \
        gg_tile<TYPE, 5>(w, x, y, cols, rows, count, row, 0, lane, cols,       \
                         rows);                                                \
      else if (count == 6)                                                     \
        gg_tile<TYPE, 6>(w, x, y, cols, rows, count, row, 0, lane, cols,       \
                         rows);                                                \
      else                                                                     \
        gg_tile<TYPE, 8>(w, x, y, cols, rows, count, row, group.y * 8, lane,   \
                         cols, rows);                                          \
    } else if (count == 1)                                                     \
      gg_rows<TYPE, 1>(w, x, y, cols, rows, count, row, 0, lane);              \
    else                                                                       \
      gg_rows<TYPE, 4>(w, x, y, cols, rows, count, row, group.y * 4, lane);    \
  }

GG_PROJECT(8)
GG_PROJECT(11)
GG_PROJECT(12)
GG_PROJECT(13)
GG_PROJECT(14)
GG_PROJECT(20)
GG_PROJECT(21)
GG_PROJECT(23)
GG_PROJECT(30)
#undef GG_PROJECT

// Router scores in slot 18 are dead after top-k. Build one list per
// selected expert and assign it to its first (position, rank) pair.
kernel void gg_routes(constant QParams &p [[buffer(0)]],
                      device float *a [[buffer(1)]],
                      uint i [[thread_index_in_threadgroup]]) {
  threadgroup uint ids[64];
  uint n = p.n * 8;
  if (i < n)
    ids[i] = uint(a[19 * 65536 + (i / 8) * 8192 + i % 8]);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (i >= n)
    return;
  device uint *slots = (device uint *)(a + 18 * 65536) + 9 * i;
  slots[0] = 0;
  for (uint j = 0; j < i; j++)
    if (ids[i] == ids[j])
      return;
  uint count = 0;
  for (uint j = i; j < n && count < 8; j++)
    if (ids[i] == ids[j])
      slots[++count] = j;
  slots[0] = count;
}

// Consume a packed expert once per group of up to four matching rows.
// Preserve the original dot order and scatter into original route slots.
template <uint Type, uint K, uint M, uint N>
inline void gg_expert(device const uchar *w, device const float *x,
                      device float *y, device const uint *slots, uint row,
                      uint lane) {
  const uint stride = (256 / gg_width(Type)) * gg_stride(Type);
  const uint pitch = (K / 256) * stride;
  uint used = slots[0];
  if (!used)
    return;
  w += row * pitch;
  for (uint start = 0; start < used; start += N) {
    uint in[N], out[N];
    float2 acc[N] = {};
#pragma unroll
    for (uint t = 0; t < N; ++t) {
      uint id = slots[1 + min(start + t, used - 1)];
      in[t] = (id / 8) * 8192 + (K == 512 ? (id % 8) * 512 : 0);
      out[t] = (id / 8) * (K == 512 ? 16384 : 8192) + (id % 8) * M;
    }
#pragma unroll
    for (uint j = 0; j < K / 256; ++j) {
      uint i, step;
      float4 u0, v0, u1, v1;
      gg_eight<Type>(w + j * stride, lane, i, step, u0, v0);
      gg_eight<Type>(w + j * stride + pitch, lane, i, step, u1, v1);
#pragma unroll
      for (uint t = 0; t < N; ++t) {
        device const float *src = x + in[t] + j * 256 + i;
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

// Single-pass R=1 routed expert for hot experts (used = 5..8): reads weights ONCE.
template <uint Type, uint K, uint M, uint N>
inline void gg_expert_r1(device const uchar *w, device const float *x,
                         device float *y, device const uint *slots, uint row,
                         uint lane) {
  const uint stride = (256 / gg_width(Type)) * gg_stride(Type);
  const uint pitch = (K / 256) * stride;
  uint used = slots[0];
  uint in[N], out[N];
#pragma unroll
  for (uint t = 0; t < N; ++t) {
    uint id = slots[1 + min(t, used - 1)];
    in[t] = (id / 8) * 8192 + (K == 512 ? (id % 8) * 512 : 0);
    out[t] = (id / 8) * (K == 512 ? 16384 : 8192) + (id % 8) * M;
  }
#pragma unroll
  for (uint r0 = 0; r0 < 2; ++r0) {
    device const uchar *wr = w + (row + r0) * pitch;
    float acc[N] = {};
#pragma unroll
    for (uint j = 0; j < K / 256; ++j) {
      uint i, step;
      float4 u0, v0;
      gg_eight<Type>(wr + j * stride, lane, i, step, u0, v0);
#pragma unroll
      for (uint t = 0; t < N; ++t) {
        device const float *src = x + in[t] + j * 256 + i;
        float4 lo = *(device const float4 *)src;
        float4 hi = *(device const float4 *)(src + step);
        acc[t] += dot(u0, lo) + dot(v0, hi);
      }
    }
#pragma unroll
    for (uint t = 0; t < N; ++t) {
      float val = simd_sum(acc[t]);
      if (!lane && t < used)
        y[out[t] + row + r0] = val;
    }
  }
}

template <uint Type, uint K, uint M>
inline void gg_routed(device const uchar *w, device const float *x,
                      device float *y, device const uint *slots, uint row,
                      uint lane) {
  if (slots[0] == 1)
    gg_expert<Type, K, M, 1>(w, x, y, slots, row, lane);
  else if (slots[0] == 2)
    gg_expert<Type, K, M, 2>(w, x, y, slots, row, lane);
  else if (slots[0] == 3)
    gg_expert<Type, K, M, 3>(w, x, y, slots, row, lane);
  else if (slots[0] == 4)
    gg_expert<Type, K, M, 4>(w, x, y, slots, row, lane);
  else if (slots[0] == 5)
    gg_expert_r1<Type, K, M, 5>(w, x, y, slots, row, lane);
  else if (slots[0] == 6)
    gg_expert_r1<Type, K, M, 6>(w, x, y, slots, row, lane);
  else if (slots[0] == 7)
    gg_expert_r1<Type, K, M, 7>(w, x, y, slots, row, lane);
  else if (slots[0])
    gg_expert_r1<Type, K, M, 8>(w, x, y, slots, row, lane);
}

// Qwen4 slots are strided by 8192 floats per position. Expert selection
// stays on device, sharing one dispatch for all eight routes and all rows.
template <uint Type, bool Prepared = false>
inline void gg_graph(constant QParams &p, device float *a,
                     device const uchar *w, uint3 g, uint row, uint lane) {
  uint t = g.y;
  bool expert = p.mode == 2 || p.mode == 3;
  uint route = expert ? min(255u, uint(a[19 * 65536 + t * 8192 + g.z])) : 0;
  uint stride = p.mode >= 4 ? 248320 : (p.mode == 3 ? 16384 : 8192);
  device const float *x = a + p.x * 65536;
  device float *y = a + p.y * 65536;
  if (p.mode == 5) {
    x += 8192;
    y += 248320 + (p.m == 320 ? 95744 : 0);
  }
  if (expert) {
    w += route * p.m * (p.k / gg_width(Type)) * gg_stride(Type);
    device uint *slots = (device uint *)(a + 18 * 65536) + 9 * (t * 8 + g.z);
    if (p.mode == 3 && (Type == 13 || Type == 14))
      gg_routed<Type, 512, 2048>(w, x, y, slots, row * 2, lane);
    else if (p.mode == 2 && (Type == 12 || Type == 13 || Type == 23))
      gg_routed<Type, 2048, 512>(w, x, y, slots, row * 2, lane);
    else {
      x += t * 8192 + (p.mode == 3 ? 512 * g.z : 0);
      y += t * stride + p.m * g.z;
      gg_tile<Type, 1>(w, x, y, p.k, p.m, 1, row, 0, lane, 8192, stride);
    }
    return;
  }
  if (p.n == 1)
    gg_tile<Type, 1, Prepared>(w, x, y, p.k, p.m, 1, row, 0, lane, 8192,
                               stride);
  else if (p.n == 2)
    gg_tile<Type, 2, Prepared>(w, x, y, p.k, p.m, p.n, row, 0, lane, 8192,
                               stride);
  else if (p.n == 3)
    gg_tile<Type, 3, Prepared>(w, x, y, p.k, p.m, p.n, row, 0, lane, 8192,
                               stride);
  else if (p.n == 4)
    gg_tile<Type, 4, Prepared>(w, x, y, p.k, p.m, p.n, row, 0, lane, 8192,
                               stride);
  else if (p.n == 5)
    gg_tile<Type, 5, Prepared>(w, x, y, p.k, p.m, p.n, row, 0, lane, 8192,
                               stride);
  else if (p.n == 6)
    gg_tile<Type, 3, Prepared>(w, x, y, p.k, p.m, p.n, row, g.y * 3, lane,
                               8192, stride);
  else
    gg_tile<Type, 4, Prepared>(w, x, y, p.k, p.m, p.n, row, g.y * 4, lane,
                               8192, stride);
}

#define GG_GRAPH(T)                                                            \
  kernel void gg_graph_##T(constant QParams &p [[buffer(0)]],                  \
                           device float *a [[buffer(1)]],                      \
                           device const uchar *w [[buffer(2)]],                \
                           uint3 g [[threadgroup_position_in_grid]],           \
                           uint i [[thread_index_in_threadgroup]],             \
                           uint l [[thread_index_in_simdgroup]]) {             \
    gg_graph<T>(p, a, w, g, g.x * 4 + i / 32, l);                              \
  }
GG_GRAPH(8)
GG_GRAPH(11)
GG_GRAPH(12)
GG_GRAPH(13)
GG_GRAPH(14)
GG_GRAPH(20)
GG_GRAPH(21)
GG_GRAPH(23)
GG_GRAPH(30)
#undef GG_GRAPH

kernel void gg_graph_p8(constant QParams &p [[buffer(0)]],
                        device float *a [[buffer(1)]],
                        device const uchar *w [[buffer(2)]],
                        uint3 g [[threadgroup_position_in_grid]],
                        uint i [[thread_index_in_threadgroup]],
                        uint l [[thread_index_in_simdgroup]]) {
  gg_graph<8, true>(p, a, w, g, g.x * 4 + i / 32, l);
}

// 4 rows per SIMD group for Q8_0 shared projections (n = 1..8):
// halves L1 x traffic and doubles memory-level parallelism, 100% FP32-exact.
template <uint Tile, bool Prepared>
inline void gg_tile_q8_r4(device const uchar *weights, device const float *x,
                          device float *y, uint cols, uint rows, uint count,
                          uint first, uint row, uint lane) {
  row *= 4u;
  if (row >= rows)
    return;
  const uint pitch = (cols / 256u) * 272u;
  device const uchar *b = weights + ulong(row) * pitch;
  float4 sums[Tile] = {};
#pragma unroll 2
  for (uint col = 0; col < cols; col += 256u, b += 272u) {
    float4 u0, v0, u1, v1, u2, v2, u3, v3;
    uint i, step;
    gg_eight<8, Prepared>(b, lane, i, step, u0, v0);
    gg_eight<8, Prepared>(b + (row + 1 < rows ? pitch : 0), lane, i, step, u1, v1);
    gg_eight<8, Prepared>(b + (row + 2 < rows ? 2 * pitch : 0), lane, i, step, u2, v2);
    gg_eight<8, Prepared>(b + (row + 3 < rows ? 3 * pitch : 0), lane, i, step, u3, v3);
#pragma unroll
    for (uint k = 0; k < Tile; ++k) {
      device const float *src = x + min(first + k, count - 1) * 8192u + col + i;
      float4 lo = *(device const float4 *)src;
      float4 hi = *(device const float4 *)(src + step);
      sums[k] += float4(dot(u0, lo) + dot(v0, hi), dot(u1, lo) + dot(v1, hi),
                        dot(u2, lo) + dot(v2, hi), dot(u3, lo) + dot(v3, hi));
    }
  }
#pragma unroll
  for (uint k = 0; k < Tile; ++k) {
    float4 val = simd_sum(sums[k]);
    if (!lane && first + k < count) {
      if (row + 3 < rows)
        *(device float4 *)(y + (first + k) * 8192u + row) = val;
      else {
        for (uint r = 0; r < 4 && row + r < rows; ++r)
          y[(first + k) * 8192u + row + r] = val[r];
      }
    }
  }
}

template <bool Prepared>
inline void gg_graph_q8_r4_impl(constant QParams &p, device float *a,
                                device const uchar *w, uint3 g, uint row,
                                uint lane) {
  device const float *x = a + p.x * 65536u;
  device float *y = a + p.y * 65536u;
  if (p.n == 1) gg_tile_q8_r4<1, Prepared>(w, x, y, p.k, p.m, 1, 0, row, lane);
  else if (p.n == 2) gg_tile_q8_r4<2, Prepared>(w, x, y, p.k, p.m, p.n, 0, row, lane);
  else if (p.n == 3) gg_tile_q8_r4<3, Prepared>(w, x, y, p.k, p.m, p.n, 0, row, lane);
  else if (p.n == 4) gg_tile_q8_r4<4, Prepared>(w, x, y, p.k, p.m, p.n, 0, row, lane);
  else if (p.n == 5) gg_tile_q8_r4<5, Prepared>(w, x, y, p.k, p.m, p.n, 0, row, lane);
  else if (p.n == 6) gg_tile_q8_r4<3, Prepared>(w, x, y, p.k, p.m, p.n, g.y * 3, row, lane);
  else gg_tile_q8_r4<4, Prepared>(w, x, y, p.k, p.m, p.n, g.y * 4, row, lane);
}

kernel void gg_graph_8_r4(constant QParams &p [[buffer(0)]],
                          device float *a [[buffer(1)]],
                          device const uchar *w [[buffer(2)]],
                          uint3 g [[threadgroup_position_in_grid]],
                          uint i [[thread_index_in_threadgroup]],
                          uint l [[thread_index_in_simdgroup]]) {
  gg_graph_q8_r4_impl<false>(p, a, w, g, g.x * 4 + i / 32, l);
}

kernel void gg_graph_p8_r4(constant QParams &p [[buffer(0)]],
                           device float *a [[buffer(1)]],
                           device const uchar *w [[buffer(2)]],
                           uint3 g [[threadgroup_position_in_grid]],
                           uint i [[thread_index_in_threadgroup]],
                           uint l [[thread_index_in_simdgroup]]) {
  gg_graph_q8_r4_impl<true>(p, a, w, g, g.x * 4 + i / 32, l);
}

// The draft alone tolerates lossy weights. A SIMD group prepares 64
// BF16 values once. The target still verifies with its original GGUF.
kernel void gg_pack_draft(device const ushort2 *src [[buffer(0)]],
                          device uint *dst [[buffer(1)]],
                          constant uint &groups [[buffer(2)]],
                          uint g [[threadgroup_position_in_grid]],
                          uint l [[thread_index_in_simdgroup]]) {
  float2 v = as_type<float2>(uint2(src[g * 32 + l]) << 16);
  float lo = simd_min(min(v.x, v.y)), hi = simd_max(max(v.x, v.y));
  float scale = (hi - lo) / 15.f;
  uint2 q =
      scale > 0.f ? uint2(clamp(round((v - lo) / scale), 0.f, 15.f)) : uint2(0);
  uint code = (q.x | (q.y << 4)) << (8 * (l % 4));
  code |= simd_shuffle_xor(code, 1);
  code |= simd_shuffle_xor(code, 2);
  if (!(l % 4))
    dst[g * 8 + l / 4] = code;
  if (!l)
    dst[groups * 8 + g] = as_type<uint>(half2(scale, lo));
}

// Coalesced 32-row SoA packer for DFlash2 affine 4-bit weights (m % 32 == 0, k % 64 == 0).
// Each (tileRow = row/32, blk = col/64) tile is 288 uints (1152 B):
//   [0..255]:   4 sub-blocks (j=0..3) x 32 rows x 2 uints (coalesced per simdgroup)
//   [256..287]: 32 half2(scale, lo)
kernel void gg_pack_draft_soa32(device const ushort2 *src [[buffer(0)]],
                                device uint *dst [[buffer(1)]],
                                constant uint2 &dims [[buffer(2)]],
                                uint g [[threadgroup_position_in_grid]],
                                uint l [[thread_index_in_simdgroup]]) {
  float2 v = as_type<float2>(uint2(src[g * 32 + l]) << 16);
  float lo = simd_min(min(v.x, v.y)), hi = simd_max(max(v.x, v.y));
  float scale = (hi - lo) / 15.f;
  uint2 q =
      scale > 0.f ? uint2(clamp(round((v - lo) / scale), 0.f, 15.f)) : uint2(0);
  uint code = (q.x | (q.y << 4)) << (8 * (l % 4));
  code |= simd_shuffle_xor(code, 1);
  code |= simd_shuffle_xor(code, 2);
  uint blocks = dims.y;
  uint row = g / blocks;
  uint blk = g % blocks;
  uint tileBase = ((row >> 5) * blocks + blk) * 288u;
  uint out = row & 31u;
  if (!(l % 4)) {
    uint sub = l / 4;
    uint j = sub >> 1;
    uint u2 = sub & 1u;
    dst[tileBase + (j * 32u + out) * 2u + u2] = code;
  }
  if (!l)
    dst[tileBase + 256u + out] = as_type<uint>(half2(scale, lo));
}

template <uint N>
inline void gg_draft_tiles(constant QParams &p, device float *a, device uint *w,
                           uint row, uint l) {
  uint stride = p.k / 8;
  uint base = row * stride;
  device half2 *scales = (device half2 *)(w + p.m * stride);
  uint ss = p.prev == 6656 ? 131072u : 65536u;
  uint src = (p.x == 21 && p.k > 10240 ? 24 : p.x) * ss;
  float2 acc[N] = {};
  for (uint j = l; j < stride; j += 32) {
    uint u = w[base + j], v = w[base + j + stride];
    float2 s = float2(scales[(base + j) / 8]);
    float2 t = float2(scales[(base + j + stride) / 8]);
    float4 u0 = q4_unpack(ushort(u), s.x, s.y),
           u1 = q4_unpack(ushort(u >> 16), s.x, s.y);
    float4 v0 = q4_unpack(ushort(v), t.x, t.y),
           v1 = q4_unpack(ushort(v >> 16), t.x, t.y);
#pragma unroll
    for (uint r = 0; r < N; ++r) {
      device float4 *x =
          (device float4 *)(a + src + min(r, p.n - 1) * max(8192u, p.k) +
                            j * 8);
      acc[r] +=
          float2(dot(u0, x[0]) + dot(u1, x[1]), dot(v0, x[0]) + dot(v1, x[1]));
    }
  }
#pragma unroll
  for (uint r = 0; r < N; ++r) {
    float2 val = simd_sum(acc[r]);
    if (!l && r < p.n)
      *(device float2 *)(a + p.y * ss + r * max(8192u, p.m) + row) = val;
  }
}

kernel void gg_draft(constant QParams &p [[buffer(0)]],
                     device float *a [[buffer(1)]],
                     device uint *w [[buffer(2)]],
                     uint g [[threadgroup_position_in_grid]],
                     uint sg [[simdgroup_index_in_threadgroup]],
                     uint l [[thread_index_in_simdgroup]]) {
  uint row = 8 * g + 2 * sg;
  if (row >= p.m)
    return;
  if (p.n <= 4)
    gg_draft_tiles<4>(p, a, w, row, l);
  else if (p.n <= 8)
    gg_draft_tiles<8>(p, a, w, row, l);
  else
    gg_draft_tiles<16>(p, a, w, row, l);
}

#include "gguf-mpp.metal"
