#if defined(__aarch64__)
// Streaming loads widen a group of codes to one FP32 streaming vector.
// FP4 is unpacked into reusable FP32 storage before entering streaming mode.
__attribute__((target("sme2"), always_inline)) static inline svfloat32_t
panel_load(const uint8_t *ptr, size_t width, svbool_t active,
           bool bf16 = false) __arm_streaming {
  if (bf16)
    return svreinterpret_f32_u32(svlsl_n_u32_x(
        active, svld1uh_u32(active, (const uint16_t *)ptr), 16));
  if (width == 16)
    return svld1_f32(active, (const float *)ptr);
  if (width == 8)
    return svcvt_f32_f16_x(active, svreinterpret_f16_u32(svld1uh_u32(
                                       active, (const uint16_t *)ptr)));
  auto b = svld1ub_u32(active, ptr);
  auto mag = svand_n_u32_x(active, b, 127);
  auto h = svlsl_n_u32_x(active, mag, 7);
  h = svsel_u32(svcmpeq_n_u32(active, mag, 127), svdup_u32(0x7e00), h);
  h = svorr_u32_x(active, h,
                  svlsl_n_u32_x(active, svand_n_u32_x(active, b, 128), 8));
  return svmul_n_f32_x(active,
                       svcvt_f32_f16_x(active, svreinterpret_f16_u32(h)), 256);
}

__attribute__((target("sme2"), noinline)) __arm_new(
    "za") __arm_locally_streaming static void panel_matrix(Product p, Panel a,
                                                           Panel b) {
  const size_t w = svcntw(), as = ((p.m + 3) / 4) * a.width,
               bs = ((p.n + 3) / 4) * b.width;
  size_t step = p.block && p.block < w ? p.block : w;
  for (size_t i = 0; i < p.m; i += w) {
    auto rows = svwhilelt_b32_u64(i, p.m);
    for (size_t j = 0; j < p.n; j += w) {
      auto cols = svwhilelt_b32_u64(j, p.n);
      svzero_za();
      for (size_t start = 0; start < p.k; start += step) {
        if (!a.width) {
          auto active =
              svwhilelt_b32_u64(0, p.k - start < step ? p.k - start : step);
          for (size_t r = 0; r < w && i + r < p.m; r++)
            svld1_hor_za32(3, r, active, p.a + (i + r) * p.sa + start);
        }
        for (size_t r = 0; r < step && start + r < p.k; r++) {
          size_t k = start + r;
          auto x = a.width ? panel_load(a.base + k * as + i / 4 * a.width,
                                        a.width, rows)
                           : svread_ver_za32_f32_m(svdup_f32(0), rows, 3, r);
          auto y = b.width ? panel_load(b.base + k * bs + j / 4 * b.width,
                                        b.width, cols, b.bf16)
                           : svld1_f32(cols, p.b + k * p.sb + j);
          svmopa_za32_f32_m(0, rows, cols, x, y);
        }
      }
      store_tile<0>(p, i, j, w, cols);
    }
  }
}
#else
static void panel_matrix(Product, Panel, Panel) { __builtin_trap(); }
#endif
