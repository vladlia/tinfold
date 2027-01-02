#if __METAL_VERSION__ >= 400 &&                                                \
    __has_include(<MetalPerformancePrimitives/MetalPerformancePrimitives.h>)
// Apple family 10, 16 token rows by 32 outputs. Each lane fills four
// columns with four adjacent coefficients for each half of a 32-value
// quantization group. Accumulate in float. The caller pads input storage
// to at least 16 rows and only active rows are published.
#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>
using namespace mpp::tensor_ops;
// An IQ4_XS byte indexes one value in each half of the 32-input group.
// All levels are small integers, exactly representable in half precision.
// Look up both together, retaining the original float scale multiplication.
#define GG_PAIR(i, j) half2(gg_levels[i], gg_levels[j])
#define GG_PAIR_ROW(j) GG_PAIR(0,j), GG_PAIR(1,j), GG_PAIR(2,j), GG_PAIR(3,j), \
                       GG_PAIR(4,j), GG_PAIR(5,j), GG_PAIR(6,j), GG_PAIR(7,j), \
                       GG_PAIR(8,j), GG_PAIR(9,j), GG_PAIR(10,j), GG_PAIR(11,j), \
                       GG_PAIR(12,j), GG_PAIR(13,j), GG_PAIR(14,j), GG_PAIR(15,j)
constant half2 gg_pairs[256] = {
  GG_PAIR_ROW(0), GG_PAIR_ROW(1), GG_PAIR_ROW(2), GG_PAIR_ROW(3),
  GG_PAIR_ROW(4), GG_PAIR_ROW(5), GG_PAIR_ROW(6), GG_PAIR_ROW(7),
  GG_PAIR_ROW(8), GG_PAIR_ROW(9), GG_PAIR_ROW(10), GG_PAIR_ROW(11),
  GG_PAIR_ROW(12), GG_PAIR_ROW(13), GG_PAIR_ROW(14), GG_PAIR_ROW(15)
};
#undef GG_PAIR_ROW
#undef GG_PAIR

template <class Op, class L, class R>
inline auto gg_accumulator(thread Op &op, thread L &, thread R &) {
  return op.template get_destination_cooperative_tensor<L, R, float>();
}
template <class Acc>
inline void gg_store_split(thread Acc &acc, threadgroup float *partial,
                           device float *y, uint n, uint pitchOut, uint row,
                           uint r, uint c, uint sg, uint l, uint baseRow = 0) {
  // Four SIMD groups share 32 output columns. Store partial sums by
  // fragment element so adjacent lanes can read them contiguously.
#pragma unroll
  for (uint k = 0; k < 16; ++k)
    partial[sg * 512 + k * 32 + l] = acc[k];
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint k = sg; k < 16; k += 4) {
    uint rr = baseRow + r + 8 * ((k / 4) & 1);
    if (rr >= n)
      continue;
    float sum = 0;
#pragma unroll
    for (uint f = 0; f < 4; ++f)
      sum += partial[f * 512 + k * 32 + l];
    y[rr * pitchOut + row + 16 * (k / 8) + 4 * c + k % 4] = sum;
  }
}

template <uint T, bool Packed, bool Split, uint M = 16>
inline void gg_mpp_tile(device const uchar *w, device half *x, device float *y,
                        uint cols, uint shapeY, uint row, uint l, uint n,
                        uint pitchOut, uint sg, threadgroup float *partial,
                        uint baseRow = 0) {
  constexpr auto desc =
      matmul2d_descriptor(M, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, M>(), array<int, 2>{1, int(cols)});
  };
  auto a = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, a, b);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++)
    acc[t] = 0;
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  constexpr uint size = T == 11   ? 110
                        : T == 12 ? 144
                        : T == 14 ? 210
                        : T == 13 ? 176
                        : T == 20 ? 144
                        : T == 21 ? 110
                        : T == 8  ? 272
                                  : 136;
  uint pitch = (cols / 256) * size;
  if (row < shapeY) {
    // Increase parallelism for layer projections. The much wider vocabulary
    // head already fills the GPU and retains its original summation order.
  for (uint col = Split ? sg * 256 : 0; col < cols; col += Split ? 1024 : 256) {
    // Each IQ4_XS header covers all eight 32-input groups. Keep the
    // four output rows' scale bits in registers for this entire K block.
    uint2 iqHeader[4];
    float threeD[4];
    uint threeScales[4];
    uchar4 k3HmLo[4], k3HmHi[4];
    ushort k3Sc[4][6];
    if constexpr (T == 23) {
      device const uchar *tile = w + row * pitch + (col / 256) * 32 * size;
#pragma unroll
      for (uint z = 0; z < 4; ++z) {
        uint out = 8 * z + r;
        device const uchar *header =
            Packed ? tile + 128 * 32 + out * 8
                   : w + (row + out) * pitch + (col / 256) * size;
        iqHeader[z] = uint2(*(device const packed_uint2 *)header);
      }
    } else if constexpr (T == 11) {
#pragma unroll
      for (uint z = 0; z < 4; ++z) {
        device const uchar *meta =
            w + (row + r + 8 * z) * pitch + (col / 256) * size;
        device const uchar2 *hm = (device const uchar2 *)(meta + c * 4);
        k3HmLo[z] = uchar4(hm[0], hm[1]);
        k3HmHi[z] = uchar4(hm[8], hm[9]);
        device const ushort *sc = (device const ushort *)(meta + 96);
#pragma unroll
        for (uint s = 0; s < 6; ++s)
          k3Sc[z][s] = sc[s];
        threeD[z] = gg_half(meta + 108);
      }
    } else if constexpr (T == 21) {
#pragma unroll
      for (uint z = 0; z < 4; ++z) {
        device const uchar *meta =
            w + (row + r + 8 * z) * pitch + (col / 256) * size;
        threeD[z] = gg_half(meta);
        device const ushort *sc = (device const ushort *)(meta + 106);
        threeScales[z] = uint(sc[0]) | (uint(sc[1]) << 16);
      }
    }
    // Q6 has separate low and high planes. Expanding two groups at a time
    // increases register pressure on the vocabulary and output projections.
    // Decode four K-block groups together so they share a scale word.
    constexpr bool four = Packed && (M == 16 || M == 8) && (T == 12 || T == 13);
#pragma clang loop unroll_count(M == 64 || T == 14 ? 1 : four ? 4 : 2)
    for (uint j = 0; j < 8; j++) {
      auto second =
          op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
      for (uint z = 0; z < 4; z++) {
        device const uchar *tile = w + row * pitch + (col / 256) * 32 * size;
        uint m = T == 23 ? 8 : T == 14 ? 18 : 16;
        device const uchar *meta =
            (Packed && T != 8)
                ? tile + (size - m) * 32 + (8 * z + r) * m
                : w + (row + r + 8 * z) * pitch + (col / 256) * size;
        if constexpr (T == 11) {
          uint scLo = ((k3Sc[z][j & 3] >> (4 * (j >> 2))) & 15) |
                      (((k3Sc[z][4 + (j & 1)] >> (2 * (j >> 1))) & 3) << 4);
          uint scHi = (((k3Sc[z][j & 3] >> (8 + 4 * (j >> 2))) & 15)) |
                      (((k3Sc[z][4 + (j & 1)] >> (8 + 2 * (j >> 1))) & 3) << 4);
          float scaleLo = threeD[z] * float(int(scLo) - 32);
          float scaleHi = threeD[z] * float(int(scHi) - 32);
          device const uchar2 *ql =
              (device const uchar2 *)(meta + 32 + (j >> 2) * 32 + c * 4);
          uchar4 qLo = uchar4(ql[0], ql[1]);
          uchar4 qHi = uchar4(ql[8], ql[9]);
          uint shift = 2 * (j & 3);
#pragma unroll
          for (uint k = 0; k < 4; ++k) {
            int vl = int((qLo[k] >> shift) & 3) - (((k3HmLo[z][k] >> j) & 1) ? 0 : 4);
            int vh = int((qHi[k] >> shift) & 3) - (((k3HmHi[z][k] >> j) & 1) ? 0 : 4);
            b[4 * z + k] = half(float(vl) * scaleLo);
            second[4 * z + k] = half(float(vh) * scaleHi);
          }
          continue;
        }
        if constexpr (T == 21) {
          float scale = threeD[z] * float(1 + 2 * ((threeScales[z] >> (4 * j)) & 15));
          uint qh = meta[66 + j];
          uint idxLo = uint(meta[2 + j * 8 + c]) | (((qh >> c) & 1) << 8);
          uint idxHi = uint(meta[2 + j * 8 + 4 + c]) | (((qh >> (4 + c)) & 1) << 8);
          uchar4 vLo = as_type<uchar4>(gg_grid[idxLo]);
          uchar4 vHi = as_type<uchar4>(gg_grid[idxHi]);
          uint sLo = meta[74 + j * 4 + (c >> 1)] >> (4 * (c & 1));
          uint sHi = meta[74 + j * 4 + 2 + (c >> 1)] >> (4 * (c & 1));
#pragma unroll
          for (uint k = 0; k < 4; ++k) {
            float vl = (sLo & (1u << k)) ? -float(vLo[k]) : float(vLo[k]);
            float vh = (sHi & (1u << k)) ? -float(vHi[k]) : float(vHi[k]);
            b[4 * z + k] = half(vl * scale);
            second[4 * z + k] = half(vh * scale);
          }
          continue;
        }
        float scale, upperScale = 0, bias = 0;
        if (T == 14) {
          device const uchar *sc = meta + (Packed ? 0 : 192);
          float d = gg_half(sc + 16);
          scale = d * (int(sc[j * 2] ^ 128) - 128);
          upperScale = d * (int(sc[1 + j * 2] ^ 128) - 128);
        } else if (T == 8) {
          scale = Packed ? float(((device const half *)(meta + 256))[j])
                         : gg_half(meta + j * 34);
        } else if (T == 20) {
          scale = gg_half(meta + (Packed ? j * 2 : j * 18));
        } else if (T == 23) {
          // Consume one six-bit scale per group with fixed shifts. The
          // bottom half of x holds the block multiplier for all eight.
          uint v = iqHeader[z].y & 15;
          uint h = (iqHeader[z].x >> 16) & 3;
          iqHeader[z].y >>= 4;
          scale = float(as_type<half2>(iqHeader[z].x).x) * (int(v | (h << 4)) - 32);
          iqHeader[z].x = (iqHeader[z].x & 65535u) | ((iqHeader[z].x >> 2) & 0xffff0000u);
        } else {
          // K blocks keep the scales and minima in twelve interleaved
          // bytes. Load the header once, including from 4-byte aligned
          // file views, and select the group in registers.
          uint4 header = uint4(*(device const packed_uint4 *)meta);
          float2 factors = float2(as_type<half2>(header.x));
          // Reconstruct the last four six-bit fields in parallel. Each
          // byte takes two high bits from the first word and a low nibble.
          uint sc = j < 4 ? header.y : ((header.y >> 2) & 0x30303030u) |
                                       (header.w & 0x0f0f0f0fu);
          uint mn = j < 4 ? header.z : ((header.z >> 2) & 0x30303030u) |
                                       ((header.w >> 4) & 0x0f0f0f0fu);
          uint shift = 8 * (j & 3);
          scale = factors.x * ((sc >> shift) & 63);
          bias = factors.y * ((mn >> shift) & 63);
        }
        device const uchar *src = meta + (T == 23 ? 8 : T == 12 ? 16 : 48);
        if (T == 23 || (Packed && T == 20)) {
          uint slot = Packed ? (32 * j + 8 * z + r) * 4 + c : j * 4 + c;
          uchar4 codes = ((device const uchar4 *)(Packed ? tile : src))[slot];
#pragma unroll
          for (uint k = 0; k < 4; k++) {
            float2 pair = float2(gg_pairs[codes[k]]) * scale;
            b[4 * z + k] = half(pair.x);
            second[4 * z + k] = half(pair.y);
          }
          continue;
        }
        ushort4 lo, hi;
        if (Packed && T != 8) {
          uint pos = (32 * j + 8 * z + r) * 4 + c;
          uint codes = ((device const uint *)tile)[pos];
          uint low = codes & 0x0f0f0f0fu;
          uint high = (codes >> 4) & 0x0f0f0f0fu;
          if (T == 13) {
            // Map nibble bits 0..3 onto byte bits 0, 8, 16 and 24.
            // The multiplier has bits set at 0, 7, 14 and 21.
            uint bits = tile[4096 + pos];
            low |= (((bits & 15) * 0x204081u) & 0x01010101u) << 4;
            high |= (((bits >> 4) * 0x204081u) & 0x01010101u) << 4;
          }
          lo = ushort4(as_type<uchar4>(low));
          hi = ushort4(as_type<uchar4>(high));
          if (T == 14) {
            ushort bits = ((device const ushort *)(tile + 4096))[pos];
            ushort4 plane = ushort4(bits) >> ushort4(0, 2, 4, 6);
            lo = (lo | ((plane & 3) << 4)) - 32;
            hi = (hi | ((plane >> 4) & 48)) - 32;
          }
        } else if (T == 14) {
          // Q6_K blocks are only two-byte aligned. Each half-group has
          // its own signed scale and shares the high plane with three peers.
          auto low = (device const uchar2 *)(meta + (j / 4) * 64 +
                                             (j & 1) * 32 + c * 4);
          auto high =
              (device const uchar2 *)(meta + 128 + (j / 4) * 32 + c * 4);
          for (uint h = 0; h < 2; h++) {
            ushort4 a = ushort4(uchar4(low[h * 8], low[h * 8 + 1]));
            ushort4 d = ushort4(uchar4(high[h * 8], high[h * 8 + 1]));
            ushort4 v = ((a >> (4 * ((j / 2) & 1))) & 15) |
                        (((d >> (2 * (j % 4))) & 3) << 4);
            if (h)
              hi = v - 32;
            else
              lo = v - 32;
          }
        } else if (T == 8) {
          device const char2 *p = (device const char2 *)(
              Packed ? (meta + j * 32 + c * 4) : (meta + j * 34 + 2 + c * 4));
          lo = ushort4(short4(char4(p[0], p[1])));
          hi = ushort4(short4(char4(p[8], p[9])));
        } else if (T == 20) {
          device const uchar2 *p =
              (device const uchar2 *)(meta + j * 18 + 2 + c * 4);
          ushort4 v = ushort4(uchar4(p[0], p[1]));
          lo = v & 15;
          hi = v >> 4;
        } else {
          uint idx = (j / 2) * 8 + c;
          lo = (ushort4(((device const uchar4 *)src)[idx]) >> (4 * (j % 2))) &
               15;
          hi = (ushort4(((device const uchar4 *)src)[idx + 4]) >>
                (4 * (j % 2))) &
               15;
          if (T == 13) {
            lo |= ((ushort4(((device const uchar4 *)(meta + 16))[c]) >> j) & 1)
                  << 4;
            hi |= ((ushort4(((device const uchar4 *)(meta + 16))[c + 4]) >> j) &
                   1)
                  << 4;
          }
        }
        if constexpr (T == 12) {
          half hScale = half(scale);
          half hNegBias = half(-bias);
#pragma unroll
          for (uint k = 0; k < 4; k++) {
            b[4 * z + k] = fma(half(lo[k]), hScale, hNegBias);
            second[4 * z + k] = fma(half(hi[k]), hScale, hNegBias);
          }
        } else {
#pragma unroll
          for (uint k = 0; k < 4; k++) {
            b[4 * z + k] =
                half((T == 20 ? float(gg_levels[lo[k]]) : float(short(lo[k]))) *
                         scale -
                     bias);
            second[4 * z + k] =
                half((T == 20 ? float(gg_levels[hi[k]]) : float(short(hi[k]))) *
                         (T == 14 ? upperScale : scale) -
                     bias);
          }
        }
      }
#pragma unroll
      for (uint k = 0; k < 2; k++) {
        auto slice = left(baseRow * cols + col + j * 32 + k * 16);
        if (k == 0)
          op.run(slice, b, acc);
        else
          op.run(slice, second, acc);
      }
    }
  }
  }
  if constexpr (Split && M == 8) {
    auto dst = tensor(partial + 256u * sg, extents<int, 32, 8>(),
                      array<int, 2>{1, 32});
    acc.store(dst);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint i = sg; i < 8u && baseRow + i < n; i += 4u) {
      uint j = i * 32u + l;
      y[(baseRow + i) * pitchOut + row + l] =
          partial[j] + partial[256u + j] + partial[512u + j] + partial[768u + j];
    }
    return;
  }
  if constexpr (!Split && M == 8) {
    if (row < shapeY) {
      auto dst = tensor(partial + 256u * sg, extents<int, 32, 8>(),
                        array<int, 2>{1, 32});
      acc.store(dst);
      simdgroup_barrier(mem_flags::mem_threadgroup);
      for (uint i = 0u; i < 8u && baseRow + i < n; ++i)
        y[(baseRow + i) * pitchOut + row + l] = partial[256u * sg + i * 32u + l];
    }
    return;
  }
  if constexpr (Split && M == 32) {
    // Store in row order so the last group can mask incomplete tiles.
    auto dst = tensor(partial + 1024 * sg, extents<int, 32, 32>(),
                      array<int, 2>{1, 32});
    acc.store(dst);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint i = sg; i < 32 && baseRow + i < n; i += 4) {
      uint j = i * 32 + l;
      float sum = partial[j] + partial[1024 + j] + partial[2048 + j] +
                  partial[3072 + j];
      y[(baseRow + i) * pitchOut + row + l] = sum;
    }
    return;
  }
  if (Split) {
    if (row < shapeY)
      gg_store_split(acc, partial, y, n, pitchOut, row, r, c, sg, l, baseRow);
    return;
  }
  if constexpr (M > 16) {
    if (row < shapeY) {
      if (baseRow + M <= n) {
        auto dst = tensor(y + baseRow * pitchOut + row, extents<int, 32, M>(),
                          array<int, 2>{1, int(pitchOut)});
        acc.store(dst);
      } else {
        auto dst = tensor(partial, extents<int, 32, M>(),
                          array<int, 2>{1, 32});
        acc.store(dst);
        simdgroup_barrier(mem_flags::mem_threadgroup);
        for (uint i = 0; i < M && baseRow + i < n; ++i)
          y[(baseRow + i) * pitchOut + row + l] = partial[i * 32u + l];
      }
    }
    return;
  }
  if (row >= shapeY) return;
