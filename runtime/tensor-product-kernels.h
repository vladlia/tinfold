// Scalar and vector products. All shapes and spans have been checked.
static inline float finish_cell(Product p, float x, size_t j) {
  if (p.bias)
    x = p.bias[j] + x;
  return p.relu && x < 0 ? 0 : x;
}
static void cell(Product p, size_t i, size_t j) {
  float x = 0;
  for (size_t t = 0; t < p.k; t++)
    x = fmaf(p.a[i * p.sa + t], p.b[t * p.sb + j], x);
  p.c[i * p.sc + j] = finish_cell(p, x, j);
}
static void scalar_product(Product p) {
  for (size_t i = 0; i < p.m; i++)
    for (size_t j = 0; j < p.n; j++)
      cell(p, i, j);
}
// Four rows by two vectors of columns, in depth order. Each output has its own
// accumulator, so the vector width cannot change a result.
template <class V>
TF_WIDE_INLINE void product_tile(Product p, size_t i, size_t j) {
  constexpr size_t w = lanes_of<V>;
  V acc[4][2] = {};
  for (size_t t = 0; t < p.k; t++) {
    V b0, b1;
    load_wide(b0, p.b + t * p.sb + j);
    load_wide(b1, p.b + t * p.sb + j + w);
    for (int r = 0; r < 4; r++) {
      float x = p.a[(i + r) * p.sa + t];
      add_scaled(acc[r][0], b0, x);
      add_scaled(acc[r][1], b1, x);
    }
  }
  for (int r = 0; r < 4; r++)
    for (int h = 0; h < 2; h++) {
      finish_wide(acc[r][h], p.bias ? p.bias + j + w * h : nullptr, p.relu);
      store_wide(p.c + (i + r) * p.sc + j + w * h, acc[r][h]);
    }
}
static void vector_product(Product p) {
  size_t i = 0;
  for (; i + 4 <= p.m; i += 4) {
    size_t j = 0;
    for (; j + 2 * TF_LANES <= p.n; j += 2 * TF_LANES)
      product_tile<Wide>(p, i, j);
#if TF_LANES > 4
    for (; j + 8 <= p.n; j += 8)
      product_tile<float32x4_t>(p, i, j);
#endif
    for (; j < p.n; j++)
      for (int r = 0; r < 4; r++)
        cell(p, i + r, j);
  }
  for (; i < p.m; i++)
    for (size_t j = 0; j < p.n; j++)
      cell(p, i, j);
}
