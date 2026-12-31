// The NEON operations the kernels use, written with Clang vectors. They compile
// for whichever instruction set the calling function targets, and every fused
// operation rounds once even where the processor has no such instruction.
#include <math.h>
#include <stdint.h>
#include <string.h>

typedef float float32x4_t __attribute__((ext_vector_type(4)));
typedef int32_t int32x4_t __attribute__((ext_vector_type(4)));
typedef uint32_t uint32x4_t __attribute__((ext_vector_type(4)));
typedef int16_t int16x4_t __attribute__((ext_vector_type(4)));
typedef uint16_t uint16x4_t __attribute__((ext_vector_type(4)));
typedef uint16_t uint16x8_t __attribute__((ext_vector_type(8)));
typedef uint8_t uint8x8_t __attribute__((ext_vector_type(8)));
typedef uint8_t uint8x16_t __attribute__((ext_vector_type(16)));
typedef _Float16 float16x4_t __attribute__((ext_vector_type(4)));
typedef float float32x2_t __attribute__((ext_vector_type(2)));
struct float32x4x2_t {
  float32x4_t val[2];
};

// Macros take the target of the function that uses them.
#define TF_BITS(T, x) __builtin_bit_cast(T, x)
#define vdupq_n_f32(x) (float32x4_t(float(x)))
#define vdupq_n_s32(x) (int32x4_t(int32_t(x)))
#define vdup_n_u16(x) (uint16x4_t(uint16_t(x)))
#define vfmaq_f32(a, b, c) __builtin_elementwise_fma(b, c, a)
#define vfmaq_n_f32(a, b, c) __builtin_elementwise_fma(b, vdupq_n_f32(c), a)
#define vfmaq_laneq_f32(a, b, c, i) \
  __builtin_elementwise_fma(b, vdupq_n_f32((c)[i]), a)
#define vaddq_f32(a, b) ((a) + (b))
#define vaddq_s32(a, b) ((a) + (b))
#define vmulq_n_f32(a, x) ((a) * vdupq_n_f32(x))
#define vnegq_f32(a) (-(a))
#define vabsq_f32(a) TF_BITS(float32x4_t, TF_BITS(int32x4_t, a) & 0x7fffffff)
#define vcltzq_f32(a) TF_BITS(uint32x4_t, (a) < vdupq_n_f32(0))
#define vcltq_f32(a, b) TF_BITS(uint32x4_t, (a) < (b))
#define vcgtq_f32(a, b) TF_BITS(uint32x4_t, (a) > (b))
#define vceqq_f32(a, b) TF_BITS(uint32x4_t, (a) == (b))
#define vceq_u16(a, b) TF_BITS(uint16x4_t, (a) == (b))
#define vand_u16(a, b) ((a) & (b))
#define vorr_u16(a, b) ((a) | (b))
#define vbsl_u16(m, a, b) (((m) & (a)) | (~(m) & (b)))
#define vshl_n_u16(a, n) ((a) << vdup_n_u16(n))
#define vshlq_n_s32(a, n) ((a) << vdupq_n_s32(n))
#define vshll_n_u16(a, n) \
  (__builtin_convertvector(a, uint32x4_t) << uint32x4_t(uint32_t(n)))
#define vreinterpretq_f32_u32(a) TF_BITS(float32x4_t, a)
#define vreinterpretq_f32_s32(a) TF_BITS(float32x4_t, a)
#define vreinterpret_f16_u16(a) TF_BITS(float16x4_t, a)
#define vcvt_f32_f16(a) __builtin_convertvector(a, float32x4_t)
// The operand is in range, where C and NEON both truncate toward zero.
#define vcvtq_s32_f32(a) __builtin_convertvector(a, int32x4_t)
#define vcvtq_f32_s32(a) __builtin_convertvector(a, float32x4_t)
#define vrshrq_n_s32(a, n) (((a) + vdupq_n_s32(1 << ((n)-1))) >> vdupq_n_s32(n))
#define vmovl_u8(a) __builtin_convertvector(a, uint16x8_t)
#define vget_low_u8(a) ((a).lo)
#define vmovl_high_u8(a) __builtin_convertvector((a).hi, uint16x8_t)
#define vget_low_u16(a) ((a).lo)
#define vget_high_u16(a) ((a).hi)
#define vget_low_f32(a) ((a).lo)
#define vget_high_f32(a) ((a).hi)
#define vdup_n_u32(x) (uint32_t(x))
#define vreinterpret_u8_u32(x) \
  TF_BITS(uint8x8_t, uint64_t(x) | uint64_t(x) << 32)

#define TF_INLINE __attribute__((always_inline)) static inline

TF_INLINE float32x4_t vld1q_f32(const float *p) {
  float32x4_t v;
  memcpy(&v, p, sizeof v);
  return v;
}
TF_INLINE uint8x16_t vld1q_u8(const uint8_t *p) {
  uint8x16_t v;
  memcpy(&v, p, sizeof v);
  return v;
}
TF_INLINE void vst1q_f32(float *p, float32x4_t v) { memcpy(p, &v, sizeof v); }
TF_INLINE float32x4_t vbslq_f32(uint32x4_t m, float32x4_t a, float32x4_t b) {
  return TF_BITS(float32x4_t, (m & TF_BITS(uint32x4_t, a)) |
                                  (~m & TF_BITS(uint32x4_t, b)));
}
// NEON returns NaN when either lane is NaN.
TF_INLINE float32x4_t vmaxq_f32(float32x4_t a, float32x4_t b) {
  float32x4_t larger = vbslq_f32(vcgtq_f32(a, b), a, b);
  return vbslq_f32(vceqq_f32(a, a), larger, a);
}
TF_INLINE float vmaxvq_f32(float32x4_t a) {
  float32x4_t pair = vmaxq_f32(a, a.zwxy);
  return vmaxq_f32(pair, pair.yxwz).x;
}
TF_INLINE float32x4_t vcombine_f32(float32x2_t a, float32x2_t b) {
  return __builtin_shufflevector(a, b, 0, 1, 2, 3);
}
TF_INLINE float32x4x2_t vtrnq_f32(float32x4_t a, float32x4_t b) {
  return {{__builtin_shufflevector(a, b, 0, 4, 2, 6),
           __builtin_shufflevector(a, b, 1, 5, 3, 7)}};
}
// A negative count shifts right.
TF_INLINE uint16x4_t vshl_u16(uint16x4_t a, int16x4_t n) {
  uint16x4_t out;
  for (int i = 0; i < 4; ++i)
    out[i] = n[i] < 0 ? a[i] >> -n[i] : a[i] << n[i];
  return out;
}