#pragma unroll
  for (uint halfRow = 0; halfRow < 2; ++halfRow) {
    uint outputRow = baseRow + r + halfRow * 8;
    if (outputRow >= n) continue;
#pragma unroll
    for (uint t = 0; t < 2; t++) {
      float4 val;
#pragma unroll
      for (uint k = 0; k < 4; k++)
        val[k] = acc[t * 8 + halfRow * 4 + k];
      *(device float4 *)(y + outputRow * pitchOut + row + 16 * t + 4 * c) = val;
    }
  }
}
// MPP consumes a half activation tile. Keep the gate arithmetic in float
// and round once, exactly where the separate activation cast would.
kernel void gg_swiglu_half(device const float4 *gate [[buffer(0)]],
                           device const float4 *up [[buffer(1)]],
                           device half4 *dst [[buffer(2)]],
                           constant uint &count [[buffer(3)]],
                           uint i [[thread_position_in_grid]]) {
  if (i < count / 4) {
    float4 g = gate[i];
    dst[i] = half4((g / (1.f + exp(-g))) * up[i]);
  }
}

// One group per source block. Each thread writes a pair of four-value
// columns, one from each half of the 32-input group. All metadata and
// fifth bits survive without a floating point round trip.
kernel void gg_rearrange(device const uchar *src [[buffer(0)]],
                         device uchar *dst [[buffer(1)]],
                         constant uint2 &shape [[buffer(2)]],
                         uint id [[threadgroup_position_in_grid]],
                         uint l [[thread_index_in_simdgroup]]) {
  uint type = shape.x, blocks = shape.y;
  uint size = type == 14 ? 210 : type == 13 ? 176 : (type == 12 || type == 20) ? 144 : 136;
  uint meta = type == 14 ? 18 : type == 23 ? 8 : 16;
  uint row = id / blocks, r = row % 32;
  src += ulong(id) * ulong(size);
  dst += ulong((row / 32) * blocks + id % blocks) * 32ul * ulong(size);
  uint g = l / 4, c = l % 4;
  uint slot = (g * 32 + r) * 4 + c;
  if (type == 14) {
    if (l < 18)
      dst[6144u + r * 18u + l] = src[192u + l];
    device const uchar2 *low =
        (device const uchar2 *)(src + (g / 4) * 64 + (g & 1) * 32 + c * 4);
    device const uchar2 *high =
        (device const uchar2 *)(src + 128 + (g / 4) * 32 + c * 4);
    uint shL = 4 * ((g / 2) & 1);
    uint shH = 2 * (g % 4);
    uchar4 a0 = uchar4(low[0], low[1]);
    uchar4 a1 = uchar4(low[8], low[9]);
    uchar4 d0 = uchar4(high[0], high[1]);
    uchar4 d1 = uchar4(high[8], high[9]);
    uint lo4 = (uint((a0.x >> shL) & 15)) | (uint((a0.y >> shL) & 15) << 8) |
               (uint((a0.z >> shL) & 15) << 16) | (uint((a0.w >> shL) & 15) << 24);
    uint hi4 = (uint((a1.x >> shL) & 15)) | (uint((a1.y >> shL) & 15) << 8) |
               (uint((a1.z >> shL) & 15) << 16) | (uint((a1.w >> shL) & 15) << 24);
    ((device uint *)dst)[slot] = lo4 | (hi4 << 4);
    uint hbits = 0;
    for (uint k = 0; k < 4; ++k) {
      hbits |= uint((d0[k] >> shH) & 3) << (2 * k);
      hbits |= uint((d1[k] >> shH) & 3) << (8 + 2 * k);
    }
    ((device ushort *)(dst + 4096u))[slot] = ushort(hbits);
    return;
  }
  // IQ4_NL has eight independent 18-byte groups per 256 columns.
  // Keep each half scale intact and reuse the IQ4_XS code layout.
  if (type == 20) {
    device const ushort *sub = (device const ushort *)(src + 18 * g);
    if (!c) ((device ushort *)(dst + 4096))[r * 8 + g] = sub[0];
    ((device ushort2 *)dst)[slot] = ushort2(sub[1 + 2 * c], sub[2 + 2 * c]);
    return;
  }
  if (l < meta)
    dst[(size - meta) * 32 + r * meta + l] = src[l];
  if (type == 23) {
    ((device uint *)dst)[slot] = ((device const uint *)(src + 8))[l];
    return;
  }
  device const uint *q =
      (device const uint *)(src + size - 128) + (g / 2) * 8 + c;
  uint shift = 4 * (g & 1);
  ((device uint *)dst)[slot] =
      ((q[0] >> shift) & 0x0f0f0f0f) | (((q[4] >> shift) & 0x0f0f0f0f) << 4);
  if (type == 13) {
    uint bits = 0;
    for (uint k = 0; k < 4; k++) {
      bits |= ((src[16 + 4 * c + k] >> g) & 1) << k;
      bits |= ((src[32 + 4 * c + k] >> g) & 1) << (k + 4);
    }
    dst[4096 + slot] = uchar(bits);
  }
}

