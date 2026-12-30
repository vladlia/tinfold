// SME2 score and value tiles for tensor-attention-kernels.h.
#if defined(__aarch64__)
__attribute__((target("sme2"), noinline)) __arm_new(
    "za") __arm_locally_streaming static void attention_matrix_scores(const AttentionTile
                                                                          &t) {
  size_t w = svcntw();
  for (size_t i = 0; i < t.count; i += w) {
    size_t rows = std::min(w, t.count - i);
    auto rp = svwhilelt_b32_u64(0, rows);
    for (size_t j = 0; j < t.common; j += w) {
      size_t cols = std::min(w, t.common - j);
      auto cp = svwhilelt_b32_u64(0, cols);
      svzero_za();
      for (size_t d = 0; d < t.width; d += w) {
        size_t depth = std::min(w, t.width - d);
        auto dp = svwhilelt_b32_u64(0, depth);
        for (size_t r = 0; r < rows; ++r)
          svld1_hor_za32(1, r, dp, t.query[i + r] + d);
        for (size_t c = 0; c < cols; ++c)
          svld1_hor_za32(2, c, dp, t.keys + (j + c) * t.key_stride + d);
        for (size_t k = 0; k < depth; ++k) {
          auto q = svread_ver_za32_f32_m(svdup_f32(0), rp, 1, k);
          auto x = svread_ver_za32_f32_m(svdup_f32(0), cp, 2, k);
          svmopa_za32_f32_m(0, rp, cp, q, x);
        }
      }
      for (size_t r = 0; r < rows; ++r)
        svst1_hor_za32(0, r, cp, t.scores[i + r] + j);
    }
  }
}

template <size_t Stripes>
__attribute__((target("sme2"), always_inline)) static inline void
attention_value_stripes(const AttentionTile &t, size_t w)
    __arm_streaming __arm_inout("za") {
  for (size_t i = 0; i < t.count; i += w) {
    size_t rows = std::min(w, t.count - i);
    auto rp = svwhilelt_b32_u64(0, rows);
    // Keep the score transpose in ZA1 and use up to three remaining FP32
    // tiles for contiguous value stripes. Preserve position order.
    for (size_t d = 0; d < t.width; d += Stripes * w) {
      auto dp = svwhilelt_b32_u64(d, t.width);
      auto dp1 = svwhilelt_b32_u64(d + w, t.width);
      auto dp2 = svwhilelt_b32_u64(d + 2 * w, t.width);
      svzero_za();
      for (size_t j = 0; j < t.common; j += w) {
        size_t cols = std::min(w, t.common - j);
        auto cp = svwhilelt_b32_u64(0, cols);
        for (size_t r = 0; r < rows; ++r)
          svld1_hor_za32(1, r, cp, t.scores[i + r] + j);
        for (size_t k = 0; k < cols; ++k) {
          auto q = svread_ver_za32_f32_m(svdup_f32(0), rp, 1, k);
          auto src = t.values + (j + k) * t.value_stride + d;
          svmopa_za32_f32_m(0, rp, dp, q, svld1_f32(dp, src));
          if (d + w < t.width)
            svmopa_za32_f32_m(2, rp, dp1, q, svld1_f32(dp1, src + w));
          if (Stripes == 3 && d + 2 * w < t.width)
            svmopa_za32_f32_m(3, rp, dp2, q, svld1_f32(dp2, src + 2 * w));
        }
      }
      for (size_t r = 0; r < rows; ++r) {
        auto dst = t.out[i + r] + d;
        svst1_hor_za32(0, r, dp, dst);
        if (d + w < t.width)
          svst1_hor_za32(2, r, dp1, dst + w);
        if (Stripes == 3 && d + 2 * w < t.width)
          svst1_hor_za32(3, r, dp2, dst + 2 * w);
      }
    }
  }
}

__attribute__((target("sme2"), noinline)) __arm_new(
    "za") __arm_locally_streaming static void attention_matrix_values(const AttentionTile
                                                                          &t) {
  const size_t w = svcntw();
  // A third stripe pays for itself only if it removes a pass through
  // the score rows. Prefer pairs when they use the same pass count.
  if ((t.width + 3 * w - 1) / (3 * w) < (t.width + 2 * w - 1) / (2 * w))
    attention_value_stripes<3>(t, w);
  else
    attention_value_stripes<2>(t, w);
}
#endif
