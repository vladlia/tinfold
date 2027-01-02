// Affine 4-bit and 8-bit quantized GEMV (M=1) and masked prefill GEMM (M>1).
// Each segment packs [weights (u32) | pad | scales | pad | biases] in one buffer.

struct QuantDesc {
  uint m;
  uint seg_rows;
  uint in_cols;
  uint row_offset;
  uint out_stride;
  uint group_shift;
  uint scale_dtype; // 0 = BF16, 1 = F16, 2 = F32
  uint scales_off;
  uint biases_off;
};

static inline float q_load_meta(device const uchar *base, uint off, uint idx, uint dtype) {
  if (dtype == 0u) {
    ushort bits = ((device const ushort *)(base + off))[idx];
    return as_type<float>(uint(bits) << 16);
  }
  if (dtype == 1u) {
    half h = ((device const half *)(base + off))[idx];
    return float(h);
  }
  return ((device const float *)(base + off))[idx];
}

static inline float q_bf16(ushort bits) {
  return as_type<float>(uint(bits) << 16);
}

static inline float q_dot8_fast(uint w, float4 xa, float4 xb) {
  ushort lo = ushort(w);
  ushort hi = ushort(w >> 16);
  float4 wa = float4(lo & 0xFu, (lo >> 4) & 0xFu, (lo >> 8) & 0xFu, lo >> 12);
  float4 wb = float4(hi & 0xFu, (hi >> 4) & 0xFu, (hi >> 8) & 0xFu, hi >> 12);
  return dot(wa, xa) + dot(wb, xb);
}

