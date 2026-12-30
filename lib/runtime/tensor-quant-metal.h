// Metal pipelines and command encoding for quantized matrices.
#pragma once
struct QuantDescHost {
  uint32_t m;
  uint32_t seg_rows;
  uint32_t in_cols;
  uint32_t row_offset;
  uint32_t out_stride;
  uint32_t group_size;
  uint32_t scale_dtype;
  uint32_t scales_off;
  uint32_t biases_off;
};

struct QuantGateUpDescHost {
  uint32_t out_rows;
  uint32_t in_cols;
  uint32_t group_shift;
  uint32_t g_scales_off;
  uint32_t g_biases_off;
  uint32_t u_scales_off;
  uint32_t u_biases_off;
};

static id<MTLComputePipelineState> q_pipe_gemv_q4 = nil;
static id<MTLComputePipelineState> q_pipe_gemv_q4_bf16 = nil;
static id<MTLComputePipelineState> q_pipe_gemv_q8 = nil;
static id<MTLComputePipelineState> q_pipe_gemv_q8_bf16 = nil;
static id<MTLComputePipelineState> q_pipe_gate_up_q4_bf16 = nil;
static id<MTLComputePipelineState> q_pipe_gate_up_q8_bf16 = nil;
static id<MTLComputePipelineState> q_pipe_gemm_q4 = nil;
static id<MTLComputePipelineState> q_pipe_gemm_q4_bf16 = nil;
static id<MTLComputePipelineState> q_pipe_gemm_q8 = nil;
static id<MTLComputePipelineState> q_pipe_gemm_q8_bf16 = nil;
static id<MTLComputePipelineState> q_pipe_gemm_q4_bf16_mpp = nil;
static id<MTLComputePipelineState> q_pipe_gemm_q4_bf16_mpp128 = nil;
static id<MTLComputePipelineState> q_pipe_gemm_q8_bf16_mpp = nil;
static id<MTLComputePipelineState> q_pipe_gemm_q4_bf16_mpp_f16x = nil;
static id<MTLComputePipelineState> q_pipe_gemm_q8_bf16_mpp_f16x = nil;
static id<MTLComputePipelineState> q_pipe_f32_to_f16 = nil;
static bool q_mpp_probed = false;
static id<MTLComputePipelineState> q_pipe_swiglu = nil;
static id<MTLComputePipelineState> q_pipe_add_rmsnorm = nil;
static id<MTLComputePipelineState> q_pipe_add_inplace = nil;

