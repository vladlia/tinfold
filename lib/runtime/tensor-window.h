// When a snapshot won't fit, widen only a band of RHS columns. Every band
// traverses the full reduction in order. Retain space, never trust its data.
static bool window_product(Product p, Panel b, Backend backend) {
  size_t cols = expansion.limit / sizeof(float) / p.k;
  if (cols > p.n)
    cols = p.n;
  cols -= cols % 16;
  if (cols < 48 || p.m < 64)
    return false;
  size_t elements = cols * p.k;
  auto &work = decoded[1];
  if (work.width || work.data.size() != elements) {
    clear_decoded();
    work.data.resize(elements);
    expansion.add(elements * sizeof(float));
  }
  for (size_t base = 0; base < p.n; base += cols) {
    Product band = p;
    band.n = std::min(cols, p.n - base);
    band.c += base;
    if (band.bias)
      band.bias += base;
    band.b = work.data.data();
    band.sb = cols;
    for (size_t k = 0; k < p.k; k++) {
      float *dest = work.data.data() + k * cols;
      for (size_t j = 0; j < band.n; j += 4)
        vst1q_f32(dest + j, unpack(b.block(k, (base + j) / 4), b.width));
    }
    if (backend == Matrix)
      matrix_product(band);
    else if (backend == Vector)
      vector_product(band);
    else
      panel_scalar(band);
  }
  return true;
}