// Rearrange Q8_0 (32 rows x 256 cols = 8704 B/tile) into 32-row SoA tiles:
//   [0..8191]:    int8 quants laid out as ((j*2 + h)*32 + r)*4 + c (128B coalesced)
//   [8192..8703]: half scales laid out as j*32 + r
kernel void gg_rearrange_q8_soa32(device const uchar *src [[buffer(0)]],
                                  device uchar *dst [[buffer(1)]],
                                  constant uint2 &shape [[buffer(2)]],
                                  uint id [[threadgroup_position_in_grid]],
                                  uint r [[thread_index_in_simdgroup]]) {
  uint blocks = shape.x;
  uint tileRow = id / blocks;
  uint blk = id % blocks;
  uint rowIdx = tileRow * 32u + r;
  device uchar *dstTile = dst + ulong(id) * 8704ul;
  device uint *dstQ = (device uint *)dstTile;
  device half *dstS = (device half *)(dstTile + 8192u);
  if (rowIdx >= shape.y) {
    for (uint j = 0; j < 8u; ++j) {
      dstS[j * 32u + r] = half(0);
      for (uint h = 0; h < 2u; ++h)
        for (uint c = 0; c < 4u; ++c)
          dstQ[((j * 2u + h) * 32u + r) * 4u + c] = 0u;
    }
    return;
  }
  device const uchar *srcRow =
      src + (ulong(rowIdx) * ulong(blocks) + ulong(blk)) * 272ul;
  for (uint j = 0; j < 8u; ++j) {
    device const uchar *sub = srcRow + j * 34u;
    dstS[j * 32u + r] = *(device const half *)sub;
    device const uchar *q = sub + 2u;
    for (uint h = 0; h < 2u; ++h) {
      for (uint c = 0; c < 4u; ++c) {
        device const ushort *q16 =
            (device const ushort *)(q + h * 16u + c * 4u);
        dstQ[((j * 2u + h) * 32u + r) * 4u + c] =
            uint(q16[0]) | (uint(q16[1]) << 16);
      }
    }
  }
}

// Batched 2D FP32 -> FP16 activation cast with zero-padding for rows >= n.
// shape = {cols, n, srcRowStrideFloats, dstRows}
kernel void gg_cast_f16_2d(device const float4 *src [[buffer(0)]],
                           device half4 *dst [[buffer(1)]],
                           constant uint4 &shape [[buffer(2)]],
                           uint2 t [[thread_position_in_grid]]) {
  uint cols4 = shape.x >> 2;
  if (t.x < cols4 && t.y < shape.w) {
    dst[t.y * cols4 + t.x] =
        t.y < shape.y ? half4(src[t.y * (shape.z >> 2) + t.x]) : half4(0);
  }
}

template <uint M, bool Split>
inline void gg_mpp_soa8_tile(device const uchar *w, device half *x,
                             device float *y, uint cols, uint shapeY, uint row,
                             uint l, uint n, uint pitchOut, uint sg,
                             threadgroup float *partial, uint baseRow = 0) {
  constexpr auto desc =
      matmul2d_descriptor(M, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, M>(), array<int, 2>{1, int(cols)});
  };
  auto a = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, a, b);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++)
    acc[t] = 0;
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint blocks = cols >> 8;
  uint tileRow = row >> 5;
  if (row < shapeY) {
    for (uint col = Split ? sg * 256u : 0u; col < cols;
         col += Split ? 1024u : 256u) {
      uint blk = col >> 8;
      device const uchar *tile =
          w + (ulong(tileRow) * ulong(blocks) + ulong(blk)) * 8704ul;
      device const uint *tileQ = (device const uint *)tile;
      device const half *tileS = (device const half *)(tile + 8192u);
#pragma unroll 2
      for (uint j = 0; j < 8u; ++j) {
        auto second =
            op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
        for (uint z = 0; z < 4u; ++z) {
          uint out = 8u * z + r;
          half scale = tileS[j * 32u + out];
          char4 lo = as_type<char4>(tileQ[((j * 2u) * 32u + out) * 4u + c]);
          char4 hi =
              as_type<char4>(tileQ[((j * 2u + 1u) * 32u + out) * 4u + c]);
#pragma unroll
          for (uint k = 0; k < 4u; ++k) {
            b[4 * z + k] = half(lo[k]) * scale;
            second[4 * z + k] = half(hi[k]) * scale;
          }
        }
        auto s0 = left(baseRow * cols + col + j * 32u);
        auto s1 = left(baseRow * cols + col + j * 32u + 16u);
        op.run(s0, b, acc);
        op.run(s1, second, acc);
      }
    }
  }
  if constexpr (Split) {
    if (row < shapeY) {
      auto dst = tensor(partial + sg * M * 32u, extents<int, 32, M>(),
                        array<int, 2>{1, 32});
      acc.store(dst);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (row < shapeY) {
      for (uint rr = sg; rr < min(M, n - baseRow); rr += 4u) {
        float sum = partial[0u * M * 32u + rr * 32u + l] +
                    partial[1u * M * 32u + rr * 32u + l] +
                    partial[2u * M * 32u + rr * 32u + l] +
                    partial[3u * M * 32u + rr * 32u + l];
        y[(baseRow + rr) * pitchOut + row + l] = sum;
      }
    }
    return;
  }
  if (row >= shapeY) return;
  if constexpr (M == 8) {
    if (n >= 8u && pitchOut == 8192u) {
      auto dst = tensor(y + baseRow * pitchOut + row, extents<int, 32, 8>(),
                        array<int, 2>{1, 8192});
      acc.store(dst);
    } else {
      auto dst = tensor(partial + sg * 256u, extents<int, 32, 8>(),
                        array<int, 2>{1, 32});
      acc.store(dst);
      simdgroup_barrier(mem_flags::mem_threadgroup);
      for (uint rr = 0; rr < min(8u, n - baseRow); ++rr)
        y[(baseRow + rr) * pitchOut + row + l] = partial[sg * 256u + rr * 32u + l];
    }
    return;
  }
  if constexpr (M > 16) {
    auto dst = tensor(y + baseRow * pitchOut + row, extents<int, 32, M>(),
                      array<int, 2>{1, int(pitchOut)});
    acc.store(dst);
    return;
  }
#pragma unroll
  for (uint halfRow = 0; halfRow < 2; ++halfRow) {
    uint outputRow = baseRow + r + halfRow * 8;
    if (outputRow >= n) continue;
#pragma unroll
    for (uint t = 0; t < 2; t++) {
      float4 val;
#pragma unroll
      for (uint k = 0; k < 4; k++)
        val[k] = acc[t * 8 + halfRow * 4 + k];
      *(device float4 *)(y + outputRow * pitchOut + row + 16 * t + 4 * c) = val;
    }
  }
}

kernel void gg_mpp_m8_soa8(device const uchar *w [[buffer(0)]],
                           device half *x [[buffer(1)]],
                           device float *y [[buffer(2)]],
                           constant uint4 &shape [[buffer(3)]],
                           uint2 g [[threadgroup_position_in_grid]],
                           uint l [[thread_index_in_simdgroup]],
                           uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float partial[1024];
  uint row = g.x * 128u + sg * 32u;
  if (row < shape.y)
    gg_mpp_soa8_tile<8, false>(w, x, y, shape.x, shape.y, row, l, shape.z,
                               shape.w, sg, partial, g.y * 8u);
}

kernel void gg_mpp_m8_soa8_sk(device const uchar *w [[buffer(0)]],
                              device half *x [[buffer(1)]],
                              device float *y [[buffer(2)]],
                              constant uint4 &shape [[buffer(3)]],
                              uint2 g [[threadgroup_position_in_grid]],
                              uint l [[thread_index_in_simdgroup]],
                              uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float partial[1024];
  uint row = g.x * 32u;
  if (row < shape.y)
    gg_mpp_soa8_tile<8, true>(w, x, y, shape.x, shape.y, row, l, shape.z,
                              shape.w, sg, partial, g.y * 8u);
}

// Zero-copy mega-merged DeltaNet qkv (8192) + z (4096) + a (32) + b (32) dispatch.
// 98 TGs x 128 threads: eliminates 90 dispatches/cycle and 1-TG a/b starvation.
kernel void gg_mpp_m8_soa8_qkvzab(device const uchar *w0 [[buffer(0)]],
                                  device const uchar *w1 [[buffer(1)]],
                                  device const uchar *w2 [[buffer(2)]],
                                  device const uchar *w3 [[buffer(3)]],
                                  device half *x [[buffer(4)]],
                                  device float *a [[buffer(5)]],
                                  constant uint4 &shape [[buffer(6)]],
                                  uint g [[threadgroup_position_in_grid]],
                                  uint l [[thread_index_in_simdgroup]],
                                  uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float partial[1024];
  uint n = shape.z;
  if (g < 64u) {
    gg_mpp_soa8_tile<8, false>(w0, x, a + 5u * 65536u, 2048u, 8192u,
                               g * 128u + sg * 32u, l, n, 8192u, sg, partial, 0u);
  } else if (g < 96u) {
    gg_mpp_soa8_tile<8, false>(w1, x, a + 7u * 65536u, 2048u, 4096u,
                               (g - 64u) * 128u + sg * 32u, l, n, 8192u, sg, partial, 0u);
  } else if (g == 96u) {
    gg_mpp_soa8_tile<8, true>(w2, x, a + 8u * 65536u, 2048u, 32u,
                              0u, l, n, 8192u, sg, partial, 0u);
  } else if (g == 97u) {
    gg_mpp_soa8_tile<8, true>(w3, x, a + 16u * 65536u, 2048u, 32u,
                              0u, l, n, 8192u, sg, partial, 0u);
  }
}

// Zero-copy mega-merged Full Attention q (8192) + k (512) + v (512) dispatch.
// 72 TGs x 128 threads: eliminates 20 dispatches/cycle and 16-TG k/v starvation.
kernel void gg_mpp_m8_soa8_qkv(device const uchar *w0 [[buffer(0)]],
                               device const uchar *w1 [[buffer(1)]],
                               device const uchar *w2 [[buffer(2)]],
                               device half *x [[buffer(3)]],
                               device float *a [[buffer(4)]],
                               constant uint4 &shape [[buffer(5)]],
                               uint g [[threadgroup_position_in_grid]],
                               uint l [[thread_index_in_simdgroup]],
                               uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float partial[1024];
  uint n = shape.z;
  if (g < 64u) {
    gg_mpp_soa8_tile<8, false>(w0, x, a + 5u * 65536u, 2048u, 8192u,
                               g * 128u + sg * 32u, l, n, 8192u, sg, partial, 0u);
  } else if (g < 68u) {
    gg_mpp_soa8_tile<8, false>(w1, x, a + 6u * 65536u, 2048u, 512u,
                               (g - 64u) * 128u + sg * 32u, l, n, 8192u, sg, partial, 0u);
  } else if (g < 72u) {
    gg_mpp_soa8_tile<8, false>(w2, x, a + 7u * 65536u, 2048u, 512u,
                               (g - 68u) * 128u + sg * 32u, l, n, 8192u, sg, partial, 0u);
  }
}

