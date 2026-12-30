#ifndef TINFOLD_SIMD_H
#define TINFOLD_SIMD_H
// The vector instruction tier, and the slice kernels of std/tensor compiled for
// each tier. Every tier returns the same bits, so a tier only changes speed.

// Matches `Tier` in lib/std/simd.tin. A processor's tiers are ordered.
enum {
    TF_TIER_AUTO, TF_TIER_SSE2, TF_TIER_AVX2, TF_TIER_AVX512,
    TF_TIER_NEON, TF_TIER_SME2, TF_TIER_COUNT
};

static const struct { const char *name; uint64_t feature; } tf_tiers[TF_TIER_COUNT] = {
    [TF_TIER_AUTO] = { "auto", 0 },
    [TF_TIER_SSE2] = { "sse2", TF_CPU_SSE2 },
    [TF_TIER_AVX2] = { "avx2", TF_CPU_AVX2 },
    [TF_TIER_AVX512] = { "avx512", TF_CPU_AVX512 },
    [TF_TIER_NEON] = { "neon", TF_CPU_NEON },
    [TF_TIER_SME2] = { "sme2", TF_CPU_SME2 },
};

static int tf_tier_supported(uint64_t tier) {
    return tier == TF_TIER_AUTO ||
        (tier < TF_TIER_COUNT && (tf_cpu_features() & tf_tiers[tier].feature) != 0);
}

static uint64_t tf_widest_tier(void) {
    uint64_t tier = TF_TIER_COUNT - 1;
    while (tier > TF_TIER_AUTO && !tf_tier_supported(tier)) tier--;
    return tier;
}

// The tier TINFOLD_SIMD asks for. An unknown or unsupported one is `auto`.
static uint64_t tf_environment_tier(void) {
    const char *value = getenv("TINFOLD_SIMD");
    for (uint64_t tier = 0; value && tier < TF_TIER_COUNT; tier++) {
        if (strcmp(value, tf_tiers[tier].name) == 0 && tf_tier_supported(tier)) return tier;
    }
    return TF_TIER_AUTO;
}

static _Atomic uint64_t tf_tier_override; // set by the program
static _Atomic uint64_t tf_tier_default;  // from the environment and the CPU

uint64_t tf_simd_tier(void) {
    uint64_t tier = atomic_load_explicit(&tf_tier_override, memory_order_relaxed);
    if (tier) return tier;
    tier = atomic_load_explicit(&tf_tier_default, memory_order_relaxed);
    if (!tier) {
        tier = tf_environment_tier();
        if (!tier) tier = tf_widest_tier();
        atomic_store_explicit(&tf_tier_default, tier, memory_order_relaxed);
    }
    return tier;
}

uint8_t tf_simd_set_tier(uint64_t tier) {
    if (!tf_tier_supported(tier)) return 0;
    atomic_store_explicit(&tf_tier_override, tier, memory_order_relaxed);
    return 1;
}

// Unaligned vectors of floats and of their bits.
#define TF_VECTOR(name, lanes) \
    typedef float name __attribute__((vector_size(4 * lanes), aligned(4), may_alias)); \
    typedef int32_t name##_bits __attribute__((vector_size(4 * lanes), aligned(4), may_alias));
TF_VECTOR(TfF4, 4)
#if defined(__x86_64__)
TF_VECTOR(TfF8, 8)
TF_VECTOR(TfF16, 16)
#endif

// The dot product always keeps four sums, whatever the tier, because their
// number decides how the result rounds.
#define TF_SLICE_KERNELS(tier, V, target) \
target static float tf_dot4_##tier(const float *a, const float *b, uint64_t n) { \
    TfF4 sum = {0}; \
    uint64_t i = 0; \
    for (; i + 4 <= n; i += 4) \
        sum = __builtin_elementwise_fma(*(const TfF4 *)(a + i), *(const TfF4 *)(b + i), sum); \
    float result = (sum[0] + sum[1]) + (sum[2] + sum[3]); \
    for (; i < n; i++) result = __builtin_fmaf(a[i], b[i], result); \
    return result; \
} \
target static void tf_axpy_##tier(float alpha, const float *x, float *y, uint64_t n) { \
    const uint64_t lanes = sizeof(V) / sizeof(float); \
    const V scale = alpha - (V){0}; \
    uint64_t i = 0; \
    for (; i + lanes <= n; i += lanes) \
        *(V *)(y + i) = __builtin_elementwise_fma(scale, *(const V *)(x + i), *(V *)(y + i)); \
    for (; i < n; i++) y[i] = __builtin_fmaf(alpha, x[i], y[i]); \
} \
target static void tf_relu_##tier(float *y, uint64_t n) { \
    const uint64_t lanes = sizeof(V) / sizeof(float); \
    uint64_t i = 0; \
    for (; i + lanes <= n; i += lanes) { \
        V##_bits negative = (V##_bits)(*(V *)(y + i) < (V){0}); \
        *(V##_bits *)(y + i) &= ~negative; \
    } \
    for (; i < n; i++) if (y[i] < 0) y[i] = 0; \
}

#if defined(__x86_64__)
TF_SLICE_KERNELS(sse2, TfF4, )
TF_SLICE_KERNELS(avx2, TfF8, __attribute__((target("avx2,fma"))))
TF_SLICE_KERNELS(avx512, TfF16, __attribute__((target("avx2,fma,avx512f,avx512bw,avx512dq,avx512vl"))))
#define TF_ON_TIER(call) \
    switch (tf_simd_tier()) { \
    case TF_TIER_AVX512: call(avx512); break; \
    case TF_TIER_AVX2: call(avx2); break; \
    default: call(sse2); break; \
    }
#else
TF_SLICE_KERNELS(neon, TfF4, )
#define TF_ON_TIER(call) call(neon);
#endif

// Returns the bits of the result.
uint32_t tf_simd_dot4(const float *a, const float *b, uint64_t n) {
    float result;
#define TF_CALL(tier) result = tf_dot4_##tier(a, b, n)
    TF_ON_TIER(TF_CALL)
#undef TF_CALL
    uint32_t bits;
    memcpy(&bits, &result, sizeof bits);
    return bits;
}

// `x` and `y` may be the same slice.
void tf_simd_axpy(const float *alpha, const float *x, float *y, uint64_t n) {
#define TF_CALL(tier) tf_axpy_##tier(*alpha, x, y, n)
    TF_ON_TIER(TF_CALL)
#undef TF_CALL
}

void tf_simd_relu(float *y, uint64_t n) {
#define TF_CALL(tier) tf_relu_##tier(y, n)
    TF_ON_TIER(TF_CALL)
#undef TF_CALL
}

#endif // TINFOLD_SIMD_H