// BF16-specialized 4-bit affine GEMV: 4 simdgroups (128 threads), 2 output rows/sg (8 rows/tg),
// uint4 (32 nibbles = 128-bit coalesced load) per lane per iteration, zero scale_dtype branches.
kernel void quant_gemv_q4_bf16(
    device const uchar *seg [[buffer(0)]],
    device const float *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint tgid [[threadgroup_position_in_grid]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint base_row = (tgid * 4u + sg) * 2u;
  if (base_row >= d.seg_rows) return;
  uint w_quads = d.in_cols >> 5;
  uint groups = d.in_cols >> d.group_shift;
  device const uint4 *w_ptr = (device const uint4 *)seg + base_row * w_quads;
  device const ushort *sc_ptr = (device const ushort *)(seg + d.scales_off) + base_row * groups;
  device const ushort *bi_ptr = (device const ushort *)(seg + d.biases_off) + base_row * groups;
  device const float4 *x4 = (device const float4 *)x;

  float acc0 = 0.0f, acc1 = 0.0f;
  bool r1 = (base_row + 1u) < d.seg_rows;

  for (uint wi = lane; wi < w_quads; wi += 32u) {
    uint g = (wi << 5) >> d.group_shift;
    uint xidx = wi << 3;
    float4 x0 = x4[xidx];
    float4 x1 = x4[xidx + 1u];
    float4 x2 = x4[xidx + 2u];
    float4 x3 = x4[xidx + 3u];
    float4 x4v = x4[xidx + 4u];
    float4 x5 = x4[xidx + 5u];
    float4 x6 = x4[xidx + 6u];
    float4 x7 = x4[xidx + 7u];
    float4 xs = ((x0 + x1) + (x2 + x3)) + ((x4v + x5) + (x6 + x7));
    float xsum = (xs.x + xs.y) + (xs.z + xs.w);

    {
      uint4 w = w_ptr[wi];
      float qx = (q_dot8_fast(w.x, x0, x1) + q_dot8_fast(w.y, x2, x3)) +
                 (q_dot8_fast(w.z, x4v, x5) + q_dot8_fast(w.w, x6, x7));
      acc0 = fma(qx, q_bf16(sc_ptr[g]), fma(xsum, q_bf16(bi_ptr[g]), acc0));
    }
    if (r1) {
      uint4 w = w_ptr[w_quads + wi];
      float qx = (q_dot8_fast(w.x, x0, x1) + q_dot8_fast(w.y, x2, x3)) +
                 (q_dot8_fast(w.z, x4v, x5) + q_dot8_fast(w.w, x6, x7));
      acc1 = fma(qx, q_bf16(sc_ptr[groups + g]), fma(xsum, q_bf16(bi_ptr[groups + g]), acc1));
    }
  }
  acc0 = simd_sum(acc0);
  acc1 = simd_sum(acc1);
  if (lane == 0u) {
    uint out0 = d.row_offset + base_row;
    y[out0] = acc0;
    if (r1) y[out0 + 1u] = acc1;
  }
}

static inline float q_dot8_u8(uint2 w, float4 xa, float4 xb) {
  float4 wa = float4(float(w.x & 0xFFu), float((w.x >> 8) & 0xFFu),
                     float((w.x >> 16) & 0xFFu), float((w.x >> 24) & 0xFFu));
  float4 wb = float4(float(w.y & 0xFFu), float((w.y >> 8) & 0xFFu),
                     float((w.y >> 16) & 0xFFu), float((w.y >> 24) & 0xFFu));
  return dot(wa, xa) + dot(wb, xb);
}

// BF16-specialized 8-bit affine GEMV: 2 simdgroups (64 threads), 4 output rows/sg,
// uint2 (8 bytes) per lane per iteration, zero scale_dtype branches.
kernel void quant_gemv_q8_bf16(
    device const uchar *seg [[buffer(0)]],
    device const float *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint tgid [[threadgroup_position_in_grid]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint base_row = (tgid * 2u + sg) * 4u;
  if (base_row >= d.seg_rows) return;
  uint w_pairs = d.in_cols >> 3;
  uint groups = d.in_cols >> d.group_shift;
  device const uint2 *w_ptr = (device const uint2 *)seg;
  device const ushort *sc_ptr = (device const ushort *)(seg + d.scales_off);
  device const ushort *bi_ptr = (device const ushort *)(seg + d.biases_off);
  device const float4 *x4 = (device const float4 *)x;

  float acc0 = 0.0f, acc1 = 0.0f, acc2 = 0.0f, acc3 = 0.0f;
  bool r1 = (base_row + 1u) < d.seg_rows;
  bool r2 = (base_row + 2u) < d.seg_rows;
  bool r3 = (base_row + 3u) < d.seg_rows;

  for (uint wi = lane; wi < w_pairs; wi += 32u) {
    uint g = (wi << 3) >> d.group_shift;
    float4 xa = x4[wi << 1];
    float4 xb = x4[(wi << 1) + 1u];
    float4 xs = xa + xb;
    float xsum = (xs.x + xs.y) + (xs.z + xs.w);

    {
      uint2 w = w_ptr[base_row * w_pairs + wi];
      acc0 = fma(q_dot8_u8(w, xa, xb), q_bf16(sc_ptr[base_row * groups + g]),
                 fma(xsum, q_bf16(bi_ptr[base_row * groups + g]), acc0));
    }
    if (r1) {
      uint rr = base_row + 1u;
      uint2 w = w_ptr[rr * w_pairs + wi];
      acc1 = fma(q_dot8_u8(w, xa, xb), q_bf16(sc_ptr[rr * groups + g]),
                 fma(xsum, q_bf16(bi_ptr[rr * groups + g]), acc1));
    }
    if (r2) {
      uint rr = base_row + 2u;
      uint2 w = w_ptr[rr * w_pairs + wi];
      acc2 = fma(q_dot8_u8(w, xa, xb), q_bf16(sc_ptr[rr * groups + g]),
                 fma(xsum, q_bf16(bi_ptr[rr * groups + g]), acc2));
    }
    if (r3) {
      uint rr = base_row + 3u;
      uint2 w = w_ptr[rr * w_pairs + wi];
      acc3 = fma(q_dot8_u8(w, xa, xb), q_bf16(sc_ptr[rr * groups + g]),
                 fma(xsum, q_bf16(bi_ptr[rr * groups + g]), acc3));
    }
  }
  acc0 = simd_sum(acc0);
  acc1 = simd_sum(acc1);
  acc2 = simd_sum(acc2);
  acc3 = simd_sum(acc3);
  if (lane == 0u) {
    uint out0 = d.row_offset + base_row;
    y[out0] = acc0;
    if (r1) y[out0 + 1u] = acc1;
    if (r2) y[out0 + 2u] = acc2;
    if (r3) y[out0 + 3u] = acc3;
  }
}

struct QuantGateUpDesc {
  uint out_rows;
  uint in_cols;
  uint group_shift;
  uint g_scales_off;
  uint g_biases_off;
  uint u_scales_off;
  uint u_biases_off;
};

// Fused gate + up + SwiGLU for M=1 BF16-scale Q4: 2 simdgroups (64 threads), 2 output rows/sg
// (4 weight rows/sg total), uint2 (16 nibbles) per lane.
kernel void quant_gate_up_swiglu_q4_bf16(
    device const uchar *seg_g [[buffer(0)]],
    device const uchar *seg_u [[buffer(1)]],
    device const float *x [[buffer(2)]],
    device float *out [[buffer(3)]],
    constant QuantGateUpDesc &d [[buffer(4)]],
    uint tgid [[threadgroup_position_in_grid]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint base_row = (tgid * 2u + sg) * 2u;
  if (base_row >= d.out_rows) return;
  uint w_pairs = d.in_cols >> 4;
  uint groups = d.in_cols >> d.group_shift;
  device const uint2 *wg = (device const uint2 *)seg_g + base_row * w_pairs;
  device const uint2 *wu = (device const uint2 *)seg_u + base_row * w_pairs;
  device const ushort *gsc = (device const ushort *)(seg_g + d.g_scales_off) + base_row * groups;
  device const ushort *gbi = (device const ushort *)(seg_g + d.g_biases_off) + base_row * groups;
  device const ushort *usc = (device const ushort *)(seg_u + d.u_scales_off) + base_row * groups;
  device const ushort *ubi = (device const ushort *)(seg_u + d.u_biases_off) + base_row * groups;
  device const float4 *x4 = (device const float4 *)x;
  bool r1 = (base_row + 1u) < d.out_rows;

  float ag0 = 0.0f, ag1 = 0.0f, au0 = 0.0f, au1 = 0.0f;
  for (uint wi = lane; wi < w_pairs; wi += 32u) {
    uint g = (wi << 4) >> d.group_shift;
    uint xidx = wi << 2;
    float4 xa = x4[xidx];
    float4 xb = x4[xidx + 1u];
    float4 xc = x4[xidx + 2u];
    float4 xd = x4[xidx + 3u];
    float4 xs = (xa + xb) + (xc + xd);
    float xsum = (xs.x + xs.y) + (xs.z + xs.w);

    {
      uint2 w = wg[wi];
      ag0 = fma(q_dot8_fast(w.x, xa, xb) + q_dot8_fast(w.y, xc, xd), q_bf16(gsc[g]),
                fma(xsum, q_bf16(gbi[g]), ag0));
    }
    {
      uint2 w = wu[wi];
      au0 = fma(q_dot8_fast(w.x, xa, xb) + q_dot8_fast(w.y, xc, xd), q_bf16(usc[g]),
                fma(xsum, q_bf16(ubi[g]), au0));
    }
    if (r1) {
      uint2 w = wg[w_pairs + wi];
      ag1 = fma(q_dot8_fast(w.x, xa, xb) + q_dot8_fast(w.y, xc, xd), q_bf16(gsc[groups + g]),
                fma(xsum, q_bf16(gbi[groups + g]), ag1));
      uint2 wu1 = wu[w_pairs + wi];
      au1 = fma(q_dot8_fast(wu1.x, xa, xb) + q_dot8_fast(wu1.y, xc, xd), q_bf16(usc[groups + g]),
                fma(xsum, q_bf16(ubi[groups + g]), au1));
    }
  }
  ag0 = simd_sum(ag0);
  au0 = simd_sum(au0);
  ag1 = simd_sum(ag1);
  au1 = simd_sum(au1);
  if (lane == 0u) {
    out[base_row] = (ag0 / (1.0f + exp(-ag0))) * au0;
    if (r1) out[base_row + 1u] = (ag1 / (1.0f + exp(-ag1))) * au1;
  }
}

// Fused gate + up + SwiGLU for M=1 BF16-scale Q8.
kernel void quant_gate_up_swiglu_q8_bf16(
    device const uchar *seg_g [[buffer(0)]],
    device const uchar *seg_u [[buffer(1)]],
    device const float *x [[buffer(2)]],
    device float *out [[buffer(3)]],
    constant QuantGateUpDesc &d [[buffer(4)]],
    uint tgid [[threadgroup_position_in_grid]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint base_row = (tgid * 2u + sg) * 2u;
  if (base_row >= d.out_rows) return;
  uint w_pairs = d.in_cols >> 3;
  uint groups = d.in_cols >> d.group_shift;
  device const uint2 *wg_ptr = (device const uint2 *)seg_g;
  device const uint2 *wu_ptr = (device const uint2 *)seg_u;
  device const ushort *gsc = (device const ushort *)(seg_g + d.g_scales_off);
  device const ushort *gbi = (device const ushort *)(seg_g + d.g_biases_off);
  device const ushort *usc = (device const ushort *)(seg_u + d.u_scales_off);
  device const ushort *ubi = (device const ushort *)(seg_u + d.u_biases_off);
  device const float4 *x4 = (device const float4 *)x;
  bool r1 = (base_row + 1u) < d.out_rows;

  float ag0 = 0.0f, ag1 = 0.0f, au0 = 0.0f, au1 = 0.0f;
  for (uint wi = lane; wi < w_pairs; wi += 32u) {
    uint g = (wi << 3) >> d.group_shift;
    float4 xa = x4[wi << 1];
    float4 xb = x4[(wi << 1) + 1u];
    float4 xs = xa + xb;
    float xsum = (xs.x + xs.y) + (xs.z + xs.w);

    {
      uint2 wg = wg_ptr[base_row * w_pairs + wi];
      ag0 = fma(q_dot8_u8(wg, xa, xb), q_bf16(gsc[base_row * groups + g]),
                fma(xsum, q_bf16(gbi[base_row * groups + g]), ag0));
      uint2 wu = wu_ptr[base_row * w_pairs + wi];
      au0 = fma(q_dot8_u8(wu, xa, xb), q_bf16(usc[base_row * groups + g]),
                fma(xsum, q_bf16(ubi[base_row * groups + g]), au0));
    }
    if (r1) {
      uint rr = base_row + 1u;
      uint2 wg = wg_ptr[rr * w_pairs + wi];
      ag1 = fma(q_dot8_u8(wg, xa, xb), q_bf16(gsc[rr * groups + g]),
                fma(xsum, q_bf16(gbi[rr * groups + g]), ag1));
      uint2 wu = wu_ptr[rr * w_pairs + wi];
      au1 = fma(q_dot8_u8(wu, xa, xb), q_bf16(usc[rr * groups + g]),
                fma(xsum, q_bf16(ubi[rr * groups + g]), au1));
    }
  }
  ag0 = simd_sum(ag0);
  au0 = simd_sum(au0);
  ag1 = simd_sum(ag1);
  au1 = simd_sum(au1);
  if (lane == 0u) {
    out[base_row] = (ag0 / (1.0f + exp(-ag0))) * au0;
    if (r1) out[base_row + 1u] = (ag1 / (1.0f + exp(-ag1))) * au1;
  }
}

// 4-bit affine GEMV: 4 simdgroups per threadgroup (128 threads), 2 output rows per simdgroup,
// uint2 (16 nibbles) per lane per iteration (always within one group since group_size >= 32).
kernel void quant_gemv_q4(
    device const uchar *seg [[buffer(0)]],
    device const float *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint tgid [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint base_row = (tgid * 4u + sg) * 2u;
  if (base_row >= d.seg_rows) return;
  uint w_pairs = d.in_cols >> 4;
  uint groups = d.in_cols >> d.group_shift;
  device const uint2 *w_ptr = (device const uint2 *)seg;
  device const uint2 *w0 = w_ptr + base_row * w_pairs;
  device const uint2 *w1 = w0 + w_pairs;
  device const float4 *x4 = (device const float4 *)x;
  uint g0 = base_row * groups;
  uint g1 = g0 + groups;

  float acc0 = 0.0f, acc1 = 0.0f;
  bool r1 = (base_row + 1u) < d.seg_rows;

  for (uint wi = lane; wi < w_pairs; wi += 32u) {
    uint col = wi << 4;
    uint g = col >> d.group_shift;
    uint xidx = wi << 2;
    float4 xa = x4[xidx];
    float4 xb = x4[xidx + 1u];
    float4 xc = x4[xidx + 2u];
    float4 xd = x4[xidx + 3u];
    float4 xs = (xa + xb) + (xc + xd);
    float xsum = (xs.x + xs.y) + (xs.z + xs.w);

    {
      uint2 w = w0[wi];
      float sc = q_load_meta(seg, d.scales_off, g0 + g, d.scale_dtype);
      float bi = q_load_meta(seg, d.biases_off, g0 + g, d.scale_dtype);
      float qx = float(w.x & 0xFu) * xa.x + float((w.x >> 4) & 0xFu) * xa.y +
                 float((w.x >> 8) & 0xFu) * xa.z + float((w.x >> 12) & 0xFu) * xa.w +
                 float((w.x >> 16) & 0xFu) * xb.x + float((w.x >> 20) & 0xFu) * xb.y +
                 float((w.x >> 24) & 0xFu) * xb.z + float((w.x >> 28) & 0xFu) * xb.w +
                 float(w.y & 0xFu) * xc.x + float((w.y >> 4) & 0xFu) * xc.y +
                 float((w.y >> 8) & 0xFu) * xc.z + float((w.y >> 12) & 0xFu) * xc.w +
                 float((w.y >> 16) & 0xFu) * xd.x + float((w.y >> 20) & 0xFu) * xd.y +
                 float((w.y >> 24) & 0xFu) * xd.z + float((w.y >> 28) & 0xFu) * xd.w;
      acc0 = fma(qx, sc, fma(xsum, bi, acc0));
    }
    if (r1) {
      uint2 w = w1[wi];
      float sc = q_load_meta(seg, d.scales_off, g1 + g, d.scale_dtype);
      float bi = q_load_meta(seg, d.biases_off, g1 + g, d.scale_dtype);
      float qx = float(w.x & 0xFu) * xa.x + float((w.x >> 4) & 0xFu) * xa.y +
                 float((w.x >> 8) & 0xFu) * xa.z + float((w.x >> 12) & 0xFu) * xa.w +
                 float((w.x >> 16) & 0xFu) * xb.x + float((w.x >> 20) & 0xFu) * xb.y +
                 float((w.x >> 24) & 0xFu) * xb.z + float((w.x >> 28) & 0xFu) * xb.w +
                 float(w.y & 0xFu) * xc.x + float((w.y >> 4) & 0xFu) * xc.y +
                 float((w.y >> 8) & 0xFu) * xc.z + float((w.y >> 12) & 0xFu) * xc.w +
                 float((w.y >> 16) & 0xFu) * xd.x + float((w.y >> 20) & 0xFu) * xd.y +
                 float((w.y >> 24) & 0xFu) * xd.z + float((w.y >> 28) & 0xFu) * xd.w;
      acc1 = fma(qx, sc, fma(xsum, bi, acc1));
    }
  }
  acc0 = simd_sum(acc0);
  acc1 = simd_sum(acc1);
  if (lane == 0u) {
    uint out0 = d.row_offset + base_row;
    y[out0] = acc0;
    if (r1) y[out0 + 1u] = acc1;
  }
}

// 8-bit affine GEMV: 2 simdgroups per threadgroup, 4 output rows per simdgroup.
kernel void quant_gemv_q8(
    device const uchar *seg [[buffer(0)]],
    device const float *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint tgid [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint base_row = (tgid * 2u + sg) * 4u;
  if (base_row >= d.seg_rows) return;
  uint w_words = d.in_cols >> 2;
  uint groups = d.in_cols >> d.group_shift;
  device const uint *w_ptr = (device const uint *)seg;

  float acc0 = 0.0f, acc1 = 0.0f, acc2 = 0.0f, acc3 = 0.0f;
  bool r1 = (base_row + 1u) < d.seg_rows;
  bool r2 = (base_row + 2u) < d.seg_rows;
  bool r3 = (base_row + 3u) < d.seg_rows;

  for (uint wi = lane; wi < w_words; wi += 32u) {
    uint col = wi << 2;
    uint g = col >> d.group_shift;
    float4 xa = ((device const float4 *)x)[wi];
    float x0 = xa.x, x1 = xa.y, x2 = xa.z, x3 = xa.w;
    float xsum = (x0 + x1) + (x2 + x3);

    {
      uint w = w_ptr[base_row * w_words + wi];
      float sc = q_load_meta(seg, d.scales_off, base_row * groups + g, d.scale_dtype);
      float bi = q_load_meta(seg, d.biases_off, base_row * groups + g, d.scale_dtype);
      float qx = float(w & 0xFFu) * x0 + float((w >> 8) & 0xFFu) * x1 +
                 float((w >> 16) & 0xFFu) * x2 + float((w >> 24) & 0xFFu) * x3;
      acc0 += qx * sc + xsum * bi;
    }
    if (r1) {
      uint rr = base_row + 1u;
      uint w = w_ptr[rr * w_words + wi];
      float sc = q_load_meta(seg, d.scales_off, rr * groups + g, d.scale_dtype);
      float bi = q_load_meta(seg, d.biases_off, rr * groups + g, d.scale_dtype);
      float qx = float(w & 0xFFu) * x0 + float((w >> 8) & 0xFFu) * x1 +
                 float((w >> 16) & 0xFFu) * x2 + float((w >> 24) & 0xFFu) * x3;
      acc1 += qx * sc + xsum * bi;
    }
    if (r2) {
      uint rr = base_row + 2u;
      uint w = w_ptr[rr * w_words + wi];
      float sc = q_load_meta(seg, d.scales_off, rr * groups + g, d.scale_dtype);
      float bi = q_load_meta(seg, d.biases_off, rr * groups + g, d.scale_dtype);
      float qx = float(w & 0xFFu) * x0 + float((w >> 8) & 0xFFu) * x1 +
                 float((w >> 16) & 0xFFu) * x2 + float((w >> 24) & 0xFFu) * x3;
      acc2 += qx * sc + xsum * bi;
    }
    if (r3) {
      uint rr = base_row + 3u;
      uint w = w_ptr[rr * w_words + wi];
      float sc = q_load_meta(seg, d.scales_off, rr * groups + g, d.scale_dtype);
      float bi = q_load_meta(seg, d.biases_off, rr * groups + g, d.scale_dtype);
      float qx = float(w & 0xFFu) * x0 + float((w >> 8) & 0xFFu) * x1 +
                 float((w >> 16) & 0xFFu) * x2 + float((w >> 24) & 0xFFu) * x3;
      acc3 += qx * sc + xsum * bi;
    }
  }
  acc0 = simd_sum(acc0);
  acc1 = simd_sum(acc1);
  acc2 = simd_sum(acc2);
  acc3 = simd_sum(acc3);
  if (lane == 0u) {
    uint out0 = d.row_offset + base_row;
    y[out0] = acc0;
    if (r1) y[out0 + 1u] = acc1;
    if (r2) y[out0 + 2u] = acc2;
    if (r3) y[out0 + 3u] = acc3;
  }
}

// Helper to bounds-checked store a simdgroup_float8x8 via a 64-float per-sg scratch slot.
static inline void q_sgm_store_checked(
    simdgroup_float8x8 mat, threadgroup float *slot, device float *y,
    uint m0, uint n0, uint max_m, uint max_n, uint out_stride, uint row_offset, uint lane) {
  simdgroup_store(mat, slot, 8u);
  simdgroup_barrier(mem_flags::mem_threadgroup);
  for (uint i = lane; i < 64u; i += 32u) {
    uint lm = i >> 3;
    uint ln = i & 7u;
    if (m0 + lm < max_m && n0 + ln < max_n) {
      y[(m0 + lm) * out_stride + row_offset + n0 + ln] = slot[i];
    }
  }
  simdgroup_barrier(mem_flags::mem_threadgroup);
}

// BF16-specialized prefill GEMM (Q4) using Apple Silicon hardware simdgroup_matrix:
// Tile BM=32, BN=64, BK=32, 4 simdgroups (128 threads), half inputs -> FP32 accumulators.
kernel void quant_gemm_q4_bf16(
    device const uchar *seg [[buffer(0)]],
    device const float *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint n0 = tgid.x * 64u;
  uint m0 = tgid.y * 32u;
  if (n0 >= d.seg_rows || m0 >= d.m) return;

  constexpr uint XS = 36u;
  constexpr uint WS = 68u;
  threadgroup half Xs[32 * XS];
  threadgroup half Ws[32 * WS];

  uint sg_m = (sg >> 1) * 16u;
  uint sg_n = (sg & 1u) * 32u;

  simdgroup_float8x8 acc[2][4];
  for (uint i = 0u; i < 2u; ++i)
    for (uint j = 0u; j < 4u; ++j)
      acc[i][j] = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);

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
    {
      uint mr0 = m0 + x_row0;
      half4 h0 = (mr0 < d.m) ? half4(*((device const float4 *)(x + mr0 * d.in_cols + k0 + x_col4))) : half4(0.0h);
      *((threadgroup half4 *)(Xs + x_row0 * XS + x_col4)) = h0;

      uint mr1 = m0 + x_row0 + 16u;
      half4 h1 = (mr1 < d.m) ? half4(*((device const float4 *)(x + mr1 * d.in_cols + k0 + x_col4))) : half4(0.0h);
      *((threadgroup half4 *)(Xs + (x_row0 + 16u) * XS + x_col4)) = h1;
    }

    uint g = k0 >> d.group_shift;
    uint kw_base = (k0 >> 3) + w_kw;
    for (uint pass = 0u; pass < 2u; ++pass) {
      uint wn = w_nr0 + pass * 32u;
      uint nr_abs = n0 + wn;
      if (nr_abs < d.seg_rows) {
        uint w = w_ptr[nr_abs * w_words + kw_base];
        half sc = half(q_bf16(sc_ptr[nr_abs * groups + g]));
        half bi = half(q_bf16(bi_ptr[nr_abs * groups + g]));
        ushort lo = ushort(w), hi = ushort(w >> 16);
        Ws[(kb + 0u) * WS + wn] = fma(half(lo & 0xFu), sc, bi);
        Ws[(kb + 1u) * WS + wn] = fma(half((lo >> 4) & 0xFu), sc, bi);
        Ws[(kb + 2u) * WS + wn] = fma(half((lo >> 8) & 0xFu), sc, bi);
        Ws[(kb + 3u) * WS + wn] = fma(half(lo >> 12), sc, bi);
        Ws[(kb + 4u) * WS + wn] = fma(half(hi & 0xFu), sc, bi);
        Ws[(kb + 5u) * WS + wn] = fma(half((hi >> 4) & 0xFu), sc, bi);
        Ws[(kb + 6u) * WS + wn] = fma(half((hi >> 8) & 0xFu), sc, bi);
        Ws[(kb + 7u) * WS + wn] = fma(half(hi >> 12), sc, bi);
      } else {
        for (uint j = 0u; j < 8u; ++j) Ws[(kb + j) * WS + wn] = 0.0h;
      }
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);

    for (uint ks = 0u; ks < 32u; ks += 8u) {
      simdgroup_half8x8 ma0, ma1, mb0, mb1, mb2, mb3;
      simdgroup_load(ma0, Xs + sg_m * XS + ks, XS);
      simdgroup_load(ma1, Xs + (sg_m + 8u) * XS + ks, XS);
      simdgroup_load(mb0, Ws + ks * WS + sg_n, WS);
      simdgroup_load(mb1, Ws + ks * WS + sg_n + 8u, WS);
      simdgroup_load(mb2, Ws + ks * WS + sg_n + 16u, WS);
      simdgroup_load(mb3, Ws + ks * WS + sg_n + 24u, WS);
      simdgroup_multiply_accumulate(acc[0][0], ma0, mb0, acc[0][0]);
      simdgroup_multiply_accumulate(acc[0][1], ma0, mb1, acc[0][1]);
      simdgroup_multiply_accumulate(acc[0][2], ma0, mb2, acc[0][2]);
      simdgroup_multiply_accumulate(acc[0][3], ma0, mb3, acc[0][3]);
      simdgroup_multiply_accumulate(acc[1][0], ma1, mb0, acc[1][0]);
      simdgroup_multiply_accumulate(acc[1][1], ma1, mb1, acc[1][1]);
      simdgroup_multiply_accumulate(acc[1][2], ma1, mb2, acc[1][2]);
      simdgroup_multiply_accumulate(acc[1][3], ma1, mb3, acc[1][3]);
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);
  }

  if (m0 + 32u <= d.m && n0 + 64u <= d.seg_rows) {
    device float *yo = y + (m0 + sg_m) * d.out_stride + d.row_offset + n0 + sg_n;
    simdgroup_store(acc[0][0], yo, d.out_stride);
    simdgroup_store(acc[0][1], yo + 8u, d.out_stride);
    simdgroup_store(acc[0][2], yo + 16u, d.out_stride);
    simdgroup_store(acc[0][3], yo + 24u, d.out_stride);
    yo += 8u * d.out_stride;
    simdgroup_store(acc[1][0], yo, d.out_stride);
    simdgroup_store(acc[1][1], yo + 8u, d.out_stride);
    simdgroup_store(acc[1][2], yo + 16u, d.out_stride);
    simdgroup_store(acc[1][3], yo + 24u, d.out_stride);
  } else {
    threadgroup float *slot = ((threadgroup float *)Xs) + sg * 64u;
    for (uint i = 0u; i < 2u; ++i) {
      for (uint j = 0u; j < 4u; ++j) {
        q_sgm_store_checked(
            acc[i][j], slot, y, m0 + sg_m + i * 8u, n0 + sg_n + j * 8u,
            d.m, d.seg_rows, d.out_stride, d.row_offset, lane);
      }
    }
  }
}

// BF16-specialized prefill GEMM (Q8) using Apple Silicon hardware simdgroup_matrix:
// Tile BM=32, BN=64, BK=32, 4 simdgroups (128 threads), half inputs -> FP32 accumulators.
kernel void quant_gemm_q8_bf16(
    device const uchar *seg [[buffer(0)]],
    device const float *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint n0 = tgid.x * 64u;
  uint m0 = tgid.y * 32u;
  if (n0 >= d.seg_rows || m0 >= d.m) return;

  constexpr uint XS = 36u;
  constexpr uint WS = 68u;
  threadgroup half Xs[32 * XS];
  threadgroup half Ws[32 * WS];

  uint sg_m = (sg >> 1) * 16u;
  uint sg_n = (sg & 1u) * 32u;

  simdgroup_float8x8 acc[2][4];
  for (uint i = 0u; i < 2u; ++i)
    for (uint j = 0u; j < 4u; ++j)
      acc[i][j] = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);

  uint w_words = d.in_cols >> 2;
  uint groups = d.in_cols >> d.group_shift;
  device const uint *w_ptr = (device const uint *)seg;
  device const ushort *sc_ptr = (device const ushort *)(seg + d.scales_off);
  device const ushort *bi_ptr = (device const ushort *)(seg + d.biases_off);

  uint x_row0 = tid >> 3;
  uint x_col4 = (tid & 7u) << 2;
  // 64 N-rows x 8 uints = 512 uints -> 128 threads x 4 passes (tid >> 3 = 0..15 N-row, tid & 7 = 0..7 kw)
  uint w_nr0 = tid >> 3;
  uint w_kw = tid & 7u;
  uint kb = w_kw << 2;

  for (uint k0 = 0u; k0 < d.in_cols; k0 += 32u) {
    {
      uint mr0 = m0 + x_row0;
      half4 h0 = (mr0 < d.m) ? half4(*((device const float4 *)(x + mr0 * d.in_cols + k0 + x_col4))) : half4(0.0h);
      *((threadgroup half4 *)(Xs + x_row0 * XS + x_col4)) = h0;

      uint mr1 = m0 + x_row0 + 16u;
      half4 h1 = (mr1 < d.m) ? half4(*((device const float4 *)(x + mr1 * d.in_cols + k0 + x_col4))) : half4(0.0h);
      *((threadgroup half4 *)(Xs + (x_row0 + 16u) * XS + x_col4)) = h1;
    }

    uint g = k0 >> d.group_shift;
    uint kw_base = (k0 >> 2) + w_kw;
    for (uint pass = 0u; pass < 4u; ++pass) {
      uint wn = w_nr0 + pass * 16u;
      uint nr_abs = n0 + wn;
      if (nr_abs < d.seg_rows) {
        uint w = w_ptr[nr_abs * w_words + kw_base];
        half sc = half(q_bf16(sc_ptr[nr_abs * groups + g]));
        half bi = half(q_bf16(bi_ptr[nr_abs * groups + g]));
        Ws[(kb + 0u) * WS + wn] = fma(half(w & 0xFFu), sc, bi);
        Ws[(kb + 1u) * WS + wn] = fma(half((w >> 8) & 0xFFu), sc, bi);
        Ws[(kb + 2u) * WS + wn] = fma(half((w >> 16) & 0xFFu), sc, bi);
        Ws[(kb + 3u) * WS + wn] = fma(half((w >> 24) & 0xFFu), sc, bi);
      } else {
        for (uint j = 0u; j < 4u; ++j) Ws[(kb + j) * WS + wn] = 0.0h;
      }
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);

    for (uint ks = 0u; ks < 32u; ks += 8u) {
      simdgroup_half8x8 ma0, ma1, mb0, mb1, mb2, mb3;
      simdgroup_load(ma0, Xs + sg_m * XS + ks, XS);
      simdgroup_load(ma1, Xs + (sg_m + 8u) * XS + ks, XS);
      simdgroup_load(mb0, Ws + ks * WS + sg_n, WS);
      simdgroup_load(mb1, Ws + ks * WS + sg_n + 8u, WS);
      simdgroup_load(mb2, Ws + ks * WS + sg_n + 16u, WS);
      simdgroup_load(mb3, Ws + ks * WS + sg_n + 24u, WS);
      simdgroup_multiply_accumulate(acc[0][0], ma0, mb0, acc[0][0]);
      simdgroup_multiply_accumulate(acc[0][1], ma0, mb1, acc[0][1]);
      simdgroup_multiply_accumulate(acc[0][2], ma0, mb2, acc[0][2]);
      simdgroup_multiply_accumulate(acc[0][3], ma0, mb3, acc[0][3]);
      simdgroup_multiply_accumulate(acc[1][0], ma1, mb0, acc[1][0]);
      simdgroup_multiply_accumulate(acc[1][1], ma1, mb1, acc[1][1]);
      simdgroup_multiply_accumulate(acc[1][2], ma1, mb2, acc[1][2]);
      simdgroup_multiply_accumulate(acc[1][3], ma1, mb3, acc[1][3]);
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);
  }

  if (m0 + 32u <= d.m && n0 + 64u <= d.seg_rows) {
    device float *yo = y + (m0 + sg_m) * d.out_stride + d.row_offset + n0 + sg_n;
    simdgroup_store(acc[0][0], yo, d.out_stride);
    simdgroup_store(acc[0][1], yo + 8u, d.out_stride);
    simdgroup_store(acc[0][2], yo + 16u, d.out_stride);
    simdgroup_store(acc[0][3], yo + 24u, d.out_stride);
    yo += 8u * d.out_stride;
    simdgroup_store(acc[1][0], yo, d.out_stride);
    simdgroup_store(acc[1][1], yo + 8u, d.out_stride);
    simdgroup_store(acc[1][2], yo + 16u, d.out_stride);
    simdgroup_store(acc[1][3], yo + 24u, d.out_stride);
  } else {
    threadgroup float *slot = ((threadgroup float *)Xs) + sg * 64u;
    for (uint i = 0u; i < 2u; ++i) {
      for (uint j = 0u; j < 4u; ++j) {
        q_sgm_store_checked(
            acc[i][j], slot, y, m0 + sg_m + i * 8u, n0 + sg_n + j * 8u,
            d.m, d.seg_rows, d.out_stride, d.row_offset, lane);
      }
    }
  }
}

// Masked prefill GEMM (Q4): each simdgroup computes up to 4 M-rows x 1 N-row,
// reusing each unpacked weight word across 4 input tokens in registers.
kernel void quant_gemm_q4(
    device const uchar *seg [[buffer(0)]],
    device const float *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint row = tgid.x * 2u + sg;
  uint m0 = tgid.y * 4u;
  if (row >= d.seg_rows || m0 >= d.m) return;
  uint w_words = d.in_cols >> 3;
  uint groups = d.in_cols >> d.group_shift;
  device const uint *w_ptr = (device const uint *)seg;

  bool m1 = (m0 + 1u) < d.m;
  bool m2 = (m0 + 2u) < d.m;
  bool m3 = (m0 + 3u) < d.m;
  float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
  device const float *x0 = x + m0 * d.in_cols;
  device const float *x1 = x0 + (m1 ? d.in_cols : 0u);
  device const float *x2 = x0 + (m2 ? 2u * d.in_cols : 0u);
  device const float *x3 = x0 + (m3 ? 3u * d.in_cols : 0u);

  for (uint wi = lane; wi < w_words; wi += 32u) {
    uint col = wi << 3;
    uint g = col >> d.group_shift;
    uint w = w_ptr[row * w_words + wi];
    float sc = q_load_meta(seg, d.scales_off, row * groups + g, d.scale_dtype);
    float bi = q_load_meta(seg, d.biases_off, row * groups + g, d.scale_dtype);
    float w0 = float(w & 0xFu) * sc + bi;
    float w1 = float((w >> 4) & 0xFu) * sc + bi;
    float w2 = float((w >> 8) & 0xFu) * sc + bi;
    float w3 = float((w >> 12) & 0xFu) * sc + bi;
    float w4 = float((w >> 16) & 0xFu) * sc + bi;
    float w5 = float((w >> 20) & 0xFu) * sc + bi;
    float w6 = float((w >> 24) & 0xFu) * sc + bi;
    float w7 = float((w >> 28) & 0xFu) * sc + bi;

    a0 += w0 * x0[col] + w1 * x0[col+1] + w2 * x0[col+2] + w3 * x0[col+3] +
          w4 * x0[col+4] + w5 * x0[col+5] + w6 * x0[col+6] + w7 * x0[col+7];
    if (m1) a1 += w0 * x1[col] + w1 * x1[col+1] + w2 * x1[col+2] + w3 * x1[col+3] +
                  w4 * x1[col+4] + w5 * x1[col+5] + w6 * x1[col+6] + w7 * x1[col+7];
    if (m2) a2 += w0 * x2[col] + w1 * x2[col+1] + w2 * x2[col+2] + w3 * x2[col+3] +
                  w4 * x2[col+4] + w5 * x2[col+5] + w6 * x2[col+6] + w7 * x2[col+7];
    if (m3) a3 += w0 * x3[col] + w1 * x3[col+1] + w2 * x3[col+2] + w3 * x3[col+3] +
                  w4 * x3[col+4] + w5 * x3[col+5] + w6 * x3[col+6] + w7 * x3[col+7];
  }
  a0 = simd_sum(a0);
  a1 = simd_sum(a1);
  a2 = simd_sum(a2);
  a3 = simd_sum(a3);
  if (lane == 0u) {
    uint out_col = d.row_offset + row;
    y[m0 * d.out_stride + out_col] = a0;
    if (m1) y[(m0 + 1u) * d.out_stride + out_col] = a1;
    if (m2) y[(m0 + 2u) * d.out_stride + out_col] = a2;
    if (m3) y[(m0 + 3u) * d.out_stride + out_col] = a3;
  }
}

// Masked prefill GEMM (Q8): 4 M-rows x 1 N-row per simdgroup.
kernel void quant_gemm_q8(
    device const uchar *seg [[buffer(0)]],
    device const float *x [[buffer(1)]],
    device float *y [[buffer(2)]],
    constant QuantDesc &d [[buffer(3)]],
    uint2 tgid [[threadgroup_position_in_grid]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint row = tgid.x * 2u + sg;
  uint m0 = tgid.y * 4u;
  if (row >= d.seg_rows || m0 >= d.m) return;
  uint w_words = d.in_cols >> 2;
  uint groups = d.in_cols >> d.group_shift;
  device const uint *w_ptr = (device const uint *)seg;

  bool m1 = (m0 + 1u) < d.m;
  bool m2 = (m0 + 2u) < d.m;
  bool m3 = (m0 + 3u) < d.m;
  float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
  device const float *x0 = x + m0 * d.in_cols;
  device const float *x1 = x0 + (m1 ? d.in_cols : 0u);
  device const float *x2 = x0 + (m2 ? 2u * d.in_cols : 0u);
  device const float *x3 = x0 + (m3 ? 3u * d.in_cols : 0u);

  for (uint wi = lane; wi < w_words; wi += 32u) {
    uint col = wi << 2;
    uint g = col >> d.group_shift;
    uint w = w_ptr[row * w_words + wi];
    float sc = q_load_meta(seg, d.scales_off, row * groups + g, d.scale_dtype);
    float bi = q_load_meta(seg, d.biases_off, row * groups + g, d.scale_dtype);
    float w0 = float(w & 0xFFu) * sc + bi;
    float w1 = float((w >> 8) & 0xFFu) * sc + bi;
    float w2 = float((w >> 16) & 0xFFu) * sc + bi;
    float w3 = float((w >> 24) & 0xFFu) * sc + bi;

    a0 += w0 * x0[col] + w1 * x0[col+1] + w2 * x0[col+2] + w3 * x0[col+3];
    if (m1) a1 += w0 * x1[col] + w1 * x1[col+1] + w2 * x1[col+2] + w3 * x1[col+3];
    if (m2) a2 += w0 * x2[col] + w1 * x2[col+1] + w2 * x2[col+2] + w3 * x2[col+3];
    if (m3) a3 += w0 * x3[col] + w1 * x3[col+1] + w2 * x3[col+2] + w3 * x3[col+3];
  }
  a0 = simd_sum(a0);
  a1 = simd_sum(a1);
  a2 = simd_sum(a2);
  a3 = simd_sum(a3);
  if (lane == 0u) {
    uint out_col = d.row_offset + row;
    y[m0 * d.out_stride + out_col] = a0;
    if (m1) y[(m0 + 1u) * d.out_stride + out_col] = a1;
    if (m2) y[(m0 + 2u) * d.out_stride + out_col] = a2;
    if (m3) y[(m0 + 3u) * d.out_stride + out_col] = a3;
  }
}

kernel void quant_swiglu(
    device const float *gate [[buffer(0)]],
    device const float *up [[buffer(1)]],
    device float *out [[buffer(2)]],
    constant uint &n [[buffer(3)]],
    uint gid [[thread_position_in_grid]]) {
  uint i4 = gid << 2;
  if (i4 + 3u < n) {
    float4 g = *((device const float4 *)(gate + i4));
    float4 u = *((device const float4 *)(up + i4));
    float4 s = g / (1.0f + exp(-g));
    *((device float4 *)(out + i4)) = s * u;
  } else {
    for (uint i = i4; i < n && i < i4 + 4u; ++i) {
      float g = gate[i];
      out[i] = (g / (1.0f + exp(-g))) * up[i];
    }
  }
}

kernel void quant_f32_to_f16(
    device const float *src [[buffer(0)]],
    device half *dst [[buffer(1)]],
    constant uint &n [[buffer(2)]],
    uint gid [[thread_position_in_grid]]) {
  uint i4 = gid << 2;
  if (i4 + 3u < n) {
    *((device half4 *)(dst + i4)) = half4(*((device const float4 *)(src + i4)));
  } else {
    for (uint i = i4; i < n && i < i4 + 4u; ++i) dst[i] = half(src[i]);
  }
}

struct RmsNormDesc {
  uint width;
  float eps;
};

inline void add_rmsnorm_row(device float *x, device const float *upd,
                            device const float *gain, device float *norm_out,
                            constant RmsNormDesc &d, device half *staged,
                            threadgroup float *sg_sums, uint row, uint tid,
                            uint lane, uint sg) {
  uint base = row * d.width;
  float s = 0.0f;
  for (uint i = tid; i < d.width; i += 256u) {
    float v = x[base + i] + upd[base + i];
    x[base + i] = v;
    s = fma(v, v, s);
  }
  s = simd_sum(s);
  if (lane == 0u) sg_sums[sg] = s;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float total = simd_sum((lane < 8u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) sg_sums[0] = rsqrt(total / float(d.width) + d.eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float inv = sg_sums[0];
  for (uint i = tid; i < d.width; i += 256u) {
    float v = x[base + i] * inv * gain[i];
    norm_out[base + i] = v;
    if (staged) staged[base + i] = half(v);
  }
}

kernel void quant_add_rmsnorm(
    device float *x [[buffer(0)]],
    device const float *upd [[buffer(1)]],
    device const float *gain [[buffer(2)]],
    device float *norm_out [[buffer(3)]],
    constant RmsNormDesc &d [[buffer(4)]],
    uint row [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float sums[8];
  add_rmsnorm_row(x, upd, gain, norm_out, d, nullptr, sums, row, tid, lane, sg);
}

kernel void quant_add_rmsnorm_stage(
    device float *x [[buffer(0)]],
    device const float *upd [[buffer(1)]],
    device const float *gain [[buffer(2)]],
    device float *norm_out [[buffer(3)]],
    constant RmsNormDesc &d [[buffer(4)]],
    device half *staged [[buffer(5)]],
    uint row [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float sums[8];
  add_rmsnorm_row(x, upd, gain, norm_out, d, staged, sums, row, tid, lane, sg);
}

kernel void quant_add_inplace(
    device float *x [[buffer(0)]],
    device const float *upd [[buffer(1)]],
    constant uint &n [[buffer(2)]],
    uint gid [[thread_position_in_grid]]) {
  if (gid >= n) return;
  x[gid] += upd[gid];
}

kernel void quant_rmsnorm(
    device const float *x [[buffer(0)]],
    device const float *gain [[buffer(1)]],
    device float *norm_out [[buffer(2)]],
    constant RmsNormDesc &d [[buffer(3)]],
    uint row [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float sg_sums[8];
  uint base = row * d.width;
  float s = 0.0f;
  for (uint i = tid; i < d.width; i += 256u) {
    float v = x[base + i];
    s = fma(v, v, s);
  }
  s = simd_sum(s);
  if (lane == 0u) sg_sums[sg] = s;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float total = simd_sum((lane < 8u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) sg_sums[0] = rsqrt(total / float(d.width) + d.eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float inv = sg_sums[0];
  for (uint i = tid; i < d.width; i += 256u) {
    norm_out[base + i] = x[base + i] * inv * gain[i];
  }
}

struct DeltaConvRecDesc {
  uint hk;
  uint hv;
  uint dk;
  uint dv;
  uint qc;
  uint hist_base;
  uint s_base;
  uint pos;
  float eps;
  uint tiled;
};

static inline float delta_conv_ring_ch(
    device const float *qkv, device float *conv_hist, device const float *conv_w,
    uint hb, uint qc, uint s0, uint s1, uint s2, uint s3, uint ch, bool write_hist) {
  float x0 = conv_hist[hb + s0 * qc + ch];
  float x1 = conv_hist[hb + s1 * qc + ch];
  float x2 = conv_hist[hb + s2 * qc + ch];
  float x3 = qkv[ch];
  if (write_hist) conv_hist[hb + s3 * qc + ch] = x3;
  uint cw = ch * 4u;
  float y = fma(x0, conv_w[cw], fma(x1, conv_w[cw + 1u], fma(x2, conv_w[cw + 2u], x3 * conv_w[cw + 3u])));
  return y / (1.0f + exp(-y));
}

// Fused DeltaNet Conv1D + SiLU + L2-norm + Recurrence + Gated RMSNorm (M=1).
// Uses a 4-slot ring buffer in conv_hist so concurrent vh threadgroups sharing kh
// have zero data race (s3 is only written by vh == kh * ratio, never read at step pos).
// Also uses float4 vectorized 1-write rec_mem update (cuts rec_mem store traffic 2x).
kernel void quant_delta_conv_recurrence(
    device const float *qkv [[buffer(0)]],
    device const float *z_row [[buffer(1)]],
    device const float *a_row [[buffer(2)]],
    device const float *b_row [[buffer(3)]],
    device const float *conv_w [[buffer(4)]],
    device const float *decay_w [[buffer(5)]],
    device const float *bias_w [[buffer(6)]],
    device const float *gain_w [[buffer(7)]],
    device float *conv_hist [[buffer(8)]],
    device float *rec_mem [[buffer(9)]],
    device float *gated_out [[buffer(10)]],
    constant DeltaConvRecDesc &d [[buffer(11)]],
    uint vh [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  if (vh >= d.hv) return;
  threadgroup float qn[128];
  threadgroup float kn[128];
  threadgroup float out_h[128];
  threadgroup float sg_sums[8];
  threadgroup float shared_params[2];

  uint ratio = d.hv / d.hk;
  uint kh = d.tiled ? vh % d.hk : vh / ratio;
  bool is_first_vh = d.tiled ? vh < d.hk : vh == kh * ratio;
  uint q_off = kh * d.dk;
  uint k_off = d.hk * d.dk + kh * d.dk;
  uint v_off = 2u * d.hk * d.dk + vh * d.dv;

  uint s0 = (d.pos + 1u) & 3u;
  uint s1 = (d.pos + 2u) & 3u;
  uint s2 = (d.pos + 3u) & 3u;
  uint s3 = d.pos & 3u;

  float qv = (tid < d.dk) ? delta_conv_ring_ch(qkv, conv_hist, conv_w, d.hist_base, d.qc, s0, s1, s2, s3, q_off + tid, is_first_vh) : 0.0f;
  float kv = (tid < d.dk) ? delta_conv_ring_ch(qkv, conv_hist, conv_w, d.hist_base, d.qc, s0, s1, s2, s3, k_off + tid, is_first_vh) : 0.0f;
  float vv = (tid < d.dv) ? delta_conv_ring_ch(qkv, conv_hist, conv_w, d.hist_base, d.qc, s0, s1, s2, s3, v_off + tid, true) : 0.0f;

  float qs = simd_sum(qv * qv);
  float ks = simd_sum(kv * kv);
  if (lane == 0u) {
    sg_sums[sg] = qs;
    sg_sums[4u + sg] = ks;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float tot = simd_sum((lane < 4u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) shared_params[0] = rsqrt(float(d.dk)) * rsqrt(tot + d.eps);
  } else if (sg == 1u) {
    float tot = simd_sum((lane < 4u) ? sg_sums[4u + lane] : 0.0f);
    if (lane == 0u) shared_params[1] = rsqrt(tot + d.eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (tid < d.dk) {
    qn[tid] = qv * shared_params[0];
    kn[tid] = kv * shared_params[1];
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  float av = a_row[vh] + bias_w[vh];
  float sp = (av > 20.0f) ? av : ((av < -20.0f) ? exp(av) : log(1.0f + exp(av)));
  float dec = exp(-exp(decay_w[vh]) * sp);
  float beta = 1.0f / (1.0f + exp(-b_row[vh]));

  if (tid < d.dv) {
    device float *row = rec_mem + d.s_base + (vh * d.dv + tid) * d.dk;
    if ((d.dk & 3u) == 0u) {
      device float4 *row4 = (device float4 *)row;
      uint dk4 = d.dk >> 2;
      float4 p4 = float4(0.0f);
      for (uint ki = 0u; ki < dk4; ++ki) {
        uint k = ki << 2;
        float4 kv4 = float4(kn[k], kn[k + 1u], kn[k + 2u], kn[k + 3u]);
        p4 = fma(row4[ki], kv4, p4);
      }
      float pred = dec * ((p4.x + p4.y) + (p4.z + p4.w));
      float dv_val = beta * (vv - pred);
      float4 r4 = float4(0.0f);
      for (uint ki = 0u; ki < dk4; ++ki) {
        uint k = ki << 2;
        float4 kv4 = float4(kn[k], kn[k + 1u], kn[k + 2u], kn[k + 3u]);
        float4 qv4 = float4(qn[k], qn[k + 1u], qn[k + 2u], qn[k + 3u]);
        float4 sv = fma(float4(dv_val), kv4, row4[ki] * dec);
        row4[ki] = sv;
        r4 = fma(sv, qv4, r4);
      }
      out_h[tid] = (r4.x + r4.y) + (r4.z + r4.w);
    } else {
      float pred = 0.0f;
      for (uint ki = 0u; ki < d.dk; ++ki) {
        pred = fma(row[ki], kn[ki], pred);
      }
      pred *= dec;
      float dv_val = beta * (vv - pred);
      float ro = 0.0f;
      for (uint ki = 0u; ki < d.dk; ++ki) {
        float sv = fma(dv_val, kn[ki], row[ki] * dec);
        row[ki] = sv;
        ro = fma(sv, qn[ki], ro);
      }
      out_h[tid] = ro;
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  float ov = (tid < d.dv) ? out_h[tid] : 0.0f;
  float os = simd_sum(ov * ov);
  if (lane == 0u) sg_sums[sg] = os;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float tot = simd_sum((lane < 4u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) shared_params[0] = rsqrt(tot / float(d.dv) + d.eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (tid < d.dv) {
    float zv = z_row[vh * d.dv + tid];
    float sz = zv / (1.0f + exp(-zv));
    gated_out[vh * d.dv + tid] = (ov * shared_params[0] * gain_w[tid]) * sz;
  }
}

struct DeltaConvDesc {
  uint qc;
  uint hist_base;
};

kernel void quant_delta_conv_silu(
    device float *qkv [[buffer(0)]],
    device float *conv_hist [[buffer(1)]],
    device const float *conv_w [[buffer(2)]],
    constant DeltaConvDesc &d [[buffer(3)]],
    uint ch [[thread_position_in_grid]]) {
  if (ch >= d.qc) return;
  uint hb = d.hist_base;
  float x0 = conv_hist[hb + ch];
  float x1 = conv_hist[hb + d.qc + ch];
  float x2 = conv_hist[hb + 2u * d.qc + ch];
  float x3 = qkv[ch];
  conv_hist[hb + ch] = x1;
  conv_hist[hb + d.qc + ch] = x2;
  conv_hist[hb + 2u * d.qc + ch] = x3;
  uint cw = ch * 4u;
  float y = fma(x0, conv_w[cw], fma(x1, conv_w[cw + 1u], fma(x2, conv_w[cw + 2u], x3 * conv_w[cw + 3u])));
  qkv[ch] = y / (1.0f + exp(-y));
}

struct DeltaRecDesc {
  uint hk;
  uint hv;
  uint dk;
  uint dv;
  uint s_base;
  float eps;
};

kernel void quant_delta_recurrence(
    device const float *qkv [[buffer(0)]],
    device const float *z_row [[buffer(1)]],
    device const float *a_row [[buffer(2)]],
    device const float *b_row [[buffer(3)]],
    device const float *decay_w [[buffer(4)]],
    device const float *bias_w [[buffer(5)]],
    device const float *gain_w [[buffer(6)]],
    device float *rec_mem [[buffer(7)]],
    device float *gated_out [[buffer(8)]],
    constant DeltaRecDesc &d [[buffer(9)]],
    uint vh [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  if (vh >= d.hv) return;
  threadgroup float qn[128];
  threadgroup float kn[128];
  threadgroup float out_h[128];
  threadgroup float sg_sums[4];
  threadgroup float shared_params[2];

  uint kh = vh / (d.hv / d.hk);
  uint q_off = kh * d.dk;
  uint k_off = d.hk * d.dk + kh * d.dk;
  uint v_off = 2u * d.hk * d.dk + vh * d.dv;

  float qv = (tid < d.dk) ? qkv[q_off + tid] : 0.0f;
  float kv = (tid < d.dk) ? qkv[k_off + tid] : 0.0f;
  float qs = simd_sum(qv * qv);
  float ks = simd_sum(kv * kv);
  if (lane == 0u) { sg_sums[sg] = qs; }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float tot = simd_sum((lane < 4u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) shared_params[0] = rsqrt(float(d.dk)) * rsqrt(tot + d.eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (lane == 0u) { sg_sums[sg] = ks; }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float tot = simd_sum((lane < 4u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) shared_params[1] = rsqrt(tot + d.eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (tid < d.dk) {
    qn[tid] = qv * shared_params[0];
    kn[tid] = kv * shared_params[1];
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  float av = a_row[vh] + bias_w[vh];
  float sp = (av > 20.0f) ? av : ((av < -20.0f) ? exp(av) : log(1.0f + exp(av)));
  float dec = exp(-exp(decay_w[vh]) * sp);
  float beta = 1.0f / (1.0f + exp(-b_row[vh]));

  if (tid < d.dv) {
    device float *row = rec_mem + d.s_base + (vh * d.dv + tid) * d.dk;
    float pred = 0.0f;
    for (uint ki = 0u; ki < d.dk; ++ki) {
      float sv = row[ki] * dec;
      row[ki] = sv;
      pred = fma(sv, kn[ki], pred);
    }
    float dv_val = beta * (qkv[v_off + tid] - pred);
    float ro = 0.0f;
    for (uint ki = 0u; ki < d.dk; ++ki) {
      float sv = fma(dv_val, kn[ki], row[ki]);
      row[ki] = sv;
      ro = fma(sv, qn[ki], ro);
    }
    out_h[tid] = ro;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  float ov = (tid < d.dv) ? out_h[tid] : 0.0f;
  float os = simd_sum(ov * ov);
  if (lane == 0u) sg_sums[sg] = os;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float tot = simd_sum((lane < 4u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) shared_params[0] = rsqrt(tot / float(d.dv) + d.eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (tid < d.dv) {
    float zv = z_row[vh * d.dv + tid];
    float sz = zv / (1.0f + exp(-zv));
    gated_out[vh * d.dv + tid] = (ov * shared_params[0] * gain_w[tid]) * sz;
  }
}

struct KvSlabTable { device uchar *slabs[1024]; };

inline device uchar *kv_plane(constant KvSlabTable &pool, uint block,
                              uint layers, uint layer, ulong bytes) {
  return pool.slabs[(block >> 6) & 1023u] + (ulong(block & 63u) * layers + layer) * 2ul * bytes;
}

inline void store_q8(device uchar *base, ulong n, ulong off, float x,
                     threadgroup float *scratch, uint lane, uint sg,
                     device atomic_uint *error) {
  float peak = simd_max(isfinite(x) ? abs(x) : INFINITY);
  if (!lane) scratch[sg] = peak;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  peak = max(scratch[sg & ~1u], scratch[sg | 1u]);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (!isfinite(peak)) {
    atomic_store_explicit(error, 1u, memory_order_relaxed);
    peak = 0;
  }
  if (off >= n) return;
  half scale = half(min(peak / 127.0f, 65504.0f));
  if (!(off & 63ul)) ((device half *)(base + n))[off >> 6] = scale;
  ((device char *)base)[off] = scale == 0.0h ? 0 :
      char(clamp(rint(x / float(scale)), -127.0f, 127.0f));
}

inline float load_q8(device const uchar *base, ulong n, ulong off) {
  return float(((device const char *)base)[off]) *
         float(((device const half *)(base + n))[off >> 6]);
}

struct QkRopeDesc {
  uint heads;
  uint kv_heads;
  uint head_dim;
  uint rotary_pairs;
  uint pos;
  uint full_layers;
  uint full_idx;
  uint kv_format;
  float eps;
};

static inline ushort f32_to_bf16_u16(float v) {
  uint bits = as_type<uint>(v);
  uint l = (bits >> 16) & 1u;
  return ushort((bits + 0x7fffu + l) >> 16);
}

static inline float bf16_u16_to_f32(ushort v) {
  return as_type<float>(uint(v) << 16);
}

kernel void quant_qk_rope_store(
    device const float *proj [[buffer(0)]],
    device const float *qgain [[buffer(1)]],
    device const float *kgain [[buffer(2)]],
    device const float *cos_sin [[buffer(3)]],
    device float *q_rot [[buffer(4)]],
    constant KvSlabTable &pool [[buffer(5)]],
    device uint *blocks [[buffer(6)]],
    constant QkRopeDesc &d [[buffer(7)]],
    uint tgid [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float vals[256];
  threadgroup float sg_sums[4];
  uint hd = d.head_dim;
  uint q_out = d.heads * 2u * hd;
  uint kv_w = d.kv_heads * hd;
  bool is_q = tgid < d.heads;
  uint h = is_q ? tgid : (tgid - d.heads);
  device const float *src = is_q ? (proj + h * 2u * hd) : (proj + q_out + h * hd);
  device const float *gn = is_q ? qgain : kgain;

  float sq = 0.0f;
  for (uint i = tid; i < hd; i += 128u) {
    float v = src[i];
    vals[i] = v;
    sq = fma(v, v, sq);
  }
  sq = simd_sum(sq);
  if (lane == 0u) sg_sums[sg] = sq;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float tot = simd_sum((lane < 4u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) sg_sums[0] = rsqrt(tot / float(hd) + d.eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float inv = sg_sums[0];
  for (uint i = tid; i < hd; i += 128u) {
    vals[i] = vals[i] * inv * gn[i];
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  uint pairs = d.rotary_pairs;
  device const float *co = cos_sin;
  device const float *si = cos_sin + pairs;
  if (is_q) {
    uint dst_off = h * hd;
    for (uint i = tid; i < pairs; i += 128u) {
      float a = vals[i], b = vals[i + pairs];
      q_rot[dst_off + i] = a * co[i] - b * si[i];
      q_rot[dst_off + i + pairs] = b * co[i] + a * si[i];
    }
    for (uint i = 2u * pairs + tid; i < hd; i += 128u) {
      q_rot[dst_off + i] = vals[i];
    }
  } else {
    ulong n_elem = 32ul * kv_w;
    ulong bytes = d.kv_format == 2u ? n_elem + n_elem / 32ul :
                  n_elem * (d.kv_format == 1u ? 2ul : 4ul);
    device uchar *k_cache = kv_plane(pool, blocks[1u + ((d.pos) >> 5)],
                                     d.full_layers, d.full_idx, bytes);
    device uchar *v_cache = k_cache + bytes;
    ulong cache_off = ulong((d.pos) & 31u) * kv_w + ulong(h) * hd;
    device const float *v_src = proj + q_out + kv_w + h * hd;
    for (uint start = 0; start < hd; start += 128u) {
      uint i = start + tid;
      float kv_val = i < hd ? vals[i] : 0.0f;
      if (i < pairs) {
        kv_val = vals[i] * co[i] - vals[i + pairs] * si[i];
      } else if (i < 2u * pairs) {
        uint p = i - pairs;
        kv_val = vals[i] * co[p] + vals[p] * si[p];
      }
      if (d.kv_format == 2u) {
        // Pad inactive lanes in the last group so all lanes reach the barriers.
        ulong idx = i < hd ? cache_off + i : n_elem;
        store_q8(k_cache, n_elem, idx, kv_val, sg_sums, lane, sg, (device atomic_uint *)blocks);
        store_q8(v_cache, n_elem, idx, i < hd ? v_src[i] : 0.0f, sg_sums, lane, sg, (device atomic_uint *)blocks);
      } else if (i >= hd) {
        continue;
      } else if (d.kv_format == 1u) {
        ((device ushort *)k_cache)[cache_off + i] = f32_to_bf16_u16(kv_val);
        ((device ushort *)v_cache)[cache_off + i] = f32_to_bf16_u16(v_src[i]);
      } else {
        ((device float *)k_cache)[cache_off + i] = kv_val;
        ((device float *)v_cache)[cache_off + i] = v_src[i];
      }
    }
  }
}

// Specialize the hot attention loops once per format. Writers still
// use the session descriptor because they touch only the new rows.
constant uint kv_attention_format [[function_constant(0)]];

struct GqaDesc {
  uint heads;
  uint kv_heads;
  uint head_dim;
  uint seq_len;
  uint full_layers;
  uint full_idx;
  uint kv_format;
  float scale;
  uint sliding_window;
  uint gate_contiguous;
  uint branch_hi;
};

kernel void quant_gqa_attend(
    device const float *q_rot [[buffer(0)]],
    device const float *proj [[buffer(1)]],
    constant KvSlabTable &pool [[buffer(2)]],
    device const uint *blocks [[buffer(3)]],
    device float *attn_out [[buffer(4)]],
    constant GqaDesc &d [[buffer(5)]],
    uint h [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  if (h >= d.heads) return;
  threadgroup float partials[8][4];
  threadgroup float scores[8];
  uint hd = d.head_dim;
  uint kv_w = d.kv_heads * hd;
  uint kvh = h / (d.heads / d.kv_heads);
  uint q_off = h * hd;
  bool has1 = (tid + 128u) < hd;
  float q0 = q_rot[q_off + tid];
  float q1 = has1 ? q_rot[q_off + tid + 128u] : 0.0f;

  float m_val = -1.0e30f;
  float l_val = 0.0f;
  float acc0 = 0.0f, acc1 = 0.0f;
  ulong layer_base = ulong(kvh) * hd;

  uint win_start = (d.sliding_window > 0u && d.seq_len > d.sliding_window) ? (d.seq_len - d.sliding_window) : 0u;
  uint start_page = win_start >> 5;
  uint first_off = win_start & 31u;
  for (uint base = start_page * 32u; base < d.seq_len; base += 32u) {
    ulong n_elem = 32ul * kv_w;
    ulong bytes = kv_attention_format == 2u ? n_elem + n_elem / 32ul :
                  n_elem * (kv_attention_format == 1u ? 2ul : 4ul);
    device uchar *k_cache = kv_plane(pool, blocks[1u + ((base) >> 5)],
                                     d.full_layers, d.full_idx, bytes);
    device uchar *v_cache = k_cache + bytes;
    // Each SIMD group completes two of eight reductions. The next
    // partials barrier protects scores from being overwritten early.
    // Preserve token order in the FP32 softmax recurrence.
    uint rows = min(32u, d.seq_len - base);
    uint first = (base == start_page * 32u) ? first_off : 0u;
    for (uint t = first; t < rows; t += 8u) {
      float values0[8], values1[8];
      uint valid = min(8u, rows - t);
      #pragma unroll
      for (uint j = 0; j < 8u; ++j) {
        ulong coff = layer_base + ulong(t + min(j, valid - 1u)) * kv_w;
        float k0, k1, v0, v1;
        if (kv_attention_format == 2u) {
          k0 = load_q8(k_cache, n_elem, coff + tid);
          v0 = load_q8(v_cache, n_elem, coff + tid);
          k1 = has1 ? load_q8(k_cache, n_elem, coff + tid + 128u) : 0;
          v1 = has1 ? load_q8(v_cache, n_elem, coff + tid + 128u) : 0;
        } else if (kv_attention_format == 1u) {
          device const ushort *kc = (device const ushort *)k_cache;
          device const ushort *vc = (device const ushort *)v_cache;
          k0 = bf16_u16_to_f32(kc[coff + tid]);
          v0 = bf16_u16_to_f32(vc[coff + tid]);
          k1 = has1 ? bf16_u16_to_f32(kc[coff + tid + 128u]) : 0.0f;
          v1 = has1 ? bf16_u16_to_f32(vc[coff + tid + 128u]) : 0.0f;
        } else {
          device const float *kc = (device const float *)k_cache;
          device const float *vc = (device const float *)v_cache;
          k0 = kc[coff + tid];
          v0 = vc[coff + tid];
          k1 = has1 ? kc[coff + tid + 128u] : 0.0f;
          v1 = has1 ? vc[coff + tid + 128u] : 0.0f;
        }
        float dot = simd_sum(fma(q0, k0, q1 * k1));
        if (lane == 0u) partials[j][sg] = dot;
        values0[j] = v0;
        values1[j] = v1;
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);
      #pragma unroll
      for (uint j = 0; j < 8u; j += 4u) {
        float total = simd_sum(lane < 4u ? partials[j + sg][lane] : 0.0f);
        if (lane == 0u) scores[j + sg] = total * d.scale;
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);
      #pragma unroll
      for (uint j = 0; j < 8u; ++j) {
        if (j >= valid) break;
        float sc = scores[j];
        float m_new = max(m_val, sc);
        float alpha = exp(m_val - m_new);
        float p = exp(sc - m_new);
        l_val = fma(l_val, alpha, p);
        acc0 = fma(acc0, alpha, p * values0[j]);
        if (has1) acc1 = fma(acc1, alpha, p * values1[j]);
        m_val = m_new;
      }
    }
  }
  float inv_l = 1.0f / l_val;
  uint g_off = d.gate_contiguous ? (h * hd) : ((h * 2u + 1u) * hd);
  float g0 = proj[g_off + tid];
  attn_out[q_off + tid] = (acc0 * inv_l) * (1.0f / (1.0f + exp(-g0)));
  if (has1) {
    float g1 = proj[g_off + tid + 128u];
    attn_out[q_off + tid + 128u] = (acc1 * inv_l) * (1.0f / (1.0f + exp(-g1)));
  }
}

// ---- Batched GPU prefill kernels (M > 1) ----

struct DeltaBatchConvDesc {
  uint qc;
  uint m;
  uint hist_base;
  uint pos, save_stride, branch;
};

kernel void quant_delta_conv_silu_batch(
    device float *qkv [[buffer(0)]],
    device float *conv_hist [[buffer(1)]],
    device const float *conv_w [[buffer(2)]],
    constant DeltaBatchConvDesc &d [[buffer(3)]],
    device float *states [[buffer(4)]],
    uint ch [[thread_position_in_grid]]) {
  if (ch >= d.qc) return;
  uint hb = d.hist_base;
  uint cw = ch * 4u;
  float w0 = conv_w[cw];
  float w1 = conv_w[cw + 1u];
  float w2 = conv_w[cw + 2u];
  float w3 = conv_w[cw + 3u];
  float x0 = conv_hist[hb + ((d.pos + 1u) & 3u) * d.qc + ch];
  float x1 = conv_hist[hb + ((d.pos + 2u) & 3u) * d.qc + ch];
  float x2 = conv_hist[hb + ((d.pos + 3u) & 3u) * d.qc + ch];
  uint path = 0, extra = d.m - popcount(d.branch), mask = d.branch;
  for (uint step = 0; step < d.m; ++step) {
    bool leaf = (mask & 15u) != 0;
    uint r = leaf ? extra++ : path++;
    mask = leaf ? (mask & (mask - 1)) : mask >> 4;
    float x3 = qkv[r * d.qc + ch];
    float y = fma(x0, w0, fma(x1, w1, fma(x2, w2, x3 * w3)));
    qkv[r * d.qc + ch] = y / (1.0f + exp(-y));
    if (leaf) {
      uint slot = hb + d.save_stride * r + ch;
      states[slot + ((d.pos + path + 2u) & 3u) * d.qc] = x1;
      states[slot + ((d.pos + path + 3u) & 3u) * d.qc] = x2;
      states[slot + ((d.pos + path) & 3u) * d.qc] = x3;
      continue;
    }
    x0 = x1;
    x1 = x2;
    x2 = x3;
    if (d.save_stride) {
      uint slot = hb + d.save_stride * r + ch;
      states[slot + ((d.pos + r + 2u) & 3u) * d.qc] = x0;
      states[slot + ((d.pos + r + 3u) & 3u) * d.qc] = x1;
      states[slot + ((d.pos + r) & 3u) * d.qc] = x2;
    }
  }
  if (d.branch) return; // The host selects a checkpoint after verification.
  uint p_next = d.pos + d.m;
  conv_hist[hb + ((p_next + 1u) & 3u) * d.qc + ch] = x0;
  conv_hist[hb + ((p_next + 2u) & 3u) * d.qc + ch] = x1;
  conv_hist[hb + ((p_next + 3u) & 3u) * d.qc + ch] = x2;
}

struct DeltaBatchRecDesc {
  uint hk;
  uint hv;
  uint dk;
  uint dv;
  uint qc;
  uint m;
  uint s_base;
  float eps;
  uint tiled, save_stride, branch;
};

// Register-resident batched DeltaNet recurrence: 256 threads/tg (2 threads per dv row),
// loads rec_mem state into float4 registers ONCE before the M-token loop and stores ONCE after.
// Cuts rec_mem global memory traffic by M-fold (128x at M=128) with zero register spilling.
kernel void quant_delta_recurrence_batch(
    device const float *qkv [[buffer(0)]],
    device const float *z_mat [[buffer(1)]],
    device const float *a_mat [[buffer(2)]],
    device const float *b_mat [[buffer(3)]],
    device const float *decay_w [[buffer(4)]],
    device const float *bias_w [[buffer(5)]],
    device const float *gain_w [[buffer(6)]],
    device float *rec_mem [[buffer(7)]],
    device float *gated_out [[buffer(8)]],
    constant DeltaBatchRecDesc &d [[buffer(9)]],
    device float *states [[buffer(10)]],
    uint vh [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  if (vh >= d.hv) return;
  threadgroup float qn[128];
  threadgroup float kn[128];
  threadgroup float out_h[128];
  threadgroup float sg_sums[8];
  threadgroup float out_scale;

  uint kh = d.tiled ? vh % d.hk : vh / (d.hv / d.hk);
  uint q_off = kh * d.dk;
  uint k_off = d.hk * d.dk + kh * d.dk;
  uint v_off = 2u * d.hk * d.dk + vh * d.dv;
  uint zc = d.hv * d.dv;
  float dw = exp(decay_w[vh]);
  float bw = bias_w[vh];
  float gw = (tid < d.dv) ? gain_w[tid] : 0.0f;

  uint vi = tid >> 1;
  uint half_k = tid & 1u;
  bool fast_reg = ((d.dk & 7u) == 0u && d.dk <= 128u);
  uint half_dk = d.dk >> 1;
  uint half_dk4 = half_dk >> 2;
  uint k_start = half_k * half_dk;

  float4 s_reg[16];
  device float *row_base = (vi < d.dv) ? (rec_mem + d.s_base + (vh * d.dv + vi) * d.dk) : nullptr;
  if (fast_reg && vi < d.dv) {
    device const float4 *src4 = (device const float4 *)(row_base + k_start);
    for (uint ki = 0u; ki < half_dk4; ++ki) {
      s_reg[ki] = src4[ki];
    }
  }

  // The leaf reads the common parent before the primary child advances it.
  uint path = 0, extra = d.m - popcount(d.branch), mask = d.branch;
  for (uint step = 0; step < d.m; ++step) {
    bool leaf = (mask & 15u) != 0;
    uint r = leaf ? extra++ : path++;
    mask = leaf ? (mask & (mask - 1)) : mask >> 4;
    device const float *qkv_r = qkv + r * d.qc;
    if (tid < 128u) {
      float qv = (tid < d.dk) ? qkv_r[q_off + tid] : 0.0f;
      float kv = (tid < d.dk) ? qkv_r[k_off + tid] : 0.0f;
      float qs = simd_sum(qv * qv);
      float ks = simd_sum(kv * kv);
      if (lane == 0u) {
        sg_sums[sg] = qs;
        sg_sums[4u + sg] = ks;
      }
      if (tid < d.dk) {
        qn[tid] = qv;
        kn[tid] = kv;
      }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    // Each SIMD group reduces the same four partials. Keeping the scale
    // local removes one barrier without regrouping the input squares.
    if (tid < 128u) {
      float qs = simd_sum(lane < 4u ? sg_sums[lane] : 0.0f);
      float ks = simd_sum(lane < 4u ? sg_sums[4u + lane] : 0.0f);
      if (tid < d.dk) {
        qn[tid] *= rsqrt(float(d.dk)) * rsqrt(qs + d.eps);
        kn[tid] *= rsqrt(ks + d.eps);
      }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    float av = a_mat[r * d.hv + vh] + bw;
    float sp = (av > 20.0f) ? av : ((av < -20.0f) ? exp(av) : log(1.0f + exp(av)));
    float dec = exp(-dw * sp);
    float beta = 1.0f / (1.0f + exp(-b_mat[r * d.hv + vh]));

    if (fast_reg) {
      if (vi < d.dv) {
        float vv = qkv_r[v_off + vi];
        // Unroll the two dependent FMA chains without changing their reduction order.
        float4 p4 = float4(0.0f);
#pragma unroll 8
        for (uint ki = 0u; ki < half_dk4; ++ki) {
          uint k = k_start + (ki << 2);
          float4 kv4 = float4(kn[k], kn[k + 1u], kn[k + 2u], kn[k + 3u]);
          p4 = fma(s_reg[ki], kv4, p4);
        }
        float pred_h = (p4.x + p4.y) + (p4.z + p4.w);
        float pred = dec * (pred_h + simd_shuffle_xor(pred_h, 1u));
        float dv_val = beta * (vv - pred);
        float4 r4 = float4(0.0f);
#pragma unroll 16
        for (uint ki = 0u; ki < half_dk4; ++ki) {
          uint k = k_start + (ki << 2);
          float4 kv4 = float4(kn[k], kn[k + 1u], kn[k + 2u], kn[k + 3u]);
          float4 qv4 = float4(qn[k], qn[k + 1u], qn[k + 2u], qn[k + 3u]);
          float4 sv = fma(float4(dv_val), kv4, s_reg[ki] * dec);
          if (!leaf) s_reg[ki] = sv;
          r4 = fma(sv, qv4, r4);
        }
        float ro_h = (r4.x + r4.y) + (r4.z + r4.w);
        float ro = ro_h + simd_shuffle_xor(ro_h, 1u);
        // For verification retain a rank-one update per head instead of
        // a 128 x 128 copy. Only the accepted prefix is applied to rec_mem.
        if (d.save_stride && !half_k) {
          uint head = d.s_base / (128 * 128) + vh;
          device float *update = states + (r * d.save_stride + head) * 260;
          update[vi] = kn[vi];
          update[128 + vi] = dv_val;
          if (!vi) update[256] = dec;
        }
        if (half_k == 0u) out_h[vi] = ro;
      }
    } else if (tid < d.dv) {
      device float *row = rec_mem + d.s_base + (vh * d.dv + tid) * d.dk;
      float vv = qkv_r[v_off + tid];
      float pred = 0.0f;
      for (uint ki = 0u; ki < d.dk; ++ki) pred = fma(row[ki], kn[ki], pred);
      pred *= dec;
      float dv_val = beta * (vv - pred);
      float ro = 0.0f;
      for (uint ki = 0u; ki < d.dk; ++ki) {
        float sv = fma(dv_val, kn[ki], row[ki] * dec);
        row[ki] = sv;
        ro = fma(sv, qn[ki], ro);
      }
      out_h[tid] = ro;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (tid < 128u) {
      float ov = (tid < d.dv) ? out_h[tid] : 0.0f;
      float os = simd_sum(ov * ov);
      if (lane == 0u) sg_sums[sg] = os;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (sg == 0u) {
      float tot = simd_sum((lane < 4u) ? sg_sums[lane] : 0.0f);
      if (lane == 0u) out_scale = rsqrt(tot / float(d.dv) + d.eps);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (tid < d.dv) {
      float ov = out_h[tid];
      float zv = z_mat[r * zc + vh * d.dv + tid];
      float sz = zv / (1.0f + exp(-zv));
      gated_out[r * zc + vh * d.dv + tid] = (ov * out_scale * gw) * sz;
    }
    // The next Q/K barrier precedes any reuse of out_h or out_scale.
  }

  if (!d.save_stride && fast_reg && vi < d.dv) {
    device float4 *dst4 = (device float4 *)(row_base + k_start);
    for (uint ki = 0u; ki < half_dk4; ++ki) {
      dst4[ki] = s_reg[ki];
    }
  }
}

// One SIMD group owns a value row. Preserve the verifier's FP32
// multiplication and fused multiply-add order for every accepted step.
kernel void gg_commit_delta(device float4 *state [[buffer(0)]],
                            device const float *updates [[buffer(1)]],
                            constant uint2 &shape [[buffer(2)]],
                            uint i [[thread_position_in_grid]]) {
  uint head = i / 4096, row = (i / 32) % 128, col = i % 32;
  float4 v = state[i];
  for (uint t = 0; t < shape.y; t++) {
    device const float *u = updates + (t * shape.x + head) * 260;
    float4 k = ((device const float4 *)u)[col];
    v = fma(float4(u[128 + row]), k, v * u[256]);
  }
  state[i] = v;
}

struct QkRopeBatchDesc {
  uint heads;
  uint kv_heads;
  uint head_dim;
  uint rotary_pairs;
  uint pos;
  uint m;
  uint full_layers;
  uint full_idx;
  uint kv_format;
  float eps;
};

kernel void quant_qk_rope_store_batch(
    device const float *proj [[buffer(0)]],
    device const float *qgain [[buffer(1)]],
    device const float *kgain [[buffer(2)]],
    device const float *cos_sin [[buffer(3)]],
    device float *q_rot [[buffer(4)]],
    constant KvSlabTable &pool [[buffer(5)]],
    device uint *blocks [[buffer(6)]],
    constant QkRopeBatchDesc &d [[buffer(7)]],
    uint2 tgid2 [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint tgid = tgid2.x;
  uint r = tgid2.y;
  if (r >= d.m) return;
  threadgroup float vals[256];
  threadgroup float sg_sums[4];
  uint hd = d.head_dim;
  uint q_out = d.heads * 2u * hd;
  uint kv_w = d.kv_heads * hd;
  bool is_q = tgid < d.heads;
  uint h = is_q ? tgid : (tgid - d.heads);
  device const float *src = is_q
      ? (proj + r * q_out + h * 2u * hd)
      : (proj + d.m * q_out + r * kv_w + h * hd);
  device const float *gn = is_q ? qgain : kgain;

  float sq = 0.0f;
  for (uint i = tid; i < hd; i += 128u) {
    float v = src[i];
    vals[i] = v;
    sq = fma(v, v, sq);
  }
  sq = simd_sum(sq);
  if (lane == 0u) sg_sums[sg] = sq;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float tot = simd_sum((lane < 4u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) sg_sums[0] = rsqrt(tot / float(hd) + d.eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float inv = sg_sums[0];
  for (uint i = tid; i < hd; i += 128u) {
    vals[i] = vals[i] * inv * gn[i];
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  uint pairs = d.rotary_pairs;
  device const float *co = cos_sin + r * 2u * pairs;
  device const float *si = co + pairs;
  if (is_q) {
    uint dst_off = (r * d.heads + h) * hd;
    for (uint i = tid; i < pairs; i += 128u) {
      float a = vals[i], b = vals[i + pairs];
      q_rot[dst_off + i] = a * co[i] - b * si[i];
      q_rot[dst_off + i + pairs] = b * co[i] + a * si[i];
    }
    for (uint i = 2u * pairs + tid; i < hd; i += 128u) {
      q_rot[dst_off + i] = vals[i];
    }
  } else {
    ulong n_elem = 32ul * kv_w;
    ulong bytes = d.kv_format == 2u ? n_elem + n_elem / 32ul :
                  n_elem * (d.kv_format == 1u ? 2ul : 4ul);
    device uchar *k_cache = kv_plane(pool, blocks[1u + ((d.pos + r) >> 5)],
                                     d.full_layers, d.full_idx, bytes);
    device uchar *v_cache = k_cache + bytes;
    ulong cache_off = ulong((d.pos + r) & 31u) * kv_w + ulong(h) * hd;
    device const float *v_src = proj + d.m * (q_out + kv_w) + r * kv_w + h * hd;
    for (uint start = 0; start < hd; start += 128u) {
      uint i = start + tid;
      float kv_val = i < hd ? vals[i] : 0.0f;
      if (i < pairs) {
        kv_val = vals[i] * co[i] - vals[i + pairs] * si[i];
      } else if (i < 2u * pairs) {
        uint p = i - pairs;
        kv_val = vals[i] * co[p] + vals[p] * si[p];
      }
      if (d.kv_format == 2u) {
        // Pad inactive lanes in the last group so all lanes reach the barriers.
        ulong idx = i < hd ? cache_off + i : n_elem;
        store_q8(k_cache, n_elem, idx, kv_val, sg_sums, lane, sg, (device atomic_uint *)blocks);
        store_q8(v_cache, n_elem, idx, i < hd ? v_src[i] : 0.0f, sg_sums, lane, sg, (device atomic_uint *)blocks);
      } else if (i >= hd) {
        continue;
      } else if (d.kv_format == 1u) {
        ((device ushort *)k_cache)[cache_off + i] = f32_to_bf16_u16(kv_val);
        ((device ushort *)v_cache)[cache_off + i] = f32_to_bf16_u16(v_src[i]);
      } else {
        ((device float *)k_cache)[cache_off + i] = kv_val;
        ((device float *)v_cache)[cache_off + i] = v_src[i];
      }
    }
  }
}

struct GqaBatchDesc {
  uint heads;
  uint kv_heads;
  uint head_dim;
  uint pos;
  uint m;
  uint full_layers;
  uint full_idx;
  uint kv_format;
  float scale;
  uint branch;
  uint sliding_window;
  uint gate_contiguous;
  uint branch_hi;
};

// FlashAttention-tiled batched GQA using hardware simdgroup_matrix (half8x8 -> fp32 acc):
// 1 threadgroup per (head, q_block of BQ=32 rows), 4 simdgroups (128 threads, 8 Q rows/sg).
// Streams K and V blocks of BK=32 tokens ONCE into threadgroup memory (32x KV bandwidth reduction).
kernel void quant_gqa_attend_batch(
    device const float *q_rot [[buffer(0)]],
    device const float *proj [[buffer(1)]],
    constant KvSlabTable &pool [[buffer(2)]],
    device const uint *blocks [[buffer(3)]],
    device float *attn_out [[buffer(4)]],
    constant GqaBatchDesc &d [[buffer(5)]],
    device half *staged [[buffer(6)]],
    uint2 tgid2 [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint h = tgid2.x;
  uint q0 = tgid2.y * 32u;
  if (h >= d.heads || q0 >= d.m) return;

  constexpr uint BQ = 32u;
  constexpr uint BK = 32u;
  constexpr uint QS = 260u;
  constexpr uint KVS = 132u;
  constexpr uint PS = 36u;
  threadgroup half Qs[BQ * QS];
  threadgroup half KVs[BK * KVS];
  threadgroup float S_buf[BQ * 32u];
  threadgroup half P_buf[BQ * PS];

  uint hd = d.head_dim;
  uint kv_w = d.kv_heads * hd;
  uint q_out = d.heads * 2u * hd;
  uint kvh = h / (d.heads / d.kv_heads);
  ulong layer_base = ulong(kvh) * hd;
  uint max_r = min(q0 + BQ, d.m);
  bool tree_mode = (d.branch_hi & 0x80000000u) != 0u;
  ushort anc[16];
  uchar rdepth[16];
  if (tree_mode) {
    ulong t64 = ulong(d.branch) | (ulong(d.branch_hi) << 32);
    anc[0] = 1u;
    rdepth[0] = 0u;
    uint lim = min(d.m, 16u);
    for (uint j = 1u; j < lim; ++j) {
      uint par = uint((t64 >> ((j - 1u) * 4u)) & 15ul);
      anc[j] = ushort(1u << j) | anc[par];
      rdepth[j] = rdepth[par] + 1u;
    }
  }
  uint max_t = d.pos + max_r;

  // Load Q[q0..q0+31, 0..hd-1] into Qs once.
  uint load_row0 = tid >> 5;
  uint load_col4 = (tid & 31u) << 2;
  for (uint d0 = 0u; d0 < hd; d0 += 128u) {
    uint dim = d0 + load_col4;
    for (uint pass = 0u; pass < 8u; ++pass) {
      uint qr = load_row0 + pass * 4u;
      uint r = q0 + qr;
      half4 qv = (r < d.m && dim < hd)
          ? half4(*((device const float4 *)(q_rot + (r * d.heads + h) * hd + dim)))
          : half4(0.0h);
      *((threadgroup half4 *)(Qs + qr * QS + dim)) = qv;
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  uint sg_q = sg * 8u;
  float m_val[8];
  float l_val[8];
  float o_reg[8][8];
  for (uint i = 0u; i < 8u; ++i) {
    m_val[i] = -1.0e30f;
    l_val[i] = 0.0f;
  }
  for (uint c = 0u; c < 8u; ++c)
    for (uint i = 0u; i < 8u; ++i)
      o_reg[c][i] = 0.0f;

  uint min_q_min = (d.sliding_window > 0u && d.pos + q0 + 1u > d.sliding_window)
                       ? (d.pos + q0 + 1u - d.sliding_window)
                       : 0u;
  uint start_t0 = (min_q_min >> 5) * BK;
  for (uint t0 = start_t0; t0 < max_t; t0 += BK) {
    ulong n_elem = 32ul * kv_w;
    ulong bytes = kv_attention_format == 2u ? n_elem + n_elem / 32ul :
                  n_elem * (kv_attention_format == 1u ? 2ul : 4ul);
    device uchar *k_cache = kv_plane(pool, blocks[1u + ((t0) >> 5)],
                                     d.full_layers, d.full_idx, bytes);
    device uchar *v_cache = k_cache + bytes;
    device const ushort *kc_bf = (device const ushort *)k_cache;
    device const ushort *vc_bf = (device const ushort *)v_cache;
    device const float *kc_f32 = (device const float *)k_cache;
    device const float *vc_f32 = (device const float *)v_cache;
    // 1. S = Q @ K^T (8x32 per simdgroup)
    simdgroup_float8x8 s_acc[4];
    for (uint j = 0u; j < 4u; ++j) s_acc[j] = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);

    for (uint d0 = 0u; d0 < hd; d0 += 128u) {
      uint dim = d0 + load_col4;
      for (uint pass = 0u; pass < 8u; ++pass) {
        uint bk = load_row0 + pass * 4u;
        uint t = t0 + bk;
        half4 kv = half4(0.0h);
        if (t < max_t && dim < hd) {
          ulong coff = layer_base + ulong(bk) * ulong(kv_w) + ulong(dim);
          if (kv_attention_format == 2u) {
            char4 raw = *((device const char4 *)(k_cache + coff));
            half scale = ((device const half *)(k_cache + n_elem))[coff >> 6];
            kv = half4(raw) * scale;
          } else if (kv_attention_format == 1u) {
            ushort4 raw = *((device const ushort4 *)(kc_bf + coff));
            kv = half4(bf16_u16_to_f32(raw.x), bf16_u16_to_f32(raw.y),
                       bf16_u16_to_f32(raw.z), bf16_u16_to_f32(raw.w));
          } else {
            kv = half4(*((device const float4 *)(kc_f32 + coff)));
          }
        }
        *((threadgroup half4 *)(KVs + bk * KVS + load_col4)) = kv;
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);

      for (uint ks = 0u; ks < 128u; ks += 8u) {
        simdgroup_half8x8 mq, mk0, mk1, mk2, mk3;
        simdgroup_load(mq, Qs + sg_q * QS + (d0 + ks), QS);
        simdgroup_load(mk0, KVs + 0u * KVS + ks, KVS, ulong2(0, 0), true);
        simdgroup_load(mk1, KVs + 8u * KVS + ks, KVS, ulong2(0, 0), true);
        simdgroup_load(mk2, KVs + 16u * KVS + ks, KVS, ulong2(0, 0), true);
        simdgroup_load(mk3, KVs + 24u * KVS + ks, KVS, ulong2(0, 0), true);
        simdgroup_multiply_accumulate(s_acc[0], mq, mk0, s_acc[0]);
        simdgroup_multiply_accumulate(s_acc[1], mq, mk1, s_acc[1]);
        simdgroup_multiply_accumulate(s_acc[2], mq, mk2, s_acc[2]);
        simdgroup_multiply_accumulate(s_acc[3], mq, mk3, s_acc[3]);
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    // 2. Online softmax per row (simdgroup-local)
    simdgroup_store(s_acc[0], S_buf + sg_q * 32u + 0u, 32u);
    simdgroup_store(s_acc[1], S_buf + sg_q * 32u + 8u, 32u);
    simdgroup_store(s_acc[2], S_buf + sg_q * 32u + 16u, 32u);
    simdgroup_store(s_acc[3], S_buf + sg_q * 32u + 24u, 32u);
    simdgroup_barrier(mem_flags::mem_threadgroup);

    float alpha[8];
    uint t_lane = t0 + lane;
    for (uint i = 0u; i < 8u; ++i) {
      uint r = q0 + sg_q + i;
      uint eff_pos = (tree_mode && r < 16u) ? (d.pos + uint(rdepth[r])) : (d.pos + r);
      bool valid;
      if (tree_mode) {
        uint q_min = (d.sliding_window > 0u && eff_pos + 1u > d.sliding_window)
                         ? (eff_pos + 1u - d.sliding_window)
                         : 0u;
        valid = (r < d.m) && (t_lane >= q_min) &&
                (t_lane < d.pos || (t_lane < d.pos + d.m && ((anc[r] >> (t_lane - d.pos)) & 1u) != 0u));
      } else {
        uint primary = d.m - popcount(d.branch);
        if (d.branch && r >= primary && r < d.m) {
          uint remaining = d.branch;
          for (uint j = primary; j < r; ++j) remaining &= remaining-1;
          uint sib_depth = ctz(remaining) / 4;
          eff_pos = d.pos + sib_depth;
          uint q_min = (d.sliding_window > 0u && eff_pos + 1u > d.sliding_window)
                           ? (eff_pos + 1u - d.sliding_window)
                           : 0u;
          valid = (t_lane >= q_min) && (t_lane < d.pos + sib_depth || t_lane == d.pos + r);
        } else {
          uint q_min = (d.sliding_window > 0u && eff_pos + 1u > d.sliding_window)
                           ? (eff_pos + 1u - d.sliding_window)
                           : 0u;
          valid = (r < d.m) && (t_lane >= q_min) && (t_lane <= d.pos + r);
        }
      }
      float sc = valid ? (S_buf[(sg_q + i) * 32u + lane] * d.scale) : -INFINITY;
      float rmax = simd_max(sc);
      float m_new = max(m_val[i], rmax);
      float a = exp(m_val[i] - m_new);
      float p = valid ? exp(sc - m_new) : 0.0f;
      float rsum = simd_sum(p);
      l_val[i] = fma(l_val[i], a, rsum);
      m_val[i] = m_new;
      alpha[i] = a;
      P_buf[(sg_q + i) * PS + lane] = half(p);
    }
    simdgroup_barrier(mem_flags::mem_threadgroup);

    // 3. O = alpha * O + P @ V
    uint d_chunk_base = 0u;
    for (uint d0 = 0u; d0 < hd; d0 += 128u, d_chunk_base += 4u) {
      uint dim = d0 + load_col4;
      for (uint pass = 0u; pass < 8u; ++pass) {
        uint bk = load_row0 + pass * 4u;
        uint t = t0 + bk;
        half4 vv = half4(0.0h);
        if (t < max_t && dim < hd) {
          ulong coff = layer_base + ulong(bk) * ulong(kv_w) + ulong(dim);
          if (kv_attention_format == 2u) {
            char4 raw = *((device const char4 *)(v_cache + coff));
            half scale = ((device const half *)(v_cache + n_elem))[coff >> 6];
            vv = half4(raw) * scale;
          } else if (kv_attention_format == 1u) {
            ushort4 raw = *((device const ushort4 *)(vc_bf + coff));
            vv = half4(bf16_u16_to_f32(raw.x), bf16_u16_to_f32(raw.y),
                       bf16_u16_to_f32(raw.z), bf16_u16_to_f32(raw.w));
          } else {
            vv = half4(*((device const float4 *)(vc_f32 + coff)));
          }
        }
        *((threadgroup half4 *)(KVs + bk * KVS + load_col4)) = vv;
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);

      for (uint c = 0u; c < 4u; ++c) {
        uint dc = c * 32u;
        if (d0 + dc >= hd) break;
        simdgroup_float8x8 pv[4];
        for (uint j = 0u; j < 4u; ++j) pv[j] = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);
        for (uint ks = 0u; ks < BK; ks += 8u) {
          simdgroup_half8x8 mp, mv0, mv1, mv2, mv3;
          simdgroup_load(mp, P_buf + sg_q * PS + ks, PS);
          simdgroup_load(mv0, KVs + ks * KVS + dc + 0u, KVS);
          simdgroup_load(mv1, KVs + ks * KVS + dc + 8u, KVS);
          simdgroup_load(mv2, KVs + ks * KVS + dc + 16u, KVS);
          simdgroup_load(mv3, KVs + ks * KVS + dc + 24u, KVS);
          simdgroup_multiply_accumulate(pv[0], mp, mv0, pv[0]);
          simdgroup_multiply_accumulate(pv[1], mp, mv1, pv[1]);
          simdgroup_multiply_accumulate(pv[2], mp, mv2, pv[2]);
          simdgroup_multiply_accumulate(pv[3], mp, mv3, pv[3]);
        }
        simdgroup_store(pv[0], S_buf + sg_q * 32u + 0u, 32u);
        simdgroup_store(pv[1], S_buf + sg_q * 32u + 8u, 32u);
        simdgroup_store(pv[2], S_buf + sg_q * 32u + 16u, 32u);
        simdgroup_store(pv[3], S_buf + sg_q * 32u + 24u, 32u);
        simdgroup_barrier(mem_flags::mem_threadgroup);
        uint chunk_idx = d_chunk_base + c;
        for (uint i = 0u; i < 8u; ++i) {
          o_reg[chunk_idx][i] = fma(o_reg[chunk_idx][i], alpha[i], S_buf[(sg_q + i) * 32u + lane]);
        }
        simdgroup_barrier(mem_flags::mem_threadgroup);
      }
      threadgroup_barrier(mem_flags::mem_threadgroup);
    }
  }

  // Final normalize + output sigmoid gate
  uint n_chunks = (hd + 31u) >> 5;
  for (uint i = 0u; i < 8u; ++i) {
    uint r = q0 + sg_q + i;
    if (r >= d.m) break;
    float inv_l = 1.0f / l_val[i];
    uint out_base = (r * d.heads + h) * hd;
    uint g_base = (d.gate_contiguous & 1u) ? ((r * d.heads + h) * hd) : (r * q_out + (h * 2u + 1u) * hd);
    for (uint c = 0u; c < n_chunks; ++c) {
      uint dim = c * 32u + lane;
      if (dim < hd) {
        float g = proj[g_base + dim];
        float out_v = (o_reg[c][i] * inv_l) * (1.0f / (1.0f + exp(-g)));
        attn_out[out_base + dim] = out_v;
        if (d.gate_contiguous & 2u) staged[out_base + dim] = half(out_v);
      }
    }
  }
}

// Compact 16x128 BF16 GQA attention for verify (count<=16, head_dim==128).
// Uses 15.8 KB TG memory (2x occupancy) and 64 threads (2 simdgroups, zero idle SGs).
kernel void quant_gqa_attend_batch_bf16_16x128(
    device const float *q_rot [[buffer(0)]],
    device const float *proj [[buffer(1)]],
    constant KvSlabTable &pool [[buffer(2)]],
    device const uint *blocks [[buffer(3)]],
    device float *attn_out [[buffer(4)]],
    constant GqaBatchDesc &d [[buffer(5)]],
    device half *staged [[buffer(6)]],
    uint2 tgid2 [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint h = tgid2.x;
  if (h >= d.heads || d.m == 0u) return;

  constexpr uint BQ = 16u;
  constexpr uint BK = 32u;
  constexpr uint QS = 132u;
  constexpr uint KVS = 132u;
  constexpr uint PS = 36u;
  threadgroup half Qs[BQ * QS];
  threadgroup half KVs[BK * KVS];
  threadgroup float S_buf[BQ * 32u];
  threadgroup half P_buf[BQ * PS];

  uint kv_w = d.kv_heads * 128u;
  uint kvh = h / (d.heads / d.kv_heads);
  ulong layer_base = ulong(kvh) * 128u;
  bool tree_mode = (d.branch_hi & 0x80000000u) != 0u;
  ushort anc[16];
  uchar rdepth[16];
  if (tree_mode) {
    ulong t64 = ulong(d.branch) | (ulong(d.branch_hi) << 32);
    anc[0] = 1u;
    rdepth[0] = 0u;
    uint lim = min(d.m, 16u);
    for (uint j = 1u; j < lim; ++j) {
      uint par = uint((t64 >> ((j - 1u) * 4u)) & 15ul);
      anc[j] = ushort(1u << j) | anc[par];
      rdepth[j] = rdepth[par] + 1u;
    }
  }
  uint max_t = d.pos + d.m;

  // Load Q[0..15, 0..127] into Qs (64 threads = 2 SGs, 32 lanes x 4 elems = 128).
  uint load_col4 = lane << 2;
  for (uint pass = 0u; pass < 8u; ++pass) {
    uint r = sg + pass * 2u;
    half4 qv = half4(0.0h);
    if (r < d.m) {
      ulong qoff = (ulong(r) * d.heads + h) * 128u + load_col4;
      qv = half4(*(device const float4 *)(q_rot + qoff));
    }
    *((threadgroup half4 *)(Qs + r * QS + load_col4)) = qv;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  uint sg_q = sg * 8u;
  float m_val[8];
  float l_val[8];
  float o_reg[4][8];
  for (uint i = 0u; i < 8u; ++i) {
    m_val[i] = -INFINITY;
    l_val[i] = 0.0f;
    for (uint c = 0u; c < 4u; ++c) o_reg[c][i] = 0.0f;
  }

  uint t_start = (d.sliding_window > 0u && d.pos + 1u > d.sliding_window)
                     ? ((d.pos + 1u - d.sliding_window) & ~31u)
                     : 0u;

  for (uint t0 = t_start; t0 < max_t; t0 += BK) {
    ulong bytes = 32ul * kv_w * 2ul;
    device uchar *k_cache = kv_plane(pool, blocks[1u + (t0 >> 5)],
                                     d.full_layers, d.full_idx, bytes);
    device const ushort *k_blk = (device const ushort *)k_cache;
    device const ushort *v_blk = (device const ushort *)(k_cache + bytes);
    // Load K[t0..t0+31, 0..127] into KVs (64 threads: 16 passes x 2 rows).
    for (uint pass = 0u; pass < 16u; ++pass) {
      uint bk = sg + pass * 2u;
      uint t = t0 + bk;
      half4 kv = half4(0.0h);
      if (t < max_t) {
        ulong koff = ulong(bk) * kv_w + layer_base + load_col4;
        kv = half4(as_type<float4>(uint4(*(device const ushort4 *)(k_blk + koff)) << 16u));
      }
      *((threadgroup half4 *)(KVs + bk * KVS + load_col4)) = kv;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    simdgroup_float8x8 s_acc[4];
    for (uint c = 0u; c < 4u; ++c) s_acc[c] = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);
    for (uint ks = 0u; ks < 128u; ks += 8u) {
      simdgroup_half8x8 mq, mk0, mk1, mk2, mk3;
      simdgroup_load(mq, Qs + sg_q * QS + ks, QS);
      simdgroup_load(mk0, KVs + 0u * KVS + ks, KVS, ulong2(0, 0), true);
      simdgroup_load(mk1, KVs + 8u * KVS + ks, KVS, ulong2(0, 0), true);
      simdgroup_load(mk2, KVs + 16u * KVS + ks, KVS, ulong2(0, 0), true);
      simdgroup_load(mk3, KVs + 24u * KVS + ks, KVS, ulong2(0, 0), true);
      simdgroup_multiply_accumulate(s_acc[0], mq, mk0, s_acc[0]);
      simdgroup_multiply_accumulate(s_acc[1], mq, mk1, s_acc[1]);
      simdgroup_multiply_accumulate(s_acc[2], mq, mk2, s_acc[2]);
      simdgroup_multiply_accumulate(s_acc[3], mq, mk3, s_acc[3]);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    simdgroup_store(s_acc[0], S_buf + sg_q * 32u + 0u, 32u);
    simdgroup_store(s_acc[1], S_buf + sg_q * 32u + 8u, 32u);
    simdgroup_store(s_acc[2], S_buf + sg_q * 32u + 16u, 32u);
    simdgroup_store(s_acc[3], S_buf + sg_q * 32u + 24u, 32u);
    simdgroup_barrier(mem_flags::mem_threadgroup);

    float alpha[8];
    uint t_lane = t0 + lane;
    for (uint i = 0u; i < 8u; ++i) {
      uint r = sg_q + i;
      uint eff_pos = (tree_mode && r < 16u) ? (d.pos + uint(rdepth[r])) : (d.pos + r);
      bool valid;
      if (tree_mode) {
        uint q_min = (d.sliding_window > 0u && eff_pos + 1u > d.sliding_window)
                         ? (eff_pos + 1u - d.sliding_window)
                         : 0u;
        valid = (r < d.m) && (t_lane >= q_min) &&
                (t_lane < d.pos || (t_lane < d.pos + d.m && ((anc[r] >> (t_lane - d.pos)) & 1u) != 0u));
      } else {
        uint primary = d.m - popcount(d.branch);
        if (d.branch && r >= primary && r < d.m) {
          uint remaining = d.branch;
          for (uint j = primary; j < r; ++j) remaining &= remaining - 1;
          uint sib_depth = ctz(remaining) / 4;
          eff_pos = d.pos + sib_depth;
          uint q_min = (d.sliding_window > 0u && eff_pos + 1u > d.sliding_window)
                           ? (eff_pos + 1u - d.sliding_window)
                           : 0u;
          valid = (t_lane >= q_min) && (t_lane < d.pos + sib_depth || t_lane == d.pos + r);
        } else {
          uint q_min = (d.sliding_window > 0u && eff_pos + 1u > d.sliding_window)
                           ? (eff_pos + 1u - d.sliding_window)
                           : 0u;
          valid = (r < d.m) && (t_lane >= q_min) && (t_lane <= d.pos + r);
        }
      }
      float sc = valid ? (S_buf[(sg_q + i) * 32u + lane] * d.scale) : -INFINITY;
      float rmax = simd_max(sc);
      float a = 1.0f;
      float p = 0.0f;
      if (rmax > -INFINITY) {
        float m_new = max(m_val[i], rmax);
        a = (m_val[i] > -INFINITY) ? exp(m_val[i] - m_new) : 0.0f;
        p = valid ? exp(sc - m_new) : 0.0f;
        float rsum = simd_sum(p);
        l_val[i] = fma(l_val[i], a, rsum);
        m_val[i] = m_new;
      }
      alpha[i] = a;
      P_buf[(sg_q + i) * PS + lane] = half(p);
    }
    simdgroup_barrier(mem_flags::mem_threadgroup);

    // Load V[t0..t0+31, 0..127] into KVs
    for (uint pass = 0u; pass < 16u; ++pass) {
      uint bk = sg + pass * 2u;
      uint t = t0 + bk;
      half4 vv = half4(0.0h);
      if (t < max_t) {
        ulong voff = ulong(bk) * kv_w + layer_base + load_col4;
        vv = half4(as_type<float4>(uint4(*(device const ushort4 *)(v_blk + voff)) << 16u));
      }
      *((threadgroup half4 *)(KVs + bk * KVS + load_col4)) = vv;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    for (uint c = 0u; c < 4u; ++c) {
      uint col = c * 32u;
      simdgroup_float8x8 pv[4];
      for (uint k = 0u; k < 4u; ++k) pv[k] = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);
      for (uint ks = 0u; ks < 32u; ks += 8u) {
        simdgroup_half8x8 mp, mv0, mv1, mv2, mv3;
        simdgroup_load(mp, P_buf + sg_q * PS + ks, PS);
        simdgroup_load(mv0, KVs + ks * KVS + col + 0u, KVS);
        simdgroup_load(mv1, KVs + ks * KVS + col + 8u, KVS);
        simdgroup_load(mv2, KVs + ks * KVS + col + 16u, KVS);
        simdgroup_load(mv3, KVs + ks * KVS + col + 24u, KVS);
        simdgroup_multiply_accumulate(pv[0], mp, mv0, pv[0]);
        simdgroup_multiply_accumulate(pv[1], mp, mv1, pv[1]);
        simdgroup_multiply_accumulate(pv[2], mp, mv2, pv[2]);
        simdgroup_multiply_accumulate(pv[3], mp, mv3, pv[3]);
      }
      simdgroup_store(pv[0], S_buf + sg_q * 32u + 0u, 32u);
      simdgroup_store(pv[1], S_buf + sg_q * 32u + 8u, 32u);
      simdgroup_store(pv[2], S_buf + sg_q * 32u + 16u, 32u);
      simdgroup_store(pv[3], S_buf + sg_q * 32u + 24u, 32u);
      simdgroup_barrier(mem_flags::mem_threadgroup);
      for (uint i = 0u; i < 8u; ++i) {
        o_reg[c][i] = fma(o_reg[c][i], alpha[i], S_buf[(sg_q + i) * 32u + lane]);
      }
      simdgroup_barrier(mem_flags::mem_threadgroup);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }

  for (uint i = 0u; i < 8u; ++i) {
    uint r = sg_q + i;
    if (r >= d.m) break;
    float inv_l = 1.0f / l_val[i];
    uint out_base = (r * d.heads + h) * 128u;
    for (uint c = 0u; c < 4u; ++c) {
      uint dim = c * 32u + lane;
      float g = proj[out_base + dim];
      float out_v = (o_reg[c][i] * inv_l) * (1.0f / (1.0f + exp(-g)));
      attn_out[out_base + dim] = out_v;
      if (d.gate_contiguous & 2u) staged[out_base + dim] = half(out_v);
    }
  }
}

kernel void gg_capture(device const float *x [[buffer(0)]],
                       device float *features [[buffer(1)]],
                       constant uint2 &meta [[buffer(2)]],
                       uint2 gid [[thread_position_in_grid]]) {
  uint slot = meta.x;
  uint width = meta.y;
  if (gid.x >= width) return;
  features[(gid.y * 5u + slot) * width + gid.x] = x[gid.y * width + gid.x];
}

kernel void gg_verify_argmax(device const float *scores [[buffer(0)]],
                             device uint *out_ids [[buffer(1)]],
                             constant uint2 &meta [[buffer(2)]],
                             uint row [[threadgroup_position_in_grid]],
                             uint tid [[thread_index_in_threadgroup]],
                             uint lane [[thread_index_in_simdgroup]],
                             uint sg [[simdgroup_index_in_threadgroup]]) {
  uint vocab = meta.x;
  uint search = meta.y;
  device const float *r = scores + ulong(row) * ulong(vocab);
  float best = -INFINITY;
  uint best_id = 0u;
  for (uint i = tid; i < search; i += 256u) {
    float v = r[i];
    if (v > best) {
      best = v;
      best_id = i;
    }
  }
  float sg_best = simd_max(best);
  uint sg_id = simd_min(best == sg_best ? best_id : 0xFFFFFFFFu);
  threadgroup float sm_v[8];
  threadgroup uint sm_i[8];
  if (lane == 0u) {
    sm_v[sg] = sg_best;
    sm_i[sg] = sg_id;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float v = lane < 8u ? sm_v[lane] : -INFINITY;
    uint id = lane < 8u ? sm_i[lane] : 0xFFFFFFFFu;
    float peak = simd_max(v);
    uint win = simd_min(v == peak ? id : 0xFFFFFFFFu);
    if (lane == 0u) out_ids[row] = win;
  }
}

// ---- Muse Glimmer 1.5 kernels ----

struct PostNormResDesc {
  uint width;
  float eps;
};

kernel void quant_post_norm_residual_add(
    device float *x [[buffer(0)]],
    device const float *upd [[buffer(1)]],
    device const float *gain [[buffer(2)]],
    constant PostNormResDesc &d [[buffer(3)]],
    uint row [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float sg_sums[8];
  ulong base = ulong(row) * d.width;
  float sq = 0.0f;
  for (uint i = tid; i < d.width; i += 256u) {
    float v = upd[base + i];
    sq = fma(v, v, sq);
  }
  sq = simd_sum(sq);
  if (lane == 0u) sg_sums[sg] = sq;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float tot = simd_sum((lane < 8u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) sg_sums[0] = rsqrt(tot / float(d.width) + d.eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float inv = sg_sums[0];
  for (uint i = tid; i < d.width; i += 256u) {
    x[base + i] = fma(upd[base + i] * inv, gain[i], x[base + i]);
  }
}

struct PostNormStageDesc {
  uint width;
  float post_eps;
  float next_eps;
};

kernel void quant_post_norm_res_rmsnorm_stage(
    device float *x [[buffer(0)]],
    device const float *upd [[buffer(1)]],
    device const float *post_gain [[buffer(2)]],
    device const float *next_gain [[buffer(3)]],
    device float *norm_out [[buffer(4)]],
    device half *staged [[buffer(5)]],
    constant PostNormStageDesc &d [[buffer(6)]],
    uint row [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  threadgroup float sg_sums[8];
  ulong base = ulong(row) * d.width;
  float sq = 0.0f;
  for (uint i = tid; i < d.width; i += 256u) {
    float v = upd[base + i];
    sq = fma(v, v, sq);
  }
  sq = simd_sum(sq);
  if (lane == 0u) sg_sums[sg] = sq;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float tot = simd_sum((lane < 8u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) sg_sums[0] = rsqrt(tot / float(d.width) + d.post_eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float inv_post = sg_sums[0];
  float sqx = 0.0f;
  for (uint i = tid; i < d.width; i += 256u) {
    float xv = fma(upd[base + i] * inv_post, post_gain[i], x[base + i]);
    x[base + i] = xv;
    sqx = fma(xv, xv, sqx);
  }
  sqx = simd_sum(sqx);
  if (lane == 0u) sg_sums[sg] = sqx;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float tot = simd_sum((lane < 8u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) sg_sums[0] = rsqrt(tot / float(d.width) + d.next_eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float inv_next = sg_sums[0];
  for (uint i = tid; i < d.width; i += 256u) {
    float nv = x[base + i] * inv_next * next_gain[i];
    norm_out[base + i] = nv;
    staged[base + i] = half(nv);
  }
}

struct LogitCapDesc {
  uint vocab;
  float scale;
  float softcap;
};

kernel void quant_logit_scale_softcap(
    device float *logits [[buffer(0)]],
    constant LogitCapDesc &d [[buffer(1)]],
    uint gid [[thread_position_in_grid]]) {
  if (gid >= d.vocab) return;
  float v = logits[gid] * d.scale;
  if (d.softcap > 0.0f) {
    v = d.softcap * tanh(v / d.softcap);
  }
  logits[gid] = v;
}

struct QkRopeGlimmerDesc {
  uint heads;
  uint kv_heads;
  uint head_dim;
  uint rotary_pairs;
  uint pos;
  uint m;
  uint full_layers;
  uint full_idx;
  uint kv_format;
  uint use_rope;
  float eps;
};

kernel void quant_qk_rope_store_glimmer(
    device const float *proj [[buffer(0)]],
    device const float *qgain [[buffer(1)]],
    device const float *kgain [[buffer(2)]],
    device const float *cos_sin [[buffer(3)]],
    device float *q_rot [[buffer(4)]],
    constant KvSlabTable &pool [[buffer(5)]],
    device const uint *blocks [[buffer(6)]],
    constant QkRopeGlimmerDesc &d [[buffer(7)]],
    uint2 tgid2 [[threadgroup_position_in_grid]],
    uint tid [[thread_index_in_threadgroup]],
    uint lane [[thread_index_in_simdgroup]],
    uint sg [[simdgroup_index_in_threadgroup]]) {
  uint tgid = tgid2.x;
  uint r = tgid2.y;
  if (tgid >= d.heads + d.kv_heads || r >= d.m) return;
  threadgroup float vals[256];
  threadgroup float sg_sums[4];
  uint hd = d.head_dim;
  uint q_w = d.heads * hd;
  uint kv_w = d.kv_heads * hd;
  bool is_q = tgid < d.heads;
  uint h = is_q ? tgid : (tgid - d.heads);
  device const float *src = is_q
      ? (proj + r * q_w + h * hd)
      : (proj + d.m * q_w + r * kv_w + h * hd);
  device const float *gn = is_q ? qgain : kgain;

  float sq = 0.0f;
  for (uint i = tid; i < hd; i += 128u) {
    float v = src[i];
    vals[i] = v;
    sq = fma(v, v, sq);
  }
  sq = simd_sum(sq);
  if (lane == 0u) sg_sums[sg] = sq;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (sg == 0u) {
    float tot = simd_sum((lane < 4u) ? sg_sums[lane] : 0.0f);
    if (lane == 0u) sg_sums[0] = rsqrt(tot / float(hd) + d.eps);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  float inv = sg_sums[0];
  for (uint i = tid; i < hd; i += 128u) {
    vals[i] = vals[i] * inv * gn[i];
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  uint pairs = d.rotary_pairs;
  device const float *co = cos_sin + r * 2u * pairs;
  device const float *si = co + pairs;
  if (is_q) {
    uint dst_off = (r * d.heads + h) * hd;
    if (d.use_rope != 0u) {
      for (uint p = tid; p < pairs; p += 128u) {
        float a = vals[p * 2u];
        float b = vals[p * 2u + 1u];
        q_rot[dst_off + p * 2u] = a * co[p] - b * si[p];
        q_rot[dst_off + p * 2u + 1u] = b * co[p] + a * si[p];
      }
      for (uint i = 2u * pairs + tid; i < hd; i += 128u) {
        q_rot[dst_off + i] = vals[i];
      }
    } else {
      for (uint i = tid; i < hd; i += 128u) {
        q_rot[dst_off + i] = vals[i];
      }
    }
  } else {
    ulong n_elem = 32ul * kv_w;
    ulong bytes = d.kv_format == 2u ? n_elem + n_elem / 32ul :
                  n_elem * (d.kv_format == 1u ? 2ul : 4ul);
    device uchar *k_cache = kv_plane(pool, blocks[1u + ((d.pos + r) >> 5)],
                                     d.full_layers, d.full_idx, bytes);
    device uchar *v_cache = k_cache + bytes;
    ulong cache_off = ulong((d.pos + r) & 31u) * kv_w + ulong(h) * hd;
    device const float *v_src = proj + d.m * (q_w + kv_w) + r * kv_w + h * hd;
    for (uint start = 0; start < hd; start += 128u) {
      uint i = start + tid;
      float kv_val = i < hd ? vals[i] : 0.0f;
      if (d.use_rope != 0u && i < 2u * pairs) {
        uint p = i >> 1;
        float a = vals[p * 2u];
        float b = vals[p * 2u + 1u];
        kv_val = ((i & 1u) == 0u) ? (a * co[p] - b * si[p]) : (b * co[p] + a * si[p]);
      }
      if (d.kv_format == 2u) {
        ulong idx = i < hd ? cache_off + i : n_elem;
        store_q8(k_cache, n_elem, idx, kv_val, sg_sums, lane, sg, (device atomic_uint *)blocks);
        store_q8(v_cache, n_elem, idx, i < hd ? v_src[i] : 0.0f, sg_sums, lane, sg, (device atomic_uint *)blocks);
      } else if (i >= hd) {
        continue;
      } else if (d.kv_format == 1u) {
        ((device ushort *)k_cache)[cache_off + i] = f32_to_bf16_u16(kv_val);
        ((device ushort *)v_cache)[cache_off + i] = f32_to_bf16_u16(v_src[i]);
      } else {
        ((device float *)k_cache)[cache_off + i] = kv_val;
        ((device float *)v_cache)[cache_off + i] = v_src[i];
      }
    }
  }
}

// Fast 1-simdgroup (32-thread), zero-TG-memory, zero-barrier QK-RMSNorm + RoPE + BF16 KV store
// specialized for head_dim == 128, rotary_pairs <= 64, kv_format == 1 (BF16).
kernel void quant_qk_rope_store_glimmer_128_bf16(
    device const float *proj [[buffer(0)]],
    device const float *qgain [[buffer(1)]],
    device const float *kgain [[buffer(2)]],
    device const float *cos_sin [[buffer(3)]],
    device float *q_rot [[buffer(4)]],
    constant KvSlabTable &pool [[buffer(5)]],
    device const uint *blocks [[buffer(6)]],
    constant QkRopeGlimmerDesc &d [[buffer(7)]],
    uint2 tgid2 [[threadgroup_position_in_grid]],
    uint lane [[thread_index_in_simdgroup]]) {
  uint tgid = tgid2.x;
  uint r = tgid2.y;
  if (tgid >= d.heads + d.kv_heads || r >= d.m) return;
  constexpr uint hd = 128u;
  uint q_w = d.heads * hd;
  uint kv_w = d.kv_heads * hd;
  bool is_q = tgid < d.heads;
  uint h = is_q ? tgid : (tgid - d.heads);
  device const float *src = is_q
      ? (proj + r * q_w + h * hd)
      : (proj + d.m * q_w + r * kv_w + h * hd);
  device const float *gn = is_q ? qgain : kgain;

  uint i0 = lane * 2u;
  uint i1 = 64u + lane * 2u;
  float2 v0 = *(device const float2 *)(src + i0);
  float2 v1 = *(device const float2 *)(src + i1);
  float sq = fma(v0.x, v0.x, fma(v0.y, v0.y, fma(v1.x, v1.x, v1.y * v1.y)));
  float inv = rsqrt(simd_sum(sq) * (1.0f / 128.0f) + d.eps);

  float2 g0 = *(device const float2 *)(gn + i0);
  float2 g1 = *(device const float2 *)(gn + i1);
  v0 *= inv * g0;
  v1 *= inv * g1;

  if (d.use_rope != 0u) {
    uint pairs = d.rotary_pairs;
    device const float *co = cos_sin + r * 2u * pairs;
    device const float *si = co + pairs;
    if (lane < pairs) {
      float c0 = co[lane], s0 = si[lane];
      v0 = float2(v0.x * c0 - v0.y * s0, v0.y * c0 + v0.x * s0);
    }
    if (lane + 32u < pairs) {
      float c1 = co[lane + 32u], s1 = si[lane + 32u];
      v1 = float2(v1.x * c1 - v1.y * s1, v1.y * c1 + v1.x * s1);
    }
  }

  if (is_q) {
    uint dst_off = (r * d.heads + h) * hd;
    *(device float2 *)(q_rot + dst_off + i0) = v0;
    *(device float2 *)(q_rot + dst_off + i1) = v1;
  } else {
    ulong n_elem = 32ul * kv_w;
    ulong bytes = n_elem * 2ul;
    device ushort *k_cache = (device ushort *)kv_plane(
        pool, blocks[1u + ((d.pos + r) >> 5)], d.full_layers, d.full_idx, bytes);
    device ushort *v_cache = k_cache + n_elem;
    ulong cache_off = ulong((d.pos + r) & 31u) * kv_w + ulong(h) * hd;
    device const float *v_src = proj + d.m * (q_w + kv_w) + r * kv_w + h * hd;
    float2 vs0 = *(device const float2 *)(v_src + i0);
    float2 vs1 = *(device const float2 *)(v_src + i1);
    *(device ushort2 *)(k_cache + cache_off + i0) = ushort2(f32_to_bf16_u16(v0.x), f32_to_bf16_u16(v0.y));
    *(device ushort2 *)(k_cache + cache_off + i1) = ushort2(f32_to_bf16_u16(v1.x), f32_to_bf16_u16(v1.y));
    *(device ushort2 *)(v_cache + cache_off + i0) = ushort2(f32_to_bf16_u16(vs0.x), f32_to_bf16_u16(vs0.y));
    *(device ushort2 *)(v_cache + cache_off + i1) = ushort2(f32_to_bf16_u16(vs1.x), f32_to_bf16_u16(vs1.y));
  }
}