// Fused m.down (k=8192, m=260 SoA Q8_0) + q4_low_f16 (op 11) across 81 mix() blocks.
// Eliminates 81 q4_low_f16 dispatches and 81 full GPU barrier drains.
kernel void gg_mpp_m8_soa8_sk_low_f16(device const uchar *w [[buffer(0)]],
                                      device half *x [[buffer(1)]],
                                      device float *y [[buffer(2)]],
                                      device half *yHalf [[buffer(3)]],
                                      constant uint4 &shape [[buffer(4)]],
                                      uint2 g [[threadgroup_position_in_grid]],
                                      uint l [[thread_index_in_simdgroup]],
                                      uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float partial[512];
  // Two threadgroups cover each SoA32 tile without changing the weight layout.
  uint row = g.x * 16u;
  uint cols = shape.x, shapeY = shape.y, n = shape.z, pitchOut = shape.w;
  if (row >= shapeY) return;
  constexpr auto desc =
      matmul2d_descriptor(8, 16, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, 8>(), array<int, 2>{1, int(cols)});
  };
  auto a = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, a, b);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++) acc[t] = 0;
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint blocks = cols >> 8;
  uint tileRow = row >> 5;
  for (uint col = sg * 256u; col < cols; col += 1024u) {
    uint blk = col >> 8;
    device const uchar *tile =
        w + (ulong(tileRow) * ulong(blocks) + ulong(blk)) * 8704ul;
    device const uint *tileQ = (device const uint *)tile;
    device const half *tileS = (device const half *)(tile + 8192u);
#pragma unroll 2
    for (uint j = 0; j < 8u; ++j) {
      auto s0 = left(col + j * 32u);
      auto s1 = left(col + j * 32u + 16u);
      auto sec = op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
      for (uint z = 0; z < 2u; ++z) {
        uint out = (row & 16u) + 8u * z + r;
        half sc = tileS[j * 32u + out];
        char4 lo = as_type<char4>(tileQ[((j * 2u) * 32u + out) * 4u + c]);
        char4 hi = as_type<char4>(tileQ[((j * 2u + 1u) * 32u + out) * 4u + c]);
#pragma unroll
        for (uint k = 0; k < 4u; ++k) {
          b[4 * z + k] = half(lo[k]) * sc;
          sec[4 * z + k] = half(hi[k]) * sc;
        }
      }
      op.run(s0, b, acc);
      op.run(s1, sec, acc);
    }
  }
  auto dst = tensor(partial + sg * 128u, extents<int, 16, 8>(), array<int, 2>{1, 16});
  acc.store(dst);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  // Each half of a SIMD group writes one token's 16 projected rows.
  uint rr = sg * 2u + l / 16u, lane = l % 16u;
  if (rr < n) {
    float sum = partial[0u * 128u + rr * 16u + lane] +
                partial[1u * 128u + rr * 16u + lane] +
                partial[2u * 128u + rr * 16u + lane] +
                partial[3u * 128u + rr * 16u + lane];
    if (row + lane < 256u) {
      float x0 = sum * 0.25f;
      yHalf[rr * 256u + row + lane] = half(x0 * (1.f / (1.f + exp(-x0))));
    } else if (row + lane < shapeY) {
      y[rr * pitchOut + row + lane] = sum;
    }
  } else if (row + lane < 256u) {
    yHalf[rr * 256u + row + lane] = half(0);
  }
}

// Fused Split-K M=8 SoA Q8_0 gate + up + SwiGLU for shared expert FFNs.
kernel void gg_mpp_m8_soa8_gu_sk(device const uchar *wg [[buffer(0)]],
                                 device const uchar *wu [[buffer(1)]],
                                 device half *x [[buffer(2)]],
                                 device float *y [[buffer(3)]],
                                 constant uint4 &shape [[buffer(4)]],
                                 uint2 g [[threadgroup_position_in_grid]],
                                 uint l [[thread_index_in_simdgroup]],
                                 uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float pG[1024];
  threadgroup float pU[1024];
  uint row = g.x * 32u;
  uint cols = shape.x, shapeY = shape.y, n = shape.z, pitchOut = shape.w;
  if (row >= shapeY) return;
  constexpr auto desc =
      matmul2d_descriptor(8, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, 8>(), array<int, 2>{1, int(cols)});
  };
  auto a = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, a, b);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++) acc[t] = 0;
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint blocks = cols >> 8;
  uint tileRow = row >> 5;
  for (uint col = sg * 256u; col < cols; col += 1024u) {
    uint blk = col >> 8;
    ulong toff = (ulong(tileRow) * ulong(blocks) + ulong(blk)) * 8704ul;
    device const uint *gQ = (device const uint *)(wg + toff);
    device const half *gS = (device const half *)(wg + toff + 8192u);
#pragma unroll 2
    for (uint j = 0; j < 8u; ++j) {
      auto s0 = left(col + j * 32u);
      auto s1 = left(col + j * 32u + 16u);
      auto sec = op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
      for (uint z = 0; z < 4u; ++z) {
        uint out = 8u * z + r;
        half sc = gS[j * 32u + out];
        char4 lo = as_type<char4>(gQ[((j * 2u) * 32u + out) * 4u + c]);
        char4 hi = as_type<char4>(gQ[((j * 2u + 1u) * 32u + out) * 4u + c]);
#pragma unroll
        for (uint k = 0; k < 4u; ++k) {
          b[4 * z + k] = half(lo[k]) * sc;
          sec[4 * z + k] = half(hi[k]) * sc;
        }
      }
      op.run(s0, b, acc);
      op.run(s1, sec, acc);
    }
  }
  auto dstG = tensor(pG + sg * 256u, extents<int, 32, 8>(), array<int, 2>{1, 32});
  acc.store(dstG);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++) acc[t] = 0;
  for (uint col = sg * 256u; col < cols; col += 1024u) {
    uint blk = col >> 8;
    ulong toff = (ulong(tileRow) * ulong(blocks) + ulong(blk)) * 8704ul;
    device const uint *uQ = (device const uint *)(wu + toff);
    device const half *uS = (device const half *)(wu + toff + 8192u);
#pragma unroll 2
    for (uint j = 0; j < 8u; ++j) {
      auto s0 = left(col + j * 32u);
      auto s1 = left(col + j * 32u + 16u);
      auto sec = op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
      for (uint z = 0; z < 4u; ++z) {
        uint out = 8u * z + r;
        half sc = uS[j * 32u + out];
        char4 lo = as_type<char4>(uQ[((j * 2u) * 32u + out) * 4u + c]);
        char4 hi = as_type<char4>(uQ[((j * 2u + 1u) * 32u + out) * 4u + c]);
#pragma unroll
        for (uint k = 0; k < 4u; ++k) {
          b[4 * z + k] = half(lo[k]) * sc;
          sec[4 * z + k] = half(hi[k]) * sc;
        }
      }
      op.run(s0, b, acc);
      op.run(s1, sec, acc);
    }
  }
  auto dstU = tensor(pU + sg * 256u, extents<int, 32, 8>(), array<int, 2>{1, 32});
  acc.store(dstU);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint rr = sg; rr < min(8u, n); rr += 4u) {
    float gv = pG[0u * 256u + rr * 32u + l] + pG[1u * 256u + rr * 32u + l] +
               pG[2u * 256u + rr * 32u + l] + pG[3u * 256u + rr * 32u + l];
    float uv = pU[0u * 256u + rr * 32u + l] + pU[1u * 256u + rr * 32u + l] +
               pU[2u * 256u + rr * 32u + l] + pU[3u * 256u + rr * 32u + l];
    y[rr * pitchOut + row + l] = gv * (1.f / (1.f + exp(-gv))) * uv;
  }
}

// Fused Split-K M=8 SoA Q8_0 gate + up + SwiGLU writing directly to FP16 scratch
// for shared FFN down projection (eliminates gg_cast_f16_2d and S(10) conflict).
kernel void gg_mpp_m8_soa8_gu_sk_f16(device const uchar *wg [[buffer(0)]],
                                     device const uchar *wu [[buffer(1)]],
                                     device half *x [[buffer(2)]],
                                     device half *yHalf [[buffer(3)]],
                                     constant uint4 &shape [[buffer(4)]],
                                     uint2 g [[threadgroup_position_in_grid]],
                                     uint l [[thread_index_in_simdgroup]],
                                     uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float pG[1024];
  threadgroup float pU[1024];
  uint row = g.x * 32u;
  uint cols = shape.x, shapeY = shape.y, n = shape.z;
  if (row >= shapeY) return;
  constexpr auto desc =
      matmul2d_descriptor(8, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, 8>(), array<int, 2>{1, int(cols)});
  };
  auto a = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, a, b);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++) acc[t] = 0;
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint blocks = cols >> 8;
  uint tileRow = row >> 5;
  for (uint col = sg * 256u; col < cols; col += 1024u) {
    uint blk = col >> 8;
    ulong toff = (ulong(tileRow) * ulong(blocks) + ulong(blk)) * 8704ul;
    device const uint *gQ = (device const uint *)(wg + toff);
    device const half *gS = (device const half *)(wg + toff + 8192u);
#pragma unroll 2
    for (uint j = 0; j < 8u; ++j) {
      auto s0 = left(col + j * 32u);
      auto s1 = left(col + j * 32u + 16u);
      auto sec = op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
      for (uint z = 0; z < 4u; ++z) {
        uint out = 8u * z + r;
        half sc = gS[j * 32u + out];
        char4 lo = as_type<char4>(gQ[((j * 2u) * 32u + out) * 4u + c]);
        char4 hi = as_type<char4>(gQ[((j * 2u + 1u) * 32u + out) * 4u + c]);
#pragma unroll
        for (uint k = 0; k < 4u; ++k) {
          b[4 * z + k] = half(lo[k]) * sc;
          sec[4 * z + k] = half(hi[k]) * sc;
        }
      }
      op.run(s0, b, acc);
      op.run(s1, sec, acc);
    }
  }
  auto dstG = tensor(pG + sg * 256u, extents<int, 32, 8>(), array<int, 2>{1, 32});
  acc.store(dstG);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++) acc[t] = 0;
  for (uint col = sg * 256u; col < cols; col += 1024u) {
    uint blk = col >> 8;
    ulong toff = (ulong(tileRow) * ulong(blocks) + ulong(blk)) * 8704ul;
    device const uint *uQ = (device const uint *)(wu + toff);
    device const half *uS = (device const half *)(wu + toff + 8192u);
#pragma unroll 2
    for (uint j = 0; j < 8u; ++j) {
      auto s0 = left(col + j * 32u);
      auto s1 = left(col + j * 32u + 16u);
      auto sec = op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
      for (uint z = 0; z < 4u; ++z) {
        uint out = 8u * z + r;
        half sc = uS[j * 32u + out];
        char4 lo = as_type<char4>(uQ[((j * 2u) * 32u + out) * 4u + c]);
        char4 hi = as_type<char4>(uQ[((j * 2u + 1u) * 32u + out) * 4u + c]);
#pragma unroll
        for (uint k = 0; k < 4u; ++k) {
          b[4 * z + k] = half(lo[k]) * sc;
          sec[4 * z + k] = half(hi[k]) * sc;
        }
      }
      op.run(s0, b, acc);
      op.run(s1, sec, acc);
    }
  }
  auto dstU = tensor(pU + sg * 256u, extents<int, 32, 8>(), array<int, 2>{1, 32});
  acc.store(dstU);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint rr = sg; rr < 8u; rr += 4u) {
    if (rr < n) {
      float gv = pG[0u * 256u + rr * 32u + l] + pG[1u * 256u + rr * 32u + l] +
                 pG[2u * 256u + rr * 32u + l] + pG[3u * 256u + rr * 32u + l];
      float uv = pU[0u * 256u + rr * 32u + l] + pU[1u * 256u + rr * 32u + l] +
                 pU[2u * 256u + rr * 32u + l] + pU[3u * 256u + rr * 32u + l];
      yHalf[rr * shapeY + row + l] = half(gv * (1.f / (1.f + exp(-gv))) * uv);
    } else {
      yHalf[rr * shapeY + row + l] = half(0);
    }
  }
}

