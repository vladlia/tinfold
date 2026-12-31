// SME2 products. Processors without SME2 never select them.
#if defined(__aarch64__)
// Keep three output tiles in ZA while the fourth transposes A once.
template <int Tile>
__attribute__((target("sme2"), always_inline)) static inline void
store_tile(Product p, size_t i, size_t j, size_t w,
           svbool_t cols) __arm_streaming __arm_in("za") {
  for (size_t r = 0; r < w && i + r < p.m; r += 2) {
    svfloat32x2_t pair = svread_hor_za32_f32_vg2(Tile, r);
    for (int h = 0; h < 2 && i + r + h < p.m; h++) {
      svfloat32_t v = h ? svget2_f32(pair, 1) : svget2_f32(pair, 0);
      if (p.bias)
        v = svadd_f32_x(cols, svld1_f32(cols, p.bias + j), v);
      if (p.relu)
        v = svsel_f32(svcmplt_n_f32(cols, v, 0), svdup_f32(0), v);
      svst1_f32(cols, p.c + (i + r + h) * p.sc + j, v);
    }
  }
}
// Packed BF16 panels have four storage elements per group. Widen before
// the outer product to preserve the same ordered FP32 accumulation.
template <bool BFloat, int Vector>
__attribute__((target("sme2"), always_inline)) static inline svfloat32_t
load_right(Product p, size_t k, size_t j, svbool_t pg) __arm_streaming {
  if (BFloat) {
    auto right = (const uint16_t *)p.b + k * p.sb + j;
    return svreinterpret_f32_u32(
        svlsl_n_u32_x(pg, svld1uh_vnum_u32(pg, right, Vector), 16));
  }
  return svld1_vnum_f32(pg, p.b + k * p.sb + j, Vector);
}

template <bool Wide, bool BFloat = false>
__attribute__((target("sme2"), noinline)) __arm_new(
    "za") __arm_locally_streaming static void matrix_tiles(Product p) {
  size_t w = svcntw();
  size_t step = p.block && p.block < w ? p.block : w;
  for (size_t i = 0; i < p.m; i += w) {
    svbool_t rows = svwhilelt_b32_u64(i, p.m);

    for (size_t j = 0; j < p.n; j += Wide ? 3 * w : w) {
      svbool_t cols = svwhilelt_b32_u64(j, p.n);
      svbool_t mid = svwhilelt_b32_u64(j + w, p.n);
      svbool_t end = svwhilelt_b32_u64(j + 2 * w, p.n);
      svzero_za();
      for (size_t base = 0; base < p.k; base += step) {
        svbool_t depth =
            svwhilelt_b32_u64(0, p.k - base < step ? p.k - base : step);
        for (size_t r = 0; r < w && i + r < p.m; r++)
          svld1_hor_za32(3, r, depth, p.a + (i + r) * p.sa + base);
        for (size_t t = 0; t < step && base + t < p.k; t++) {
          svfloat32_t a = svread_ver_za32_f32_m(svdup_f32(0), rows, 3, t);
          auto b = load_right<BFloat, 0>(p, base + t, j, cols);
          svmopa_za32_f32_m(0, rows, cols, a, b);
          if (Wide)
            svmopa_za32_f32_m(1, rows, mid, a,
                              load_right<BFloat, 1>(p, base + t, j, mid));
          if (Wide)
            svmopa_za32_f32_m(2, rows, end, a,
                              load_right<BFloat, 2>(p, base + t, j, end));
        }
      }
      store_tile<0>(p, i, j, w, cols);
      if (Wide && j + w < p.n)
        store_tile<1>(p, i, j + w, w, mid);
      if (Wide && j + 2 * w < p.n)
        store_tile<2>(p, i, j + 2 * w, w, end);
    }
  }
}

static bool wide_matrix(Product p) { return p.n >= 48; }

static void matrix_product(Product p) {
  if (wide_matrix(p))
    matrix_tiles<true>(p);
  else
    matrix_tiles<false>(p);
}

__attribute__((target("sme2"), noinline)) __arm_locally_streaming static void
streaming_chain(float *dst, const float *x, const float *bias, float scale,
                size_t n) {
#pragma clang fp contract(off)
  for (size_t i = 0; i < n; i += svcntw()) {
    auto pred = svwhilelt_b32_u64(i, n);
    auto a = svmul_n_f32_x(pred, svld1_f32(pred, x + i), scale);
    auto z = svadd_f32_x(pred, a, svld1_f32(pred, bias + i));
    svst1_f32(pred, dst + i,
              svsel_f32(svcmplt_n_f32(pred, z, 0), svdup_f32(0), z));
  }
}
static void matrix_product_bf16(Product p) { matrix_tiles<true, true>(p); }
#else
static void matrix_product_bf16(Product) { __builtin_trap(); }
static void matrix_product(Product) { __builtin_trap(); }
static bool wide_matrix(Product) { return false; }
static void streaming_chain(float *, const float *, const float *, float, size_t) {
  __builtin_trap();
}
#endif
