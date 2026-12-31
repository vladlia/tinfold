// Short projections through packed panels, split by output columns.
// Keep adjacent outputs in registers through a slab of depth rows.
// Bounding the slab avoids a full-depth strided walk on wide panels.
// The storage group is four values, independent of the tile size.
template <size_t Width, class V, size_t Vectors>
TF_WIDE_INLINE void ordered_gemv_tile(Product p, Panel b, size_t j, size_t first,
                                      size_t last) {
  constexpr size_t w = lanes_of<V>;
  V acc[Vectors] = {};
  if (first) {
#pragma unroll
    for (size_t i = 0; i < Vectors; ++i)
      load_wide(acc[i], p.c + j + i * w);
  }
  for (size_t k = first; k < last; ++k) {
    auto src = b.block(k, j / 4);
#pragma unroll
    for (size_t i = 0; i < Vectors; ++i) {
      V y;
      load_groups<Width>(y, src + i * (w / 4) * Width, true);
      add_scaled(acc[i], y, p.a[k]);
    }
  }
#pragma unroll
  for (size_t i = 0; i < Vectors; ++i)
    store_wide(p.c + j + i * w, acc[i]);
}

template <size_t Width>
static void ordered_gemv(Product p, Panel b, size_t start, size_t end) {
  // Keep sequential streams short enough for the hardware prefetcher.
  // Each FP32 stream consumes twice the bytes of a BF16 stream.
  const size_t depth = Width == 16 || (end - start == p.n && p.n * sizeof(uint16_t) >= 2048) ? 4 : 8;
  for (size_t k = 0; k < p.k; k += depth) {
    size_t last = std::min(k + depth, p.k);
    size_t j = start;
    for (; j + 64 <= end; j += 64)
      ordered_gemv_tile<Width, Wide, 64 / TF_LANES>(p, b, j, k, last);
    for (; j + 16 <= end; j += 16)
      ordered_gemv_tile<Width, Wide, 16 / TF_LANES>(p, b, j, k, last);
    for (; j < end; j += 4)
      ordered_gemv_tile<Width, float32x4_t, 1>(p, b, j, k, last);
  }
  if (p.bias || p.relu)
    for (size_t j = start; j < end; ++j)
      p.c[j] = finish_cell(p, p.c[j], j);
}

// Adds one depth row's share of a vector of columns to every output row.
template <size_t Rows, size_t Width, class V>
TF_WIDE_INLINE void add_row(Product p, bool bf16, const uint8_t *src, size_t j,
                            size_t k) {
  V weights;
  load_groups<Width>(weights, src, bf16);
  for (size_t i = 0; i < Rows; ++i) {
    auto dst = p.c + i * p.sc + j;
    V v;
    load_wide(v, dst);
    add_scaled(v, weights, p.a[i * p.sa + k]);
    store_wide(dst, v);
  }
}

template <size_t Rows, size_t Width>
static void project_stripe(Product p, Panel b, size_t start, size_t end) {
  for (size_t i = 0; i < Rows; ++i)
    memset(p.c + i * p.sc + start, 0, (end - start) * sizeof(float));
  for (size_t k = 0; k < p.k; ++k) {
    auto src = b.block(k, start / 4);
    size_t j = start;
#if TF_LANES > 4
    for (; j + TF_LANES <= end; j += TF_LANES, src += TF_LANES / 4 * Width)
      add_row<Rows, Width, Wide>(p, b.bf16, src, j, k);
#endif
    for (; j < end; j += 4, src += Width)
      add_row<Rows, Width, float32x4_t>(p, b.bf16, src, j, k);
  }
  if (p.bias || p.relu)
    for (size_t i = 0; i < Rows; ++i)
      for (size_t j = start; j < end; ++j) {
        auto &v = p.c[i * p.sc + j];
        v = finish_cell(p, v, j);
      }
}

template <size_t Width>
static void project_rows(Product p, Panel b, size_t start, size_t end) {
  switch (p.m) {
  case 1: return project_stripe<1, Width>(p, b, start, end);
  case 2: return project_stripe<2, Width>(p, b, start, end);
  case 3: return project_stripe<3, Width>(p, b, start, end);
  case 4: return project_stripe<4, Width>(p, b, start, end);
  }
}

static void project_job(void *context, size_t index) {
  auto &work = *static_cast<Projection *>(context);
  auto p = work.p;
  auto b = work.b;
  size_t tiles = (p.n + 63) / 64;
  size_t begin = tiles * index / work.jobs * 64;
  size_t end = std::min(p.n, tiles * (index + 1) / work.jobs * 64);
  if (p.m == 1 && b.bf16)
    ordered_gemv<8>(p, b, begin, end);
  else if (p.m == 1 && b.width == 16)
    ordered_gemv<16>(p, b, begin, end);
  else if (b.width == 16)
    project_rows<16>(p, b, begin, end);
  else
    project_rows<8>(p, b, begin, end);
}