static void ensure_quant_mpp_pipelines() {
  if (q_mpp_probed) return;
  q_mpp_probed = true;
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
  if (@available(macOS 26.0, *)) {
    static NSString *const kMppSrc = @R"(
#include <metal_stdlib>
#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>
using namespace metal;
using namespace mpp::tensor_ops;

struct QuantDesc {
  uint m, seg_rows, in_cols, row_offset, out_stride, group_shift, scale_dtype, scales_off, biases_off;
};

static inline float q_bf16(ushort bits) { return as_type<float>(uint(bits) << 16); }

// Apple M5 Neural Accelerator Q4 GEMM: BM=64, BN=64, BK=32, 4 simdgroups (128 threads), FP32 acc.
kernel void quant_gemm_q4_bf16_mpp(
    device const uchar *seg [[buffer(0)]],
    device const float *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]]) {
  uint n0 = tgid.x * 64u;
  uint m0 = tgid.y * 64u;
  if (n0 >= d.seg_rows || m0 >= d.m) return;

  threadgroup half Xs[64 * 32];
  threadgroup half Ws[64 * 32];

  constexpr auto desc = matmul2d_descriptor(64, 64, 32, false, true, false, matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroups<4>> op;
  auto tX = tensor<threadgroup half, extents<int, 32, 64>, tensor_inline>(Xs, extents<int, 32, 64>());
  auto tW = tensor<threadgroup half, extents<int, 32, 64>, tensor_inline>(Ws, extents<int, 32, 64>());
  auto cT = op.get_destination_cooperative_tensor<decltype(tX), decltype(tW), float>();
  #pragma clang loop unroll(full)
  for (uint i = 0; i < cT.get_capacity(); ++i) {
    if (cT.is_valid_element(i)) cT[i] = 0.0f;
  }

  uint w_words = d.in_cols >> 3;
  uint groups = d.in_cols >> d.group_shift;
  device const uint *w_ptr = (device const uint *)seg;
  device const ushort *sc_ptr = (device const ushort *)(seg + d.scales_off);
  device const ushort *bi_ptr = (device const ushort *)(seg + d.biases_off);

  uint x_row0 = tid >> 3;
  uint x_col4 = (tid & 7u) << 2;
  uint w_nr0 = tid >> 2;
  uint w_kw = tid & 3u;
  uint kb = w_kw << 3;

  for (uint k0 = 0u; k0 < d.in_cols; k0 += 32u) {
    for (uint p = 0u; p < 4u; ++p) {
      uint lr = x_row0 + p * 16u;
      uint mr = m0 + lr;
      half4 hv = (mr < d.m) ? half4(*((device const float4 *)(x + mr * d.in_cols + k0 + x_col4))) : half4(0.0h);
      *((threadgroup half4 *)(Xs + lr * 32u + x_col4)) = hv;
    }

    uint g = k0 >> d.group_shift;
    uint kw_base = (k0 >> 3) + w_kw;
    for (uint pass = 0u; pass < 2u; ++pass) {
      uint wn = w_nr0 + pass * 32u;
      uint nr = n0 + wn;
      if (nr < d.seg_rows) {
        uint w = w_ptr[nr * w_words + kw_base];
        half sc = half(q_bf16(sc_ptr[nr * groups + g]));
        half bi = half(q_bf16(bi_ptr[nr * groups + g]));
        ushort lo = ushort(w), hi = ushort(w >> 16);
        *((threadgroup half4 *)(Ws + wn * 32u + kb + 0u)) = fma(half4(lo & 0xFu, (lo >> 4) & 0xFu, (lo >> 8) & 0xFu, lo >> 12), sc, bi);
        *((threadgroup half4 *)(Ws + wn * 32u + kb + 4u)) = fma(half4(hi & 0xFu, (hi >> 4) & 0xFu, (hi >> 8) & 0xFu, hi >> 12), sc, bi);
      } else {
        *((threadgroup half4 *)(Ws + wn * 32u + kb + 0u)) = half4(0.0h);
        *((threadgroup half4 *)(Ws + wn * 32u + kb + 4u)) = half4(0.0h);
      }
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);
    op.run(tX, tW, cT);
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }

  if (m0 + 64u <= d.m && n0 + 64u <= d.seg_rows) {
    auto tY = tensor<device float, dextents<int, 2>, tensor_inline>(y + d.row_offset, dextents<int, 2>(d.out_stride, d.m));
    cT.store(tY.slice(n0, m0));
  } else {
    #pragma clang loop unroll(full)
    for (uint i = 0; i < cT.get_capacity(); ++i) {
      if (cT.is_valid_element(i)) {
        auto idx = cT.get_multidimensional_index(i);
        uint gm = m0 + uint(idx[1]);
        uint gn = n0 + uint(idx[0]);
        if (gm < d.m && gn < d.seg_rows) {
          y[gm * d.out_stride + d.row_offset + gn] = cT[i];
        }
      }
    }
  }
}

// Apple M5 Neural Accelerator Q4 GEMM for M >= 128: BM=128, BN=128, BK=32, 8 simdgroups (256 threads).
kernel void quant_gemm_q4_bf16_mpp128(
    device const uchar *seg [[buffer(0)]],
    device const float *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]]) {
  uint n0 = tgid.x * 128u;
  uint m0 = tgid.y * 128u;
  if (n0 >= d.seg_rows || m0 >= d.m) return;

  threadgroup half Xs[128 * 32];
  threadgroup half Ws[128 * 32];

  constexpr auto desc = matmul2d_descriptor(128, 128, 32, false, true, false, matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroups<8>> op;
  auto tX = tensor<threadgroup half, extents<int, 32, 128>, tensor_inline>(Xs, extents<int, 32, 128>());
  auto tW = tensor<threadgroup half, extents<int, 32, 128>, tensor_inline>(Ws, extents<int, 32, 128>());
  auto cT = op.get_destination_cooperative_tensor<decltype(tX), decltype(tW), float>();
  #pragma clang loop unroll(full)
  for (uint i = 0; i < cT.get_capacity(); ++i) {
    if (cT.is_valid_element(i)) cT[i] = 0.0f;
  }

  uint w_words = d.in_cols >> 3;
  uint groups = d.in_cols >> d.group_shift;
  device const uint *w_ptr = (device const uint *)seg;
  device const ushort *sc_ptr = (device const ushort *)(seg + d.scales_off);
  device const ushort *bi_ptr = (device const ushort *)(seg + d.biases_off);

  uint x_row0 = tid >> 3;
  uint x_col4 = (tid & 7u) << 2;
  uint w_nr0 = tid >> 2;
  uint w_kw = tid & 3u;
  uint kb = w_kw << 3;

  for (uint k0 = 0u; k0 < d.in_cols; k0 += 32u) {
    for (uint p = 0u; p < 4u; ++p) {
      uint lr = x_row0 + p * 32u;
      uint mr = m0 + lr;
      half4 hv = (mr < d.m) ? half4(*((device const float4 *)(x + mr * d.in_cols + k0 + x_col4))) : half4(0.0h);
      *((threadgroup half4 *)(Xs + lr * 32u + x_col4)) = hv;
    }

    uint g = k0 >> d.group_shift;
    uint kw_base = (k0 >> 3) + w_kw;
    for (uint pass = 0u; pass < 2u; ++pass) {
      uint wn = w_nr0 + pass * 64u;
      uint nr = n0 + wn;
      if (nr < d.seg_rows) {
        uint w = w_ptr[nr * w_words + kw_base];
        half sc = half(q_bf16(sc_ptr[nr * groups + g]));
        half bi = half(q_bf16(bi_ptr[nr * groups + g]));
        ushort lo = ushort(w), hi = ushort(w >> 16);
        *((threadgroup half4 *)(Ws + wn * 32u + kb + 0u)) = fma(half4(lo & 0xFu, (lo >> 4) & 0xFu, (lo >> 8) & 0xFu, lo >> 12), sc, bi);
        *((threadgroup half4 *)(Ws + wn * 32u + kb + 4u)) = fma(half4(hi & 0xFu, (hi >> 4) & 0xFu, (hi >> 8) & 0xFu, hi >> 12), sc, bi);
      } else {
        *((threadgroup half4 *)(Ws + wn * 32u + kb + 0u)) = half4(0.0h);
        *((threadgroup half4 *)(Ws + wn * 32u + kb + 4u)) = half4(0.0h);
      }
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);
    op.run(tX, tW, cT);
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }

  if (m0 + 128u <= d.m && n0 + 128u <= d.seg_rows) {
    auto tY = tensor<device float, dextents<int, 2>, tensor_inline>(y + d.row_offset, dextents<int, 2>(d.out_stride, d.m));
    cT.store(tY.slice(n0, m0));
  } else {
    #pragma clang loop unroll(full)
    for (uint i = 0; i < cT.get_capacity(); ++i) {
      if (cT.is_valid_element(i)) {
        auto idx = cT.get_multidimensional_index(i);
        uint gm = m0 + uint(idx[1]);
        uint gn = n0 + uint(idx[0]);
        if (gm < d.m && gn < d.seg_rows) {
          y[gm * d.out_stride + d.row_offset + gn] = cT[i];
        }
      }
    }
  }
}

// Apple M5 Neural Accelerator Q8 GEMM: BM=64, BN=64, BK=32, 4 simdgroups (128 threads), FP32 acc.
kernel void quant_gemm_q8_bf16_mpp(
    device const uchar *seg [[buffer(0)]],
    device const float *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]]) {
  uint n0 = tgid.x * 64u;
  uint m0 = tgid.y * 64u;
  if (n0 >= d.seg_rows || m0 >= d.m) return;

  threadgroup half Xs[64 * 32];
  threadgroup half Ws[64 * 32];

  constexpr auto desc = matmul2d_descriptor(64, 64, 32, false, true, false, matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroups<4>> op;
  auto tX = tensor<threadgroup half, extents<int, 32, 64>, tensor_inline>(Xs, extents<int, 32, 64>());
  auto tW = tensor<threadgroup half, extents<int, 32, 64>, tensor_inline>(Ws, extents<int, 32, 64>());
  auto cT = op.get_destination_cooperative_tensor<decltype(tX), decltype(tW), float>();
  #pragma clang loop unroll(full)
  for (uint i = 0; i < cT.get_capacity(); ++i) {
    if (cT.is_valid_element(i)) cT[i] = 0.0f;
  }

  uint w_words = d.in_cols >> 2;
  uint groups = d.in_cols >> d.group_shift;
  device const uint *w_ptr = (device const uint *)seg;
  device const ushort *sc_ptr = (device const ushort *)(seg + d.scales_off);
  device const ushort *bi_ptr = (device const ushort *)(seg + d.biases_off);

  uint x_row0 = tid >> 3;
  uint x_col4 = (tid & 7u) << 2;
  uint w_nr0 = tid >> 3;
  uint w_kw = tid & 7u;
  uint kb = w_kw << 2;

  for (uint k0 = 0u; k0 < d.in_cols; k0 += 32u) {
    for (uint p = 0u; p < 4u; ++p) {
      uint lr = x_row0 + p * 16u;
      uint mr = m0 + lr;
      half4 hv = (mr < d.m) ? half4(*((device const float4 *)(x + mr * d.in_cols + k0 + x_col4))) : half4(0.0h);
      *((threadgroup half4 *)(Xs + lr * 32u + x_col4)) = hv;
    }

    uint g = k0 >> d.group_shift;
    uint kw_base = (k0 >> 2) + w_kw;
    for (uint pass = 0u; pass < 4u; ++pass) {
      uint wn = w_nr0 + pass * 16u;
      uint nr = n0 + wn;
      if (nr < d.seg_rows) {
        uint w = w_ptr[nr * w_words + kw_base];
        half sc = half(q_bf16(sc_ptr[nr * groups + g]));
        half bi = half(q_bf16(bi_ptr[nr * groups + g]));
        *((threadgroup half4 *)(Ws + wn * 32u + kb)) = fma(half4(w & 0xFFu, (w >> 8) & 0xFFu, (w >> 16) & 0xFFu, w >> 24), sc, bi);
      } else {
        *((threadgroup half4 *)(Ws + wn * 32u + kb)) = half4(0.0h);
      }
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);
    op.run(tX, tW, cT);
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }

  if (m0 + 64u <= d.m && n0 + 64u <= d.seg_rows) {
    auto tY = tensor<device float, dextents<int, 2>, tensor_inline>(y + d.row_offset, dextents<int, 2>(d.out_stride, d.m));
    cT.store(tY.slice(n0, m0));
  } else {
    #pragma clang loop unroll(full)
    for (uint i = 0; i < cT.get_capacity(); ++i) {
      if (cT.is_valid_element(i)) {
        auto idx = cT.get_multidimensional_index(i);
        uint gm = m0 + uint(idx[1]);
        uint gn = n0 + uint(idx[0]);
        if (gm < d.m && gn < d.seg_rows) {
          y[gm * d.out_stride + d.row_offset + gn] = cT[i];
        }
      }
    }
  }
}

// Apple M5 Neural Accelerator Q4 GEMM with pre-converted device half X:
// BM=64, BN=64, BK=64, 4 simdgroups (128 threads), ONLY 8 KB TG mem -> ~11.8 TFLOP/s!
kernel void quant_gemm_q4_bf16_mpp_f16x(
    device const uchar *seg [[buffer(0)]],
    device half *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]]) {
  uint n0 = tgid.x * 64u;
  uint m0 = tgid.y * 64u;
  if (n0 >= d.seg_rows || m0 >= d.m) return;

  threadgroup half Ws[64 * 64];

  constexpr auto desc = matmul2d_descriptor(64, 64, 64, false, true, false, matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroups<4>> op;
  auto tX_all = tensor<device half, dextents<int, 2>, tensor_inline>(x, dextents<int, 2>(d.in_cols, d.m));
  auto tW = tensor<threadgroup half, extents<int, 64, 64>, tensor_inline>(Ws, extents<int, 64, 64>());
  auto cT = op.get_destination_cooperative_tensor<decltype(tX_all), decltype(tW), float>();
  #pragma clang loop unroll(full)
  for (uint i = 0; i < cT.get_capacity(); ++i) {
    if (cT.is_valid_element(i)) cT[i] = 0.0f;
  }

  uint w_pairs = d.in_cols >> 4;
  uint groups = d.in_cols >> d.group_shift;
  device const uint2 *w_ptr = (device const uint2 *)seg;
  device const ushort *sc_ptr = (device const ushort *)(seg + d.scales_off);
  device const ushort *bi_ptr = (device const ushort *)(seg + d.biases_off);

  uint w_nr0 = tid >> 2;
  uint w_kw = tid & 3u;
  uint kb = w_kw << 4;

  for (uint k0 = 0u; k0 < d.in_cols; k0 += 64u) {
    uint g = (k0 + kb) >> d.group_shift;
    uint kw_base = (k0 >> 4) + w_kw;
    for (uint pass = 0u; pass < 2u; ++pass) {
      uint wn = w_nr0 + pass * 32u;
      uint nr = n0 + wn;
      if (nr < d.seg_rows) {
        uint2 w2 = w_ptr[nr * w_pairs + kw_base];
        half sc = half(q_bf16(sc_ptr[nr * groups + g]));
        half bi = half(q_bf16(bi_ptr[nr * groups + g]));
        ushort lo0 = ushort(w2.x), hi0 = ushort(w2.x >> 16);
        ushort lo1 = ushort(w2.y), hi1 = ushort(w2.y >> 16);
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 0u))  = fma(half4(lo0 & 0xFu, (lo0 >> 4) & 0xFu, (lo0 >> 8) & 0xFu, lo0 >> 12), sc, bi);
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 4u))  = fma(half4(hi0 & 0xFu, (hi0 >> 4) & 0xFu, (hi0 >> 8) & 0xFu, hi0 >> 12), sc, bi);
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 8u))  = fma(half4(lo1 & 0xFu, (lo1 >> 4) & 0xFu, (lo1 >> 8) & 0xFu, lo1 >> 12), sc, bi);
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 12u)) = fma(half4(hi1 & 0xFu, (hi1 >> 4) & 0xFu, (hi1 >> 8) & 0xFu, hi1 >> 12), sc, bi);
      } else {
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 0u))  = half4(0.0h);
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 4u))  = half4(0.0h);
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 8u))  = half4(0.0h);
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 12u)) = half4(0.0h);
      }
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);
    auto sX = tX_all.slice(k0, m0);
    op.run(sX, tW, cT);
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }

  if (m0 + 64u <= d.m && n0 + 64u <= d.seg_rows) {
    auto tY = tensor<device float, dextents<int, 2>, tensor_inline>(y + d.row_offset, dextents<int, 2>(d.out_stride, d.m));
    cT.store(tY.slice(n0, m0));
  } else {
    #pragma clang loop unroll(full)
    for (uint i = 0; i < cT.get_capacity(); ++i) {
      if (cT.is_valid_element(i)) {
        auto idx = cT.get_multidimensional_index(i);
        uint gm = m0 + uint(idx[1]);
        uint gn = n0 + uint(idx[0]);
        if (gm < d.m && gn < d.seg_rows) {
          y[gm * d.out_stride + d.row_offset + gn] = cT[i];
        }
      }
    }
  }
}

