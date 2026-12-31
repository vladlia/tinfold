// Copies between caller memory and staging or resident storage.
static void copy_rows(float *dst, size_t ds, const float *src, size_t ss,
                      size_t rows, size_t cols) {
  if (ds == cols && ss == cols) {
    memcpy(dst, src, rows * cols * sizeof(float));
    return;
  }
  for (size_t i = 0; i < rows; i++)
    memcpy(dst + i * ds, src + i * ss, cols * sizeof(float));
}
// Metal may flush subnormals even in precise mode. These inputs are
// multiples of 2^-63, so all exact products and sums are multiples of
// 2^-126. The upper bound leaves headroom for up to 2^26 terms.
// Check while staging so no separate pass over the inputs is needed.
static bool stage(float *__restrict dst, const float *__restrict src,
                  size_t stride, size_t rows, size_t cols) {
  if (stride == cols) {
    cols *= rows;
    rows = 1;
  }
  unsigned invalid = 0;
  for (size_t i = 0; i < rows; ++i) {
    for (size_t j = 0; j < cols; ++j) {
      float x = src[i * stride + j];
      if (dst)
        dst[i * cols + j] = x;
      uint32_t bits;
      memcpy(&bits, &x, sizeof bits);
      bits &= 0x7fffffff;
      invalid |= (bits != 0 && bits < (87u << 23)) || bits > (172u << 23);
    }
  }
  return !invalid;
}
