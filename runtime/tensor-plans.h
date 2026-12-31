static bool fits_matrix(size_t rows, size_t cols) {
  return !rows || cols <= SIZE_MAX / sizeof(float) / rows;
}
// The returned backend occupies the upper bits of the flags word. Execution
// rechecks capabilities and validates actual tensor spans before use.
static size_t prepare_product(size_t m, size_t n, size_t k, size_t request,
                              size_t pick = 0) {
  if (!fits_matrix(m, n) || !fits_matrix(m, k) || !fits_matrix(k, n))
    return 0;
  ensure_detected();
  Product p = {};
  p.m = m;
  p.n = n;
  p.k = k;
  if (pick && ((pick & (pick - 1)) || !(available & pick) ||
               (forced && pick != forced) || (pick == GPU && !gpu_fits(p))))
    return 1;
  Backend b = pick ? (Backend)pick : Scalar;
  if (m && n) {
    // A bound larger than the device limit can still cover smaller work.
    if (request != 8 && m == n && n == k && m > 8192)
      p.m = p.n = p.k = 8192;
    if (!pick)
      b = select_backend(p, false);
    if (!b)
      return 1;
    if (b == GPU) {
      if (request != 8)
        warm_gpu(p.m, p.n, p.k, (request & 1) != 0, (request & 2) != 0);
      else if (!reserve_for_plan(m, n, k)) {
        if (pick || forced) {
          unavailable();
          return 1;
        }
        b = choose(p, available & ~GPU);
      }
    }
  }
  return (size_t(b) << 4) | (pick ? 1024 : 0);
}