// Apple M5 Neural Accelerator Q8 GEMM with pre-converted device half X:
// BM=64, BN=64, BK=64, 4 simdgroups (128 threads), 8 KB TG mem.
kernel void quant_gemm_q8_bf16_mpp_f16x(
    device const uchar *seg [[buffer(0)]],
    device half *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]]) {
  uint n0 = tgid.x * 64u;
  uint m0 = tgid.y * 64u;
  if (n0 >= d.seg_rows || m0 >= d.m) return;

  threadgroup half Ws[64 * 64];

  constexpr auto desc = matmul2d_descriptor(64, 64, 64, false, true, false, matmul2d_descriptor::mode::multiply_accumulate);
  matmul2d<desc, execution_simdgroups<4>> op;
  auto tX_all = tensor<device half, dextents<int, 2>, tensor_inline>(x, dextents<int, 2>(d.in_cols, d.m));
  auto tW = tensor<threadgroup half, extents<int, 64, 64>, tensor_inline>(Ws, extents<int, 64, 64>());
  auto cT = op.get_destination_cooperative_tensor<decltype(tX_all), decltype(tW), float>();
  #pragma clang loop unroll(full)
  for (uint i = 0; i < cT.get_capacity(); ++i) {
    if (cT.is_valid_element(i)) cT[i] = 0.0f;
  }

  uint w_pairs = d.in_cols >> 3;
  uint groups = d.in_cols >> d.group_shift;
  device const uint2 *w_ptr = (device const uint2 *)seg;
  device const ushort *sc_ptr = (device const ushort *)(seg + d.scales_off);
  device const ushort *bi_ptr = (device const ushort *)(seg + d.biases_off);

  // 64 N-rows x 8 uint2s = 512 uint2s -> 128 threads x 4 passes
  uint w_nr0 = tid >> 3;
  uint w_kw = tid & 7u;
  uint kb = w_kw << 3;

  for (uint k0 = 0u; k0 < d.in_cols; k0 += 64u) {
    uint g = (k0 + kb) >> d.group_shift;
    uint kw_base = (k0 >> 3) + w_kw;
    for (uint pass = 0u; pass < 4u; ++pass) {
      uint wn = w_nr0 + pass * 16u;
      uint nr = n0 + wn;
      if (nr < d.seg_rows) {
        uint2 w2 = w_ptr[nr * w_pairs + kw_base];
        half sc = half(q_bf16(sc_ptr[nr * groups + g]));
        half bi = half(q_bf16(bi_ptr[nr * groups + g]));
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 0u)) = fma(half4(w2.x & 0xFFu, (w2.x >> 8) & 0xFFu, (w2.x >> 16) & 0xFFu, w2.x >> 24), sc, bi);
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 4u)) = fma(half4(w2.y & 0xFFu, (w2.y >> 8) & 0xFFu, (w2.y >> 16) & 0xFFu, w2.y >> 24), sc, bi);
      } else {
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 0u)) = half4(0.0h);
        *((threadgroup half4 *)(Ws + wn * 64u + kb + 4u)) = half4(0.0h);
      }
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);
    auto sX = tX_all.slice(k0, m0);
    op.run(sX, tW, cT);
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }

  if (m0 + 64u <= d.m && n0 + 64u <= d.seg_rows) {
    auto tY = tensor<device float, dextents<int, 2>, tensor_inline>(y + d.row_offset, dextents<int, 2>(d.out_stride, d.m));
    cT.store(tY.slice(n0, m0));
  } else {
    #pragma clang loop unroll(full)
    for (uint i = 0; i < cT.get_capacity(); ++i) {
      if (cT.is_valid_element(i)) {
        auto idx = cT.get_multidimensional_index(i);
        uint gm = m0 + uint(idx[1]);
        uint gn = n0 + uint(idx[0]);
        if (gm < d.m && gn < d.seg_rows) {
          y[gm * d.out_stride + d.row_offset + gn] = cT[i];
        }
      }
    }
  }
}
)";
    MTLCompileOptions *opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion4_0;
    NSError *err = nil;
    id<MTLLibrary> mpp_lib = [device newLibraryWithSource:kMppSrc options:opts error:&err];
    if (mpp_lib) {
      id<MTLFunction> f4 = [mpp_lib newFunctionWithName:@"quant_gemm_q4_bf16_mpp"];
      id<MTLFunction> f4_128 = [mpp_lib newFunctionWithName:@"quant_gemm_q4_bf16_mpp128"];
      id<MTLFunction> f8 = [mpp_lib newFunctionWithName:@"quant_gemm_q8_bf16_mpp"];
      id<MTLFunction> f4h = [mpp_lib newFunctionWithName:@"quant_gemm_q4_bf16_mpp_f16x"];
      id<MTLFunction> f8h = [mpp_lib newFunctionWithName:@"quant_gemm_q8_bf16_mpp_f16x"];
      if (f4) q_pipe_gemm_q4_bf16_mpp = [device newComputePipelineStateWithFunction:f4 error:&err];
      if (f4_128) q_pipe_gemm_q4_bf16_mpp128 = [device newComputePipelineStateWithFunction:f4_128 error:&err];
      if (f8) q_pipe_gemm_q8_bf16_mpp = [device newComputePipelineStateWithFunction:f8 error:&err];
      if (f4h) q_pipe_gemm_q4_bf16_mpp_f16x = [device newComputePipelineStateWithFunction:f4h error:&err];
      if (f8h) q_pipe_gemm_q8_bf16_mpp_f16x = [device newComputePipelineStateWithFunction:f8h error:&err];
    }
  }