// Fused m.up (k=256, m=8192 SoA Q8_0) + q4_mix_f16 (op 12) across 81 mix() blocks.
// Eliminates 81 dispatches, 81 barriers, and 41 MiB/cycle of slot 3 traffic.
// Grid: 64 threadgroups of 128 threads, 32 output columns per group.
kernel void gg_mpp_m8_soa8_mix_f16(device const uchar *w [[buffer(0)]],
                                   device half *x [[buffer(1)]],
                                   device float *a [[buffer(2)]],
                                   device half *yHalf [[buffer(3)]],
                                   constant uint4 &shape [[buffer(4)]],
                                   uint tg [[threadgroup_position_in_grid]],
                                   uint l [[thread_index_in_simdgroup]],
                                   uint sg [[simdgroup_index_in_threadgroup]]) {
  // Project one stream per SIMD group, then combine in stream order.
  threadgroup float sm[1024];
  uint jBase = tg * 32u;
  uint n = shape.z;
  constexpr auto desc =
      matmul2d_descriptor(8, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, 8>(), array<int, 2>{1, 256});
  };
  auto la = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint tileRow = tg + sg * 64u;
  device const uchar *tile = w + ulong(tileRow) * 8704ul;
  device const uint *tileQ = (device const uint *)tile;
  device const half *tileS = (device const half *)(tile + 8192u);
  auto acc = gg_accumulator(op, la, b);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++) acc[t] = 0;
#pragma unroll 2
  for (uint j = 0; j < 8u; ++j) {
    auto second =
        op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
    for (uint z = 0; z < 4u; ++z) {
      uint out = 8u * z + r;
      half scale = tileS[j * 32u + out];
      char4 lo = as_type<char4>(tileQ[((j * 2u) * 32u + out) * 4u + c]);
      char4 hi =
          as_type<char4>(tileQ[((j * 2u + 1u) * 32u + out) * 4u + c]);
#pragma unroll
      for (uint k = 0; k < 4u; ++k) {
        b[4 * z + k] = half(lo[k]) * scale;
        second[4 * z + k] = half(hi[k]) * scale;
      }
    }
    auto s0 = left(j * 32u);
    auto s1t = left(j * 32u + 16u);
    op.run(s0, b, acc);
    op.run(s1t, second, acc);
  }
  auto dst = tensor(sm + sg * 256u, extents<int, 32, 8>(), array<int, 2>{1, 32});
  acc.store(dst);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  device const float *s1 = a + 65536u;
  device float *s4 = a + 4u * 65536u;
  for (uint t = sg; t < 8u; t += 4u) {
    if (t < n) {
      float sum = 0.f;
#pragma unroll
      for (uint h = 0; h < 4u; ++h) {
        float v = sm[h * 256u + t * 32u + l];
        sum += s1[t * 8192u + h * 2048u + jBase + l] * (1.f / (1.f + exp(-v)));
      }
      float out = sum * 0.25f;
      s4[t * 8192u + jBase + l] = out;
      yHalf[t * 2048u + jBase + l] = half(out);
    } else {
      yHalf[t * 2048u + jBase + l] = half(0);
    }
  }
}

kernel void gg_mpp_soa8(device const uchar *w [[buffer(0)]],
                        device half *x [[buffer(1)]],
                        device float *y [[buffer(2)]],
                        constant uint4 &shape [[buffer(3)]],
                        uint2 g [[threadgroup_position_in_grid]],
                        uint l [[thread_index_in_simdgroup]],
                        uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float partial[1];
  uint row = g.x * 128u + sg * 32u;
  if (row < shape.y)
    gg_mpp_soa8_tile<16, false>(w, x, y, shape.x, shape.y, row, l, shape.z,
                                shape.w, sg, partial, g.y * 16u);
}

kernel void gg_mpp_m64_soa8(device const uchar *w [[buffer(0)]],
                            device half *x [[buffer(1)]],
                            device float *y [[buffer(2)]],
                            constant uint4 &shape [[buffer(3)]],
                            uint2 g [[threadgroup_position_in_grid]],
                            uint l [[thread_index_in_simdgroup]],
                            uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float partial[1];
  uint row = g.x * 128u + sg * 32u;
  if (row < shape.y)
    gg_mpp_soa8_tile<64, false>(w, x, y, shape.x, shape.y, row, l, shape.z,
                                shape.w, sg, partial, g.y * 64u);
}

// Fused M=8 MPP lm_head + per-TG argmax over min(m, 248077u) rows.
// Writes 1944 partials directly into slot 18 for q4_best (op 22).
kernel void gg_head_argmax_soa8(device const uchar *w [[buffer(0)]],
                                device half *x [[buffer(1)]],
                                device float *a [[buffer(2)]],
                                constant uint4 &shape [[buffer(3)]],
                                uint tg [[threadgroup_position_in_grid]],
                                uint l [[thread_index_in_simdgroup]],
                                uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float sm_tile[1024];
  threadgroup float sm_val[32];
  threadgroup uint sm_id[32];
  uint cols = shape.x;
  uint rows = min(shape.y, 248077u);
  uint n = shape.z;
  uint baseRow = tg * 128u + sg * 32u;
  if (baseRow < rows) {
    constexpr auto desc =
        matmul2d_descriptor(8, 32, 16, false, true, false,
                            matmul2d_descriptor::mode::multiply_accumulate);
    matmul2d<desc, execution_simdgroup> op;
    auto left = [&](uint p) {
      return tensor(x + p, extents<int, 16, 8>(), array<int, 2>{1, int(cols)});
    };
    auto la = left(0);
    auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
    auto acc = gg_accumulator(op, la, b);
#pragma unroll
    for (uint t = 0; t < acc.get_capacity(); t++)
      acc[t] = 0;
    uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
    uint c = (l & 1) + ((l >> 2) & 2);
    uint blocks = cols >> 8;
    uint tileRow = baseRow >> 5;
    for (uint col = 0; col < cols; col += 256u) {
      uint blk = col >> 8;
      device const uchar *tile =
          w + (ulong(tileRow) * ulong(blocks) + ulong(blk)) * 8704ul;
      device const uint *tileQ = (device const uint *)tile;
      device const half *tileS = (device const half *)(tile + 8192u);
#pragma unroll 2
      for (uint j = 0; j < 8u; ++j) {
        auto second =
            op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
        for (uint z = 0; z < 4u; ++z) {
          uint out = 8u * z + r;
          half scale = tileS[j * 32u + out];
          char4 lo = as_type<char4>(tileQ[((j * 2u) * 32u + out) * 4u + c]);
          char4 hi =
              as_type<char4>(tileQ[((j * 2u + 1u) * 32u + out) * 4u + c]);
#pragma unroll
          for (uint k = 0; k < 4u; ++k) {
            b[4 * z + k] = half(lo[k]) * scale;
            second[4 * z + k] = half(hi[k]) * scale;
          }
        }
        auto s0 = left(col + j * 32u);
        auto s1 = left(col + j * 32u + 16u);
        op.run(s0, b, acc);
        op.run(s1, second, acc);
      }
    }
    auto dst = tensor(sm_tile + sg * 256u, extents<int, 32, 8>(),
                      array<int, 2>{1, 32});
    acc.store(dst);
    simdgroup_barrier(mem_flags::mem_threadgroup);
    uint rowId = baseRow + l;
    for (uint t = 0; t < n; ++t) {
      float v = rowId < rows ? sm_tile[sg * 256u + t * 32u + l] : -INFINITY;
      float pk = simd_max(v);
      uint id = simd_min(v == pk ? rowId : 248320u);
      if (!l) {
        sm_val[t * 4u + sg] = pk;
        sm_id[t * 4u + sg] = id;
      }
    }
  } else if (!l) {
    for (uint t = 0; t < n; ++t) {
      sm_val[t * 4u + sg] = -INFINITY;
      sm_id[t * 4u + sg] = 248320u;
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0 && l < n) {
    float bv = sm_val[l * 4u];
    uint bi = sm_id[l * 4u];
#pragma unroll
    for (uint s = 1; s < 4u; ++s) {
      float v = sm_val[l * 4u + s];
      uint id = sm_id[l * 4u + s];
      if (v > bv || (v == bv && id < bi)) {
        bv = v;
        bi = id;
      }
    }
    device float *dst = a + 18u * 65536u + l * 8192u;
    dst[tg] = bv;
    dst[2048u + tg] = float(bi);
  }
}

// Fused M=8 MPP draft lm_head (96,064 rows = 0..95743 + 248000..248319) +
// per-shard top-16 shortlist directly into slot 17 for q4_candidates.
// Eliminates writing/reading 6.95 MiB of FP32 logits and q4_shortlist.
kernel void gg_draft_head_shortlist_soa8(device const uchar *w [[buffer(0)]],
                                         device half *x [[buffer(1)]],
                                         device float *a [[buffer(2)]],
                                         constant uint4 &shape [[buffer(3)]],
                                         uint tg [[threadgroup_position_in_grid]],
                                         uint l [[thread_index_in_simdgroup]],
                                         uint sg [[simdgroup_index_in_threadgroup]]) {
  uint cols = shape.x;
  uint totalTiles = shape.y >> 5;
  uint mainTiles = totalTiles - 10u;
  uint n = shape.z;
  uint chunks = totalTiles <= 1024u ? 1u : (totalTiles <= 2048u ? 2u : 3u);
  uint tileBase = tg * (chunks * 4u);
  if (tileBase >= totalTiles) {
    if (!l) {
      for (uint t = sg; t < n; t += 4u) {
        device float *dst = a + 17u * 65536u + (t + 1u) * 8192u;
        for (uint r = 0u; r < 16u; ++r) {
          dst[r * 256u + tg] = -INFINITY;
          dst[4096u + r * 256u + tg] = 0.f;
        }
      }
    }
    return;
  }
  threadgroup float sm_tile[1024];
  threadgroup float sm_topV[7 * 16];
  threadgroup uint sm_topI[7 * 16];
  constexpr auto desc =
      matmul2d_descriptor(8, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, 8>(), array<int, 2>{1, int(cols)});
  };
  auto la = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint blocks = cols >> 8;
  for (uint ch = 0u; ch < chunks; ++ch) {
    uint tileIdx = tileBase + ch * 4u + sg;
    if (tileIdx < totalTiles) {
      uint srcTileRow = tileIdx < mainTiles ? tileIdx : (7750u + tileIdx - mainTiles);
      auto acc = gg_accumulator(op, la, b);
#pragma unroll
      for (uint t = 0; t < acc.get_capacity(); t++)
        acc[t] = 0;
      for (uint col = 0; col < cols; col += 256u) {
        uint blk = col >> 8;
        device const uchar *tile =
            w + (ulong(srcTileRow) * ulong(blocks) + ulong(blk)) * 8704ul;
        device const uint *tileQ = (device const uint *)tile;
        device const half *tileS = (device const half *)(tile + 8192u);
#pragma unroll 2
        for (uint j = 0; j < 8u; ++j) {
          auto second =
              op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
          for (uint z = 0; z < 4u; ++z) {
            uint out = 8u * z + r;
            half scale = tileS[j * 32u + out];
            char4 lo = as_type<char4>(tileQ[((j * 2u) * 32u + out) * 4u + c]);
            char4 hi =
                as_type<char4>(tileQ[((j * 2u + 1u) * 32u + out) * 4u + c]);
#pragma unroll
            for (uint k = 0; k < 4u; ++k) {
              b[4 * z + k] = half(lo[k]) * scale;
              second[4 * z + k] = half(hi[k]) * scale;
            }
          }
          auto s0 = left(col + j * 32u);
          auto s1 = left(col + j * 32u + 16u);
          op.run(s0, b, acc);
          op.run(s1, second, acc);
        }
      }
      auto dst = tensor(sm_tile + sg * 256u, extents<int, 32, 8>(),
                        array<int, 2>{1, 32});
      acc.store(dst);
    } else {
      for (uint t = 0u; t < n; ++t)
        sm_tile[sg * 256u + t * 32u + l] = -INFINITY;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint t = sg; t < n; t += 4u) {
      float v[4];
      uint id[4];
#pragma unroll
      for (uint s = 0u; s < 4u; ++s) {
        uint curTile = tileBase + ch * 4u + s;
        v[s] = sm_tile[s * 256u + t * 32u + l];
        id[s] = curTile < mainTiles
                    ? (curTile * 32u + l)
                    : (95744u + (curTile - mainTiles) * 32u + l);
      }
      float vPrev = (ch > 0u && l < 16u) ? sm_topV[t * 16u + l] : -INFINITY;
      uint iPrev = (ch > 0u && l < 16u) ? sm_topI[t * 16u + l] : 0xFFFFFFFFu;
      device float *dst = a + 17u * 65536u + (t + 1u) * 8192u;
      for (uint rank = 0u; rank < 16u; ++rank) {
        float best = vPrev;
        uint bestId = iPrev;
#pragma unroll
        for (uint s = 0u; s < 4u; ++s) {
          if (v[s] > best || (v[s] == best && id[s] < bestId)) {
            best = v[s];
            bestId = id[s];
          }
        }
        float peak = simd_max(best);
        uint winId = simd_min(best == peak ? bestId : 0xFFFFFFFFu);
        if (!l) {
          if (ch + 1u < chunks) {
            sm_topV[t * 16u + rank] = peak;
            sm_topI[t * 16u + rank] = winId;
          } else {
            dst[rank * 256u + tg] = peak;
            dst[4096u + rank * 256u + tg] = float(winId);
          }
        }
        if (iPrev == winId) vPrev = -INFINITY;
#pragma unroll
        for (uint s = 0u; s < 4u; ++s)
          if (id[s] == winId) v[s] = -INFINITY;
      }
    }
    if (ch + 1u < chunks) threadgroup_barrier(mem_flags::mem_threadgroup);
  }
}

