// Compiles the kernels for each instruction set and picks one at run time.
// arm64 has one set: NEON is always present, and SME2 is a separate backend.
#if !defined(__x86_64__)
#include "tensor-kernel-set.h"
#else
namespace tf_sse2 {
#include "tensor-kernel-set.h"
}
#pragma clang attribute push(__attribute__((target("avx2,fma,f16c"))), \
                             apply_to = function)
namespace tf_avx2 {
#define TF_LANES 8
#include "tensor-kernel-set.h"
}
#pragma clang attribute pop
#pragma clang attribute push( \
    __attribute__((target("avx2,fma,f16c,avx512f,avx512bw,avx512dq,avx512vl"))), \
    apply_to = function)
namespace tf_avx512 {
#define TF_LANES 16
#include "tensor-kernel-set.h"
}
#pragma clang attribute pop

// Matches `Tier` in lib/std/simd.tin.
enum { TF_TIER_AVX2 = 2, TF_TIER_AVX512 = 3 };
extern "C" uint64_t tf_simd_tier(void);

struct KernelSet {
  void (*product)(Product);
  void (*panels)(Product, Panel);
  void (*row8)(Product, Panel);
  void (*project)(void *, size_t);
  void (*attention)(void *, size_t);
  void (*row)(const Rows &, size_t, bool);
  void (*chain)(float *, const float *, const float *, float, size_t, bool);
};

#define TF_KERNEL_SET(ns)                                                      \
  {ns::vector_product, ns::panel_vectors,   ns::panel_row8, ns::project_job,   \
   ns::attention_group, ns::compute_row, ns::cpu_chain}
static const KernelSet kernel_sets[] = {
    TF_KERNEL_SET(tf_sse2), TF_KERNEL_SET(tf_avx2), TF_KERNEL_SET(tf_avx512)};

static inline const KernelSet &kernels() {
  uint64_t tier = tf_simd_tier();
  return kernel_sets[tier == TF_TIER_AVX512 ? 2 : tier == TF_TIER_AVX2 ? 1 : 0];
}

// Scalar kernels and single conversions have one version.
using tf_sse2::finish_cell;
using tf_sse2::panel_scalar;
using tf_sse2::scalar_product;
using tf_sse2::scalar_stream;
using tf_sse2::unpack;
using tf_sse2::widen_bf16;

static void vector_product(Product p) { kernels().product(p); }
static void panel_vectors(Product p, Panel b) { kernels().panels(p, b); }
static void panel_row8(Product p, Panel b) { kernels().row8(p, b); }
static void project_job(void *work, size_t i) { kernels().project(work, i); }
static void attention_group(void *job, size_t g) { kernels().attention(job, g); }
static void compute_row(const Rows &r, size_t i, bool vector) {
  kernels().row(r, i, vector);
}
static void cpu_chain(float *dst, const float *x, const float *bias, float scale,
                      size_t n, bool scalar) {
  kernels().chain(dst, x, bias, scale, n, scalar);
}
#endif