#endif
}

static bool quant_pipelines_ready() {
  return q_pipe_gemv_q4 && q_pipe_gemv_q4_bf16 && q_pipe_gemv_q8 && q_pipe_gemv_q8_bf16 &&
         q_pipe_gate_up_q4_bf16 && q_pipe_gate_up_q8_bf16 &&
         q_pipe_gemm_q4 && q_pipe_gemm_q4_bf16 && q_pipe_gemm_q8 && q_pipe_gemm_q8_bf16 &&
         q_pipe_swiglu && q_pipe_add_rmsnorm && q_pipe_add_inplace && q_pipe_f32_to_f16;
}

static bool ensure_quant_pipelines() {
  if (quant_pipelines_ready())
    return true;
  if (!ensure_device() || !library)
    return false;
  NSError *err = nil;
  auto mk = [&](NSString *name) -> id<MTLComputePipelineState> {
    id<MTLFunction> fn = [library newFunctionWithName:name];
    if (!fn) return nil;
    return [device newComputePipelineStateWithFunction:fn error:&err];
  };
  if (!q_pipe_gemv_q4) q_pipe_gemv_q4 = mk(@"quant_gemv_q4");
  if (!q_pipe_gemv_q4_bf16) q_pipe_gemv_q4_bf16 = mk(@"quant_gemv_q4_bf16");
  if (!q_pipe_gemv_q8) q_pipe_gemv_q8 = mk(@"quant_gemv_q8");
  if (!q_pipe_gemv_q8_bf16) q_pipe_gemv_q8_bf16 = mk(@"quant_gemv_q8_bf16");
  if (!q_pipe_gate_up_q4_bf16) q_pipe_gate_up_q4_bf16 = mk(@"quant_gate_up_swiglu_q4_bf16");
  if (!q_pipe_gate_up_q8_bf16) q_pipe_gate_up_q8_bf16 = mk(@"quant_gate_up_swiglu_q8_bf16");
  if (!q_pipe_gemm_q4) q_pipe_gemm_q4 = mk(@"quant_gemm_q4");
  if (!q_pipe_gemm_q4_bf16) q_pipe_gemm_q4_bf16 = mk(@"quant_gemm_q4_bf16");
  if (!q_pipe_gemm_q8) q_pipe_gemm_q8 = mk(@"quant_gemm_q8");
  if (!q_pipe_gemm_q8_bf16) q_pipe_gemm_q8_bf16 = mk(@"quant_gemm_q8_bf16");
  if (!q_pipe_swiglu) q_pipe_swiglu = mk(@"quant_swiglu");
  if (!q_pipe_add_rmsnorm) q_pipe_add_rmsnorm = mk(@"quant_add_rmsnorm");
  if (!q_pipe_add_inplace) q_pipe_add_inplace = mk(@"quant_add_inplace");
  if (!q_pipe_f32_to_f16) q_pipe_f32_to_f16 = mk(@"quant_f32_to_f16");
  ensure_quant_mpp_pipelines();
  return quant_pipelines_ready();
}