// Fused packed Q4_K draft lm_head + 256-shard top-16 shortlist for M<=15.
// Eliminates writing/reading 12.1 MiB of FP32 logits and the q4_shortlist pass.
kernel void gg_draft_head_shortlist_ph12(device const uchar *w [[buffer(0)]],
                                         device half *x [[buffer(1)]],
                                         device float *a [[buffer(2)]],
                                         constant uint4 &shape [[buffer(3)]],
                                         uint tg [[threadgroup_position_in_grid]],
                                         uint l [[thread_index_in_simdgroup]],
                                         uint sg [[simdgroup_index_in_threadgroup]]) {
  uint cols = shape.x;
  uint totalTiles = shape.y >> 5;
  uint n = shape.z;
  uint slotStride = shape.w;
  uint chunks = (totalTiles + 1023u) >> 10;
  threadgroup float sm_tile[2048];
  threadgroup float sm_topV[15 * 8];
  threadgroup uint sm_topI[15 * 8];
  constexpr auto desc =
      matmul2d_descriptor(16, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, 16>(), array<int, 2>{1, int(cols)});
  };
  auto la = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint pitch = (cols / 256u) * 144u;
  for (uint ch = 0u; ch < chunks; ++ch) {
    uint tileIdx = ch * 1024u + tg * 4u + sg;
    if (tileIdx < totalTiles) {
      uint row = tileIdx * 32u;
      auto acc = gg_accumulator(op, la, b);
#pragma unroll
      for (uint t = 0; t < acc.get_capacity(); t++)
        acc[t] = 0;
      for (uint col = 0; col < cols; col += 256u) {
        device const uchar *tile =
            w + ulong(row) * ulong(pitch) + ulong(col / 256u) * 32ul * 144ul;
#pragma clang loop unroll_count(4)
        for (uint j = 0; j < 8u; ++j) {
          auto second =
              op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
          for (uint z = 0; z < 4u; ++z) {
            device const uchar *meta = tile + 128u * 32u + (8u * z + r) * 16u;
            uint4 header = uint4(*(device const packed_uint4 *)meta);
            float2 factors = float2(as_type<half2>(header.x));
            uint sc = j < 4u ? header.y
                             : ((header.y >> 2) & 0x30303030u) |
                                   (header.w & 0x0f0f0f0fu);
            uint mn = j < 4u ? header.z
                             : ((header.z >> 2) & 0x30303030u) |
                                   ((header.w >> 4) & 0x0f0f0f0fu);
            uint shift = 8u * (j & 3u);
            float scale = factors.x * ((sc >> shift) & 63u);
            float bias = factors.y * ((mn >> shift) & 63u);
            uint pos = (32u * j + 8u * z + r) * 4u + c;
            uint codes = ((device const uint *)tile)[pos];
            ushort4 lo = ushort4(as_type<uchar4>(codes & 0x0f0f0f0fu));
            ushort4 hi = ushort4(as_type<uchar4>((codes >> 4) & 0x0f0f0f0fu));
            half hScale = half(scale);
            half hNegBias = half(-bias);
#pragma unroll
            for (uint k = 0; k < 4u; ++k) {
              b[4 * z + k] = fma(half(lo[k]), hScale, hNegBias);
              second[4 * z + k] = fma(half(hi[k]), hScale, hNegBias);
            }
          }
          auto s0 = left(col + j * 32u);
          auto s1 = left(col + j * 32u + 16u);
          op.run(s0, b, acc);
          op.run(s1, second, acc);
        }
      }
      auto dst = tensor(sm_tile + sg * 512u, extents<int, 32, 16>(),
                        array<int, 2>{1, 32});
      acc.store(dst);
    } else {
      for (uint t = 0u; t < n; ++t)
        sm_tile[sg * 512u + t * 32u + l] = -INFINITY;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint t = sg; t < n; t += 4u) {
      float v[4];
      uint id[4];
#pragma unroll
      for (uint s = 0u; s < 4u; ++s) {
        uint curTile = ch * 1024u + tg * 4u + s;
        v[s] = sm_tile[s * 512u + t * 32u + l];
        id[s] = curTile < totalTiles ? (curTile * 32u + l) : 0xFFFFFFFFu;
      }
      float vPrev = (ch > 0u && l < 8u) ? sm_topV[t * 8u + l] : -INFINITY;
      uint iPrev = (ch > 0u && l < 8u) ? sm_topI[t * 8u + l] : 0xFFFFFFFFu;
      device float *dst = a + 17u * slotStride + (t + 1u) * 8192u;
      for (uint rank = 0u; rank < 8u; ++rank) {
        float best = vPrev;
        uint bestId = iPrev;
#pragma unroll
        for (uint s = 0u; s < 4u; ++s) {
          if (v[s] > best || (v[s] == best && id[s] < bestId)) {
            best = v[s];
            bestId = id[s];
          }
        }
        float peak = simd_max(best);
        uint winId = simd_min(best == peak ? bestId : 0xFFFFFFFFu);
        if (!l) {
          if (ch + 1u < chunks) {
            sm_topV[t * 8u + rank] = peak;
            sm_topI[t * 8u + rank] = winId;
          } else {
            dst[rank * 256u + tg] = peak;
            dst[4096u + rank * 256u + tg] = float(winId);
          }
        }
        if (iPrev == winId) vPrev = -INFINITY;
#pragma unroll
        for (uint s = 0u; s < 4u; ++s)
          if (id[s] == winId) v[s] = -INFINITY;
      }
      if (ch + 1u == chunks && !l) {
        for (uint rank = 8u; rank < 16u; ++rank) {
          dst[rank * 256u + tg] = -INFINITY;
          dst[4096u + rank * 256u + tg] = 0.f;
        }
      }
    }
    if (ch + 1u < chunks) threadgroup_barrier(mem_flags::mem_threadgroup);
  }
}

