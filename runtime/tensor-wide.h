// The widest vector of the instruction set being compiled, and the operations on
// it. Wide values cross function boundaries only by reference, because passing
// one by value needs a calling convention that baseline code does not have.
#ifndef TF_LANES
#define TF_LANES 4
#endif
#if TF_LANES == 4
typedef float32x4_t Wide;
#else
typedef float Wide __attribute__((ext_vector_type(TF_LANES)));
#endif

template <class V> constexpr size_t lanes_of = sizeof(V) / sizeof(float);

#define TF_WIDE_INLINE __attribute__((always_inline)) static inline

template <class V> TF_WIDE_INLINE void load_wide(V &v, const float *p) {
  memcpy(&v, p, sizeof v);
}
template <class V> TF_WIDE_INLINE void store_wide(float *p, const V &v) {
  memcpy(p, &v, sizeof v);
}
// acc += y * x, rounded once.
template <class V>
TF_WIDE_INLINE void add_scaled(V &acc, const V &y, float x) {
#if defined(__aarch64__)
  acc = vfmaq_n_f32(acc, y, x);
#else
  acc = __builtin_elementwise_fma(y, V(x), acc);
#endif
}
// Adds an optional bias and applies the optional rectifier.
template <class V>
TF_WIDE_INLINE void finish_wide(V &v, const float *bias, bool relu) {
  if (bias) {
    V b;
    load_wide(b, bias);
    v = v + b;
  }
#if defined(__aarch64__)
  if (relu)
    v = vbslq_f32(vcltzq_f32(v), vdupq_n_f32(0), v);
#else
  if (relu)
    v = v < V(0.f) ? V(0.f) : v;
#endif
}