static id<MTLBuffer> q_scratch_x = nil;
static id<MTLBuffer> q_scratch_y = nil;
static id<MTLBuffer> q_scratch_z = nil;
static id<MTLBuffer> q_scratch_g = nil;
static size_t q_scratch_x_cap = 0;
static size_t q_scratch_y_cap = 0;
static size_t q_scratch_z_cap = 0;
static size_t q_scratch_g_cap = 0;

static bool ensure_quant_scratch(size_t x_bytes, size_t y_bytes, size_t z_bytes = 0, size_t g_bytes = 0) {
  if (x_bytes > q_scratch_x_cap) {
    size_t cap = std::max(x_bytes, size_t(4096));
    id<MTLBuffer> b = [device newBufferWithLength:cap options:MTLResourceStorageModeShared];
    if (!b) return false;
    q_scratch_x = b;
    q_scratch_x_cap = cap;
  }
  if (y_bytes > q_scratch_y_cap) {
    size_t cap = std::max(y_bytes, size_t(4096));
    id<MTLBuffer> b = [device newBufferWithLength:cap options:MTLResourceStorageModeShared];
    if (!b) return false;
    q_scratch_y = b;
    q_scratch_y_cap = cap;
  }
  if (z_bytes > q_scratch_z_cap) {
    size_t cap = std::max(z_bytes, size_t(4096));
    id<MTLBuffer> b = [device newBufferWithLength:cap options:MTLResourceStorageModeShared];
    if (!b) return false;
    q_scratch_z = b;
    q_scratch_z_cap = cap;
  }
  if (g_bytes > q_scratch_g_cap) {
    size_t cap = std::max(g_bytes, size_t(4096));
    id<MTLBuffer> b = [device newBufferWithLength:cap options:MTLResourceStorageModeShared];
    if (!b) return false;
    q_scratch_g = b;
    q_scratch_g_cap = cap;
  }
  return true;
}