// Fused packed Q4_K verify lm_head + 256-shard argmax for M<=16.
// Eliminates writing and re-reading 12.9 MiB of FP32 logits per verify cycle.
kernel void gg_verify_head_argmax_ph12(device const uchar *w [[buffer(0)]],
                                       device half *x [[buffer(1)]],
                                       device float *shards [[buffer(2)]],
                                       constant uint4 &shape [[buffer(3)]],
                                       uint tg [[threadgroup_position_in_grid]],
                                       uint l [[thread_index_in_simdgroup]],
                                       uint sg [[simdgroup_index_in_threadgroup]]) {
  uint cols = shape.x;
  uint totalTiles = shape.y >> 5;
  uint n = shape.z;
  uint limit = shape.w;
  uint chunks = (totalTiles + 1023u) >> 10;
  threadgroup float sm_tile[2048];
  constexpr auto desc =
      matmul2d_descriptor(16, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, 16>(), array<int, 2>{1, int(cols)});
  };
  auto la = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint pitch = (cols / 256u) * 144u;
  float bestV[4] = {-INFINITY, -INFINITY, -INFINITY, -INFINITY};
  uint bestI[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
  for (uint ch = 0u; ch < chunks; ++ch) {
    uint tileIdx = ch * 1024u + tg * 4u + sg;
    if (tileIdx < totalTiles) {
      uint row = tileIdx * 32u;
      auto acc = gg_accumulator(op, la, b);
#pragma unroll
      for (uint t = 0; t < acc.get_capacity(); t++)
        acc[t] = 0;
      for (uint col = 0; col < cols; col += 256u) {
        device const uchar *tile =
            w + ulong(row) * ulong(pitch) + ulong(col / 256u) * 32ul * 144ul;
#pragma clang loop unroll_count(4)
        for (uint j = 0; j < 8u; ++j) {
          auto second =
              op.template get_right_input_cooperative_tensor<half, half, float>();
#pragma unroll
          for (uint z = 0; z < 4u; ++z) {
            device const uchar *meta = tile + 128u * 32u + (8u * z + r) * 16u;
            uint4 header = uint4(*(device const packed_uint4 *)meta);
            float2 factors = float2(as_type<half2>(header.x));
            uint sc = j < 4u ? header.y
                             : ((header.y >> 2) & 0x30303030u) |
                                   (header.w & 0x0f0f0f0fu);
            uint mn = j < 4u ? header.z
                             : ((header.z >> 2) & 0x30303030u) |
                                   ((header.w >> 4) & 0x0f0f0f0fu);
            uint shift = 8u * (j & 3u);
            float scale = factors.x * ((sc >> shift) & 63u);
            float bias = factors.y * ((mn >> shift) & 63u);
            uint pos = (32u * j + 8u * z + r) * 4u + c;
            uint codes = ((device const uint *)tile)[pos];
            ushort4 lo = ushort4(as_type<uchar4>(codes & 0x0f0f0f0fu));
            ushort4 hi = ushort4(as_type<uchar4>((codes >> 4) & 0x0f0f0f0fu));
            half hScale = half(scale);
            half hNegBias = half(-bias);
#pragma unroll
            for (uint k = 0; k < 4u; ++k) {
              b[4 * z + k] = fma(half(lo[k]), hScale, hNegBias);
              second[4 * z + k] = fma(half(hi[k]), hScale, hNegBias);
            }
          }
          auto s0 = left(col + j * 32u);
          auto s1 = left(col + j * 32u + 16u);
          op.run(s0, b, acc);
          op.run(s1, second, acc);
        }
      }
      auto dst = tensor(sm_tile + sg * 512u, extents<int, 32, 16>(),
                        array<int, 2>{1, 32});
      acc.store(dst);
    } else {
      for (uint t = 0u; t < n; ++t)
        sm_tile[sg * 512u + t * 32u + l] = -INFINITY;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint ti = 0u; ti < 4u; ++ti) {
      uint t = sg + ti * 4u;
      if (t >= n) break;
#pragma unroll
      for (uint s = 0u; s < 4u; ++s) {
        uint curTile = ch * 1024u + tg * 4u + s;
        uint curRow = curTile * 32u + l;
        if (curTile < totalTiles && curRow < limit) {
          float v = sm_tile[s * 512u + t * 32u + l];
          if (v > bestV[ti] || (v == bestV[ti] && curRow < bestI[ti])) {
            bestV[ti] = v;
            bestI[ti] = curRow;
          }
        }
      }
    }
    if (ch + 1u < chunks) threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  for (uint ti = 0u; ti < 4u; ++ti) {
    uint t = sg + ti * 4u;
    if (t >= n) break;
    float peak = simd_max(bestV[ti]);
    uint winId = simd_min(bestV[ti] == peak ? bestI[ti] : 0xFFFFFFFFu);
    if (!l) {
      shards[t * 512u + tg] = peak;
      ((device uint *)shards)[t * 512u + 256u + tg] = winId;
    }
  }
}

kernel void gg_verify_argmax_shards(device const float *shards [[buffer(0)]],
                                    device uint *best_ids [[buffer(1)]],
                                    uint row [[threadgroup_position_in_grid]],
                                    uint tid [[thread_index_in_threadgroup]],
                                    uint lane [[thread_index_in_simdgroup]],
                                    uint sg [[simdgroup_index_in_threadgroup]]) {
  float v = shards[row * 512u + tid];
  uint idx = ((device const uint *)shards)[row * 512u + 256u + tid];
  float sg_v = simd_max(v);
  uint sg_i = simd_min(v == sg_v ? idx : 0xFFFFFFFFu);
  threadgroup float sm_v[8];
  threadgroup uint sm_i[8];
  if (lane == 0u) {
    sm_v[sg] = sg_v;
    sm_i[sg] = sg_i;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float fv = (lane < 8u) ? sm_v[lane] : -INFINITY;
    uint fi = (lane < 8u) ? sm_i[lane] : 0xFFFFFFFFu;
    float best_v = simd_max(fv);
    uint best_i = simd_min(fv == best_v ? fi : 0xFFFFFFFFu);
    if (lane == 0u) best_ids[row] = best_i;
  }
}

// Non-MPP fallback for single-residency SoaQ8_32 weights (e.g. target-only gg_encode).
kernel void gg_project_soa8(device const uchar *w [[buffer(0)]],
                            device const float *x [[buffer(1)]],
                            device float *y [[buffer(2)]],
                            constant uint &cols [[buffer(3)]],
                            constant uint &rows [[buffer(4)]],
                            constant uint &count [[buffer(5)]],
                            uint2 g [[threadgroup_position_in_grid]],
                            uint l [[thread_index_in_simdgroup]],
                            uint sg [[simdgroup_index_in_threadgroup]]) {
  uint row = g.x * 4u + sg;
  uint m = g.y;
  if (row >= rows || m >= count) return;
  uint blocks = cols >> 8;
  uint tileRow = row >> 5;
  uint r = row & 31u;
  uint j = l >> 2;
  uint c = l & 3u;
  float sum = 0.f;
  for (uint blk = 0; blk < blocks; ++blk) {
    device const uchar *tile =
        w + (ulong(tileRow) * ulong(blocks) + ulong(blk)) * 8704ul;
    device const uint *tileQ = (device const uint *)tile;
    device const half *tileS = (device const half *)(tile + 8192u);
    float scale = float(tileS[j * 32u + r]);
    char4 lo = as_type<char4>(tileQ[((j * 2u) * 32u + r) * 4u + c]);
    char4 hi = as_type<char4>(tileQ[((j * 2u + 1u) * 32u + r) * 4u + c]);
    device const float4 *xp =
        (device const float4 *)(x + m * cols + blk * 256u + j * 32u);
    float4 xlo = xp[c];
    float4 xhi = xp[4u + c];
    sum += (dot(float4(lo), xlo) + dot(float4(hi), xhi)) * scale;
  }
  sum = simd_sum(sum);
  if (!l) y[m * rows + row] = sum;
}
// Spread adjacent groups across 16 ranges of packed rows. Only the
// dispatch order changes. Each tile keeps its four original K partitions.
inline uint gg_tile_row(uint group, uint rows) {
  if (rows % 512 != 0) return group * 32;
  return (group % 16) * (rows / 16) + (group / 16) * 32;
}

#define GG_MPP(T, NAME, PACK, SPLIT)                                           \
  kernel void gg_mpp_##NAME(                                                   \
      device const uchar *w [[buffer(0)]], device half *x [[buffer(1)]],       \
      device float *y [[buffer(2)]], constant uint4 &shape [[buffer(3)]],      \
      uint2 g [[threadgroup_position_in_grid]],                                \
      uint l [[thread_index_in_simdgroup]],                                    \
      uint sg [[simdgroup_index_in_threadgroup]]) {                            \
    threadgroup float partial[SPLIT ? 2048 : 1];                               \
    uint row = PACK && SPLIT ? gg_tile_row(g.x, shape.y)                       \
                             : SPLIT ? g.x * 32 : g.x * 128 + sg * 32;         \
    if (row < shape.y)                                                         \
      gg_mpp_tile<T, PACK, SPLIT>(w, x, y, shape.x, shape.y, row, l, shape.z,  \
                                  shape.w, sg, partial, g.y * 16);             \
  }
GG_MPP(8, 8, false, false)
GG_MPP(8, p8, true, false)
GG_MPP(14, 14, false, false)
GG_MPP(14, p14, true, true)
GG_MPP(8, s8, false, true)
GG_MPP(11, 11, false, true)
GG_MPP(12, 12, false, true)
GG_MPP(12, h12, false, false)
GG_MPP(12, ph12, true, false)
GG_MPP(13, 13, false, true)
GG_MPP(14, s14, false, true)
GG_MPP(20, 20, false, true)
GG_MPP(20, p20, true, true)
GG_MPP(21, 21, false, true)
GG_MPP(23, 23, false, true)
GG_MPP(12, p12, true, true)
GG_MPP(13, p13, true, true)
GG_MPP(23, p23, true, true)
#undef GG_MPP

#define GG_MPP_M8(T, NAME, PACK, SPLIT)                                        \
  kernel void gg_mpp_m8_##NAME(                                                \
      device const uchar *w [[buffer(0)]], device half *x [[buffer(1)]],       \
      device float *y [[buffer(2)]], constant uint4 &shape [[buffer(3)]],      \
      uint2 g [[threadgroup_position_in_grid]],                                \
      uint l [[thread_index_in_simdgroup]],                                    \
      uint sg [[simdgroup_index_in_threadgroup]]) {                            \
    threadgroup float partial[1024];                                           \
    uint row = PACK && SPLIT ? gg_tile_row(g.x, shape.y)                       \
                             : SPLIT ? g.x * 32 : g.x * 128 + sg * 32;         \
    if (row < shape.y)                                                         \
      gg_mpp_tile<T, PACK, SPLIT, 8>(w, x, y, shape.x, shape.y, row, l,        \
                                     shape.z, shape.w, sg, partial, g.y * 8);  \
  }
GG_MPP_M8(12, p12, true, true)
GG_MPP_M8(12, ph12, true, false)
#undef GG_MPP_M8

#define GG_MPP_PRE(T, NAME, PACK, M)                                           \
  kernel void gg_mpp_##NAME(                                                   \
      device const uchar *w [[buffer(0)]], device half *x [[buffer(1)]],       \
      device float *y [[buffer(2)]], constant uint4 &shape [[buffer(3)]],      \
      uint2 g [[threadgroup_position_in_grid]],                                \
      uint l [[thread_index_in_simdgroup]],                                    \
      uint sg [[simdgroup_index_in_threadgroup]]) {                            \
    threadgroup float partial[M == 32 ? 4096 : 2048];                             \
    uint row = g.x * 32;                                                       \
    gg_mpp_tile<T, PACK, M == 32, M>(w, x, y, shape.x, shape.y, row, l,        \
                                    shape.z, shape.w, sg, partial, g.y * M);   \
  }
#define GG_MPP_SIZES(T, NAME, PACK)                                            \
  GG_MPP_PRE(T, m64_##NAME, PACK, 64)                                          \
  GG_MPP_PRE(T, m32_##NAME, PACK, 32)
GG_MPP_SIZES(8, 8, false)
GG_MPP_SIZES(8, p8, true)
GG_MPP_SIZES(11, 11, false)
GG_MPP_SIZES(12, 12, false)
GG_MPP_SIZES(13, 13, false)
GG_MPP_SIZES(14, 14, false)
GG_MPP_SIZES(20, 20, false)
GG_MPP_SIZES(21, 21, false)
GG_MPP_SIZES(23, 23, false)
GG_MPP_SIZES(12, p12, true)
GG_MPP_SIZES(13, p13, true)
GG_MPP_SIZES(14, p14, true)
GG_MPP_SIZES(20, p20, true)
GG_MPP_SIZES(23, p23, true)
#undef GG_MPP_SIZES
#undef GG_MPP_PRE

// DFlash2's compact affine matrices store eight uints and one half2 per
// 64 inputs. Keep the vector fallback and the matrix path on one layout.
kernel void gg_draft_stage(device const float4 *x [[buffer(0)]],
                           device half4 *dst [[buffer(1)]],
                           constant uint &width [[buffer(2)]],
                           uint2 t [[thread_position_in_grid]]) {
  if (t.x < width / 4)
    dst[t.y * (width / 4) + t.x] = half4(x[t.y * max(2048u, width / 4) + t.x]);
}

kernel void gg_draft_matrix(device const uint *w [[buffer(0)]],
                            device half *x [[buffer(1)]],
                            device float *y [[buffer(2)]],
                            constant uint4 &shape [[buffer(3)]],
                            uint group [[threadgroup_position_in_grid]],
                            uint l [[thread_index_in_simdgroup]],
                            uint sg [[simdgroup_index_in_threadgroup]]) {
  constexpr auto desc =
      matmul2d_descriptor(16, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, 16>(),
                  array<int, 2>{1, int(shape.x)});
  };
  auto a = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, a, b);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++)
    acc[t] = 0;
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint row = group * 32;
  uint stride = shape.x / 8;
  device const half2 *scales = (device const half2 *)(w + shape.y * stride);
  for (uint col = sg * 64; col < shape.x; col += 256) {
#pragma unroll
    for (uint j = 0; j < 4; ++j) {
#pragma unroll
      for (uint z = 0; z < 4; ++z) {
        uint at = (row + 8 * z + r) * stride + col / 8;
        float2 scale = float2(scales[at / 8]);
        uint u = w[at + 2 * j + c / 2] >> (16 * (c & 1));
#pragma unroll
        for (uint k = 0; k < 4; ++k)
          b[4 * z + k] =
              half(fma(float((u >> (4 * k)) & 15), scale.x, scale.y));
      }
      auto slice = left(col + 16 * j);
      op.run(slice, b, acc);
    }
  }
  threadgroup float partial[2048];
  gg_store_split(acc, partial, y, shape.z, shape.w, row, r, c, sg, l);
}