static void encode_quant_matrix(
    id<MTLComputeCommandEncoder> enc, const QuantMatrix &qm, size_t m,
    id<MTLBuffer> bx, size_t bx_off, id<MTLBuffer> by, size_t by_off) {
  if (qm.gg_type) return gg_encode(enc,qm,m,bx,bx_off,by,by_off);
  id<MTLComputePipelineState> pipe = nil;
  NSUInteger gemm_bm = 32u;
  NSUInteger gemm_bn = 64u;
  NSUInteger gemm_tp = 128u;
  if (m == 1) {
    if (qm.bits == 4) {
      pipe = (qm.scale_dtype == 0) ? q_pipe_gemv_q4_bf16 : q_pipe_gemv_q4;
    } else {
      pipe = (qm.scale_dtype == 0) ? q_pipe_gemv_q8_bf16 : q_pipe_gemv_q8;
    }
  } else {
    if (qm.bits == 4) {
      if (qm.scale_dtype == 0) {
        if (m >= 128 && qm.out_rows >= 1024 && q_pipe_gemm_q4_bf16_mpp128) {
          pipe = q_pipe_gemm_q4_bf16_mpp128;
          gemm_bm = 128u;
          gemm_bn = 128u;
          gemm_tp = 256u;
        } else if (m >= 16 && q_pipe_gemm_q4_bf16_mpp) {
          pipe = q_pipe_gemm_q4_bf16_mpp;
          gemm_bm = 64u;
        } else {
          pipe = q_pipe_gemm_q4_bf16;
          gemm_bm = 32u;
        }
      } else {
        pipe = q_pipe_gemm_q4;
      }
    } else {
      if (qm.scale_dtype == 0) {
        if (m >= 16 && q_pipe_gemm_q8_bf16_mpp) {
          pipe = q_pipe_gemm_q8_bf16_mpp;
          gemm_bm = 64u;
        } else {
          pipe = q_pipe_gemm_q8_bf16;
          gemm_bm = 32u;
        }
      } else {
        pipe = q_pipe_gemm_q8;
      }
    }
  }
  [enc setComputePipelineState:pipe];
  [enc setBuffer:bx offset:bx_off atIndex:1];
  [enc setBuffer:by offset:by_off atIndex:2];
  for (const auto &seg : qm.segs) {
    uint32_t gshift = (qm.group_size == 32) ? 5u : ((qm.group_size == 64) ? 6u : 7u);
    QuantDescHost desc{
        uint32_t(m), uint32_t(seg.rows), uint32_t(qm.in_cols),
        uint32_t(seg.row_start), uint32_t(qm.out_rows),
        gshift, uint32_t(qm.scale_dtype),
        uint32_t(seg.scales_off), uint32_t(seg.biases_off),
    };
    [enc setBuffer:seg.metal offset:0 atIndex:0];
    [enc setBytes:&desc length:sizeof(desc) atIndex:3];
    if (m == 1) {
      NSUInteger tgs = (seg.rows + 7u) / 8u;
      NSUInteger tp = (qm.bits == 4) ? 128u : 64u;
      [enc dispatchThreadgroups:MTLSizeMake(tgs, 1, 1) threadsPerThreadgroup:MTLSizeMake(tp, 1, 1)];
    } else if (qm.scale_dtype == 0) {
      NSUInteger gx = (seg.rows + gemm_bn - 1u) / gemm_bn;
      NSUInteger gy = (m + gemm_bm - 1u) / gemm_bm;
      [enc dispatchThreadgroups:MTLSizeMake(gx, gy, 1) threadsPerThreadgroup:MTLSizeMake(gemm_tp, 1, 1)];
    } else {
      NSUInteger gx = (seg.rows + 1u) / 2u;
      NSUInteger gy = (m + 3u) / 4u;
      [enc dispatchThreadgroups:MTLSizeMake(gx, gy, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    }
  }
}

static void encode_quant_matrix_f16x(
    id<MTLComputeCommandEncoder> enc, const QuantMatrix &qm, size_t m,
    id<MTLBuffer> bx_f16, size_t bx_off, id<MTLBuffer> bx_f32, size_t bx_f32_off,
    id<MTLBuffer> by, size_t by_off) {
  if (m >= 16 && qm.scale_dtype == 0 && (qm.in_cols & 63u) == 0u) {
    id<MTLComputePipelineState> pipe = (qm.bits == 4) ? q_pipe_gemm_q4_bf16_mpp_f16x : q_pipe_gemm_q8_bf16_mpp_f16x;
    if (pipe) {
      [enc setComputePipelineState:pipe];
      [enc setBuffer:bx_f16 offset:bx_off atIndex:1];
      [enc setBuffer:by offset:by_off atIndex:2];
      uint32_t gshift = (qm.group_size == 32) ? 5u : ((qm.group_size == 64) ? 6u : 7u);
      for (const auto &seg : qm.segs) {
        QuantDescHost desc{
            uint32_t(m), uint32_t(seg.rows), uint32_t(qm.in_cols),
            uint32_t(seg.row_start), uint32_t(qm.out_rows),
            gshift, uint32_t(qm.scale_dtype),
            uint32_t(seg.scales_off), uint32_t(seg.biases_off),
        };
        [enc setBuffer:seg.metal offset:0 atIndex:0];
        [enc setBytes:&desc length:sizeof(desc) atIndex:3];
        NSUInteger gx = (seg.rows + 63u) / 64u;
        NSUInteger gy = (m + 63u) / 64u;
        [enc dispatchThreadgroups:MTLSizeMake(gx, gy, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
      }
      return;
    }
  }
  encode_quant_matrix(enc, qm, m, bx_f32, bx_f32_off, by, by_off);
}

static bool encode_quant_gate_up_swiglu_m1(
    id<MTLComputeCommandEncoder> enc, const QuantMatrix &qg, const QuantMatrix &qu,
    id<MTLBuffer> bx, size_t bx_off, id<MTLBuffer> bout, size_t bout_off) {
  if (qg.segs.size() != 1 || qu.segs.size() != 1) return false;
  if (qg.scale_dtype != 0 || qu.scale_dtype != 0) return false;
  if (qg.bits != qu.bits || qg.group_size != qu.group_size) return false;
  uint32_t gshift = (qg.group_size == 32) ? 5u : ((qg.group_size == 64) ? 6u : 7u);
  QuantGateUpDescHost gd{
      uint32_t(qg.out_rows), uint32_t(qg.in_cols), gshift,
      uint32_t(qg.segs[0].scales_off), uint32_t(qg.segs[0].biases_off),
      uint32_t(qu.segs[0].scales_off), uint32_t(qu.segs[0].biases_off),
  };
  bool is_q4 = (qg.bits == 4);
  [enc setComputePipelineState:(is_q4 ? q_pipe_gate_up_q4_bf16 : q_pipe_gate_up_q8_bf16)];
  [enc setBuffer:qg.segs[0].metal offset:0 atIndex:0];
  [enc setBuffer:qu.segs[0].metal offset:0 atIndex:1];
  [enc setBuffer:bx offset:bx_off atIndex:2];
  [enc setBuffer:bout offset:bout_off atIndex:3];
  [enc setBytes:&gd length:sizeof(gd) atIndex:4];
  NSUInteger tgs = (qg.out_rows + 3u) / 4u;
  [enc dispatchThreadgroups:MTLSizeMake(tgs, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  return true;
}

static bool quant_project_metal(const QuantMatrix &qm, size_t m, const float *x, float *y) {
  if (!qm_has_metal(qm)) return false;
  pthread_mutex_lock(&gpu_lock);
  if (!ensure_quant_pipelines()) {
    pthread_mutex_unlock(&gpu_lock);
    return false;
  }
  size_t x_bytes = m * qm.in_cols * sizeof(float);
  size_t y_bytes = m * qm.out_rows * sizeof(float);
  bool ok = false;
  @autoreleasepool {
    if (ensure_quant_scratch(x_bytes, y_bytes)) {
      memcpy([q_scratch_x contents], x, x_bytes);
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
      if (cb && enc) {
        encode_quant_matrix(enc, qm, m, q_scratch_x, 0, q_scratch_y, 0);
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        ok = ([cb status] == MTLCommandBufferStatusCompleted);
        if (ok) memcpy(y, [q_scratch_y contents], y_bytes);
      }
    }
  }
  pthread_mutex_unlock(&gpu_lock);
  return ok;
}

static bool quant_multi_metal(const QuantMatrix *const *qms, size_t count, size_t m,
                              size_t in_cols, size_t total_out, const float *x, float *y) {
  pthread_mutex_lock(&gpu_lock);
  bool ok = false;
  if (ensure_quant_pipelines()) {
    size_t x_bytes = m * in_cols * sizeof(float);
    size_t y_bytes = m * total_out * sizeof(float);
    @autoreleasepool {
      if (ensure_quant_scratch(x_bytes, y_bytes)) {
        memcpy([q_scratch_x contents], x, x_bytes);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (cb && enc) {
          size_t y_off = 0;
          for (size_t i = 0; i < count; ++i) {
            encode_quant_matrix(enc, *qms[i], m, q_scratch_x, 0, q_scratch_y, y_off);
            y_off += m * qms[i]->out_rows * sizeof(float);
          }
          [enc endEncoding];
          [cb commit];
          [cb waitUntilCompleted];
          ok = ([cb status] == MTLCommandBufferStatusCompleted);
          if (ok) memcpy(y, [q_scratch_y contents], y_bytes);
        }
      }
    }
  }
  pthread_mutex_unlock(&gpu_lock);
  return ok;
}

static bool quant_ffn_metal(const QuantMatrix &qg, const QuantMatrix &qu, const QuantMatrix &qd,
                            size_t m, const float *x, float *y) {
  size_t width = qg.in_cols, ffn = qg.out_rows;
  pthread_mutex_lock(&gpu_lock);
  bool ok = false;
  if (ensure_quant_pipelines()) {
    size_t x_bytes = m * width * sizeof(float);
    size_t ffn_bytes = m * ffn * sizeof(float);
    size_t y_bytes = std::max(2 * ffn_bytes, x_bytes);
    @autoreleasepool {
      if (ensure_quant_scratch(x_bytes, y_bytes, ffn_bytes)) {
        memcpy([q_scratch_x contents], x, x_bytes);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (cb && enc) {
          encode_quant_matrix(enc, qg, m, q_scratch_x, 0, q_scratch_y, 0);
          encode_quant_matrix(enc, qu, m, q_scratch_x, 0, q_scratch_y, ffn_bytes);
          uint32_t n = uint32_t(m * ffn);
          [enc setComputePipelineState:q_pipe_swiglu];
          [enc setBuffer:q_scratch_y offset:0 atIndex:0];
          [enc setBuffer:q_scratch_y offset:ffn_bytes atIndex:1];
          [enc setBuffer:q_scratch_z offset:0 atIndex:2];
          [enc setBytes:&n length:sizeof(n) atIndex:3];
          NSUInteger tgs = ((n + 3u) / 4u + 255u) / 256u;
          [enc dispatchThreadgroups:MTLSizeMake(tgs, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          encode_quant_matrix(enc, qd, m, q_scratch_z, 0, q_scratch_y, 0);
          [enc endEncoding];
          [cb commit];
          [cb waitUntilCompleted];
          ok = ([cb status] == MTLCommandBufferStatusCompleted);
          if (ok) memcpy(y, [q_scratch_y contents], x_bytes);
        }
      }
    }
  }
  pthread_mutex_unlock(&gpu_lock);
  return ok;
}

struct RmsNormDescHost {
  uint32_t width;
  float eps;
};

static bool quant_out_ffn_metal(const QuantMatrix &qo, const QuantMatrix &qg, const QuantMatrix &qu,
                                const QuantMatrix &qd, size_t m, const Slice s[3], float *y) {
  size_t o_in = qo.in_cols, width = qo.out_rows, ffn = qg.out_rows;
  pthread_mutex_lock(&gpu_lock);
  bool ok = false;
  if (ensure_quant_pipelines()) {
    size_t x_bytes = m * width * sizeof(float);
    size_t oin_bytes = m * o_in * sizeof(float);
    size_t ffn_bytes = m * ffn * sizeof(float);
    size_t y_bytes = std::max(2 * ffn_bytes, x_bytes);
    size_t z_bytes = std::max(std::max(oin_bytes, ffn_bytes), x_bytes);
    size_t g_bytes = width * sizeof(float);
    @autoreleasepool {
      if (ensure_quant_scratch(x_bytes, y_bytes, z_bytes, g_bytes)) {
        memcpy([q_scratch_x contents], y, x_bytes);
        memcpy([q_scratch_z contents], s[0].data, oin_bytes);
        memcpy([q_scratch_g contents], s[1].data, g_bytes);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (cb && enc) {
          encode_quant_matrix(enc, qo, m, q_scratch_z, 0, q_scratch_y, 0);
          RmsNormDescHost rd{uint32_t(width), 1e-6f};
          [enc setComputePipelineState:q_pipe_add_rmsnorm];
          [enc setBuffer:q_scratch_x offset:0 atIndex:0];
          [enc setBuffer:q_scratch_y offset:0 atIndex:1];
          [enc setBuffer:q_scratch_g offset:0 atIndex:2];
          [enc setBuffer:q_scratch_z offset:0 atIndex:3];
          [enc setBytes:&rd length:sizeof(rd) atIndex:4];
          [enc dispatchThreadgroups:MTLSizeMake(m, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          encode_quant_matrix(enc, qg, m, q_scratch_z, 0, q_scratch_y, 0);
          encode_quant_matrix(enc, qu, m, q_scratch_z, 0, q_scratch_y, ffn_bytes);
          uint32_t n_ffn = uint32_t(m * ffn);
          [enc setComputePipelineState:q_pipe_swiglu];
          [enc setBuffer:q_scratch_y offset:0 atIndex:0];
          [enc setBuffer:q_scratch_y offset:ffn_bytes atIndex:1];
          [enc setBuffer:q_scratch_z offset:0 atIndex:2];
          [enc setBytes:&n_ffn length:sizeof(n_ffn) atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(((n_ffn + 3u) / 4u + 255u) / 256u, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          encode_quant_matrix(enc, qd, m, q_scratch_z, 0, q_scratch_y, 0);
          uint32_t n_x = uint32_t(m * width);
          [enc setComputePipelineState:q_pipe_add_inplace];
          [enc setBuffer:q_scratch_x offset:0 atIndex:0];
          [enc setBuffer:q_scratch_y offset:0 atIndex:1];
          [enc setBytes:&n_x length:sizeof(n_x) atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake((n_x + 255u) / 256u, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          [enc endEncoding];
          [cb commit];
          [cb waitUntilCompleted];
          ok = ([cb status] == MTLCommandBufferStatusCompleted);
          if (ok) memcpy(y, [q_scratch_x contents], x_bytes);
        }
      }
    }
  }
  pthread_mutex_unlock(&gpu_lock);
  return ok;
}