kernel void gg_draft_matrix_m8(device const uint *w [[buffer(0)]],
                               device half *x [[buffer(1)]],
                               device float *y [[buffer(2)]],
                               constant uint4 &shape [[buffer(3)]],
                               uint group [[threadgroup_position_in_grid]],
                               uint l [[thread_index_in_simdgroup]],
                               uint sg [[simdgroup_index_in_threadgroup]]) {
  constexpr auto desc =
      matmul2d_descriptor(8, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, 8>(),
                  array<int, 2>{1, int(shape.x)});
  };
  auto a = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, a, b);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++)
    acc[t] = 0;
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint row = group * 32;
  uint stride = shape.x / 8;
  device const half2 *scales = (device const half2 *)(w + shape.y * stride);
  for (uint col = sg * 64; col < shape.x; col += 256) {
#pragma unroll
    for (uint j = 0; j < 4; ++j) {
#pragma unroll
      for (uint z = 0; z < 4; ++z) {
        uint at = (row + 8 * z + r) * stride + col / 8;
        float2 scale = float2(scales[at / 8]);
        uint u = w[at + 2 * j + c / 2] >> (16 * (c & 1));
#pragma unroll
        for (uint k = 0; k < 4; ++k)
          b[4 * z + k] =
              half(fma(float((u >> (4 * k)) & 15), scale.x, scale.y));
      }
      auto slice = left(col + 16 * j);
      op.run(slice, b, acc);
    }
  }
  threadgroup float partial[1024];
  auto dst = tensor(partial + sg * 256u, extents<int, 32, 8>(),
                    array<int, 2>{1, 32});
  acc.store(dst);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint rr = sg; rr < min(8u, shape.z); rr += 4u) {
    float sum = partial[0u * 256u + rr * 32u + l] +
                partial[1u * 256u + rr * 32u + l] +
                partial[2u * 256u + rr * 32u + l] +
                partial[3u * 256u + rr * 32u + l];
    y[rr * shape.w + row + l] = sum;
  }
}

// Coalesced 32-row SoA M=8/M=16 MPP kernels for DFlash2 draft projections.
template <uint M>
inline void gg_draft_matrix_soa_impl(device const uint *w, device half *x,
                                     device float *y, constant uint4 &shape,
                                     threadgroup float *partial, uint group,
                                     uint l, uint sg) {
  constexpr auto desc =
      matmul2d_descriptor(M, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, M>(),
                  array<int, 2>{1, int(shape.x)});
  };
  auto a = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, a, b);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++)
    acc[t] = 0;
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint row = group * 32u;
  uint blocks = shape.x >> 6;
  uint tileRow = group;
  for (uint col = sg * 64u; col < shape.x; col += 256u) {
    uint blk = col >> 6;
    device const uint *tileW = w + (tileRow * blocks + blk) * 288u;
    device const half2 *tileS = (device const half2 *)(tileW + 256u);
    half2 sc[4];
#pragma unroll
    for (uint z = 0; z < 4u; ++z)
      sc[z] = tileS[8u * z + r];
#pragma unroll
    for (uint j = 0; j < 4u; ++j) {
#pragma unroll
      for (uint z = 0; z < 4u; ++z) {
        uint out = 8u * z + r;
        uint u = tileW[(j * 32u + out) * 2u + (c >> 1)] >> (16u * (c & 1u));
#pragma unroll
        for (uint k = 0; k < 4u; ++k)
          b[4 * z + k] = fma(half((u >> (4u * k)) & 15u), sc[z].x, sc[z].y);
      }
      auto slice = left(col + 16u * j);
      op.run(slice, b, acc);
    }
  }
  constexpr uint stride = M * 32u;
  auto dst = tensor(partial + sg * stride, extents<int, 32, M>(),
                    array<int, 2>{1, 32});
  acc.store(dst);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint rr = sg; rr < min(M, shape.z); rr += 4u) {
    float sum = partial[0u * stride + rr * 32u + l] +
                partial[1u * stride + rr * 32u + l] +
                partial[2u * stride + rr * 32u + l] +
                partial[3u * stride + rr * 32u + l];
    y[rr * shape.w + row + l] = sum;
  }
}

kernel void gg_draft_matrix_m8_soa(device const uint *w [[buffer(0)]],
                                   device half *x [[buffer(1)]],
                                   device float *y [[buffer(2)]],
                                   constant uint4 &shape [[buffer(3)]],
                                   uint group [[threadgroup_position_in_grid]],
                                   uint l [[thread_index_in_simdgroup]],
                                   uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float partial[1024];
  gg_draft_matrix_soa_impl<8u>(w, x, y, shape, partial, group, l, sg);
}

kernel void gg_draft_matrix_m16_soa(device const uint *w [[buffer(0)]],
                                    device half *x [[buffer(1)]],
                                    device float *y [[buffer(2)]],
                                    constant uint4 &shape [[buffer(3)]],
                                    uint group [[threadgroup_position_in_grid]],
                                    uint l [[thread_index_in_simdgroup]],
                                    uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float partial[2048];
  gg_draft_matrix_soa_impl<16u>(w, x, y, shape, partial, group, l, sg);
}

// Fused DFlash2 draft gate + up + SwiGLU writing directly to FP16 staging buffer
// for down_proj (eliminates 10 dispatches + 10 barriers per draft pass).
template <uint M>
inline void gg_draft_matrix_soa_gu_f16_impl(device const uint *wg,
                                            device const uint *wu,
                                            device half *x, device half *yHalf,
                                            constant uint4 &shape,
                                            threadgroup float *pG,
                                            threadgroup float *pU, uint group,
                                            uint l, uint sg) {
  constexpr auto desc =
      matmul2d_descriptor(M, 32, 16, false, true, false,
                          matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroup> op;
  auto left = [&](uint p) {
    return tensor(x + p, extents<int, 16, M>(),
                  array<int, 2>{1, int(shape.x)});
  };
  auto a = left(0);
  auto b = op.template get_right_input_cooperative_tensor<half, half, float>();
  auto acc = gg_accumulator(op, a, b);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++) acc[t] = 0;
  uint r = ((l >> 1) & 3) + ((l >> 2) & 4);
  uint c = (l & 1) + ((l >> 2) & 2);
  uint row = group * 32u;
  uint blocks = shape.x >> 6;
  uint tileRow = group;
  for (uint col = sg * 64u; col < shape.x; col += 256u) {
    uint blk = col >> 6;
    device const uint *tileW = wg + (tileRow * blocks + blk) * 288u;
    device const half2 *tileS = (device const half2 *)(tileW + 256u);
    half2 sc[4];
#pragma unroll
    for (uint z = 0; z < 4u; ++z) sc[z] = tileS[8u * z + r];
#pragma unroll
    for (uint j = 0; j < 4u; ++j) {
#pragma unroll
      for (uint z = 0; z < 4u; ++z) {
        uint out = 8u * z + r;
        uint u = tileW[(j * 32u + out) * 2u + (c >> 1)] >> (16u * (c & 1u));
#pragma unroll
        for (uint k = 0; k < 4u; ++k)
          b[4 * z + k] = fma(half((u >> (4u * k)) & 15u), sc[z].x, sc[z].y);
      }
      auto slice = left(col + 16u * j);
      op.run(slice, b, acc);
    }
  }
  constexpr uint stride = M * 32u;
  auto dstG = tensor(pG + sg * stride, extents<int, 32, M>(), array<int, 2>{1, 32});
  acc.store(dstG);
#pragma unroll
  for (uint t = 0; t < acc.get_capacity(); t++) acc[t] = 0;
  for (uint col = sg * 64u; col < shape.x; col += 256u) {
    uint blk = col >> 6;
    device const uint *tileW = wu + (tileRow * blocks + blk) * 288u;
    device const half2 *tileS = (device const half2 *)(tileW + 256u);
    half2 sc[4];
#pragma unroll
    for (uint z = 0; z < 4u; ++z) sc[z] = tileS[8u * z + r];
#pragma unroll
    for (uint j = 0; j < 4u; ++j) {
#pragma unroll
      for (uint z = 0; z < 4u; ++z) {
        uint out = 8u * z + r;
        uint u = tileW[(j * 32u + out) * 2u + (c >> 1)] >> (16u * (c & 1u));
#pragma unroll
        for (uint k = 0; k < 4u; ++k)
          b[4 * z + k] = fma(half((u >> (4u * k)) & 15u), sc[z].x, sc[z].y);
      }
      auto slice = left(col + 16u * j);
      op.run(slice, b, acc);
    }
  }
  auto dstU = tensor(pU + sg * stride, extents<int, 32, M>(), array<int, 2>{1, 32});
  acc.store(dstU);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint rr = sg; rr < min(M, shape.z); rr += 4u) {
    float gv = pG[0u * stride + rr * 32u + l] + pG[1u * stride + rr * 32u + l] +
               pG[2u * stride + rr * 32u + l] + pG[3u * stride + rr * 32u + l];
    float uv = pU[0u * stride + rr * 32u + l] + pU[1u * stride + rr * 32u + l] +
               pU[2u * stride + rr * 32u + l] + pU[3u * stride + rr * 32u + l];
    yHalf[rr * shape.y + row + l] = half(gv * (1.f / (1.f + exp(-gv))) * uv);
  }
}

kernel void gg_draft_matrix_m8_soa_gu_f16(device const uint *wg [[buffer(0)]],
                                          device const uint *wu [[buffer(1)]],
                                          device half *x [[buffer(2)]],
                                          device half *yHalf [[buffer(3)]],
                                          constant uint4 &shape [[buffer(4)]],
                                          uint group [[threadgroup_position_in_grid]],
                                          uint l [[thread_index_in_simdgroup]],
                                          uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float pG[1024];
  threadgroup float pU[1024];
  gg_draft_matrix_soa_gu_f16_impl<8u>(wg, wu, x, yHalf, shape, pG, pU, group, l, sg);
}

kernel void gg_draft_matrix_m16_soa_gu_f16(device const uint *wg [[buffer(0)]],
                                           device const uint *wu [[buffer(1)]],
                                           device half *x [[buffer(2)]],
                                           device half *yHalf [[buffer(3)]],
                                           constant uint4 &shape [[buffer(4)]],
                                           uint group [[threadgroup_position_in_grid]],
                                           uint l [[thread_index_in_simdgroup]],
                                           uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float pG[2048];
  threadgroup float pU[2048];
  gg_draft_matrix_soa_gu_f16_impl<16u>(wg, wu, x, yHalf, shape, pG, pU, group, l, sg);
}
#endif
