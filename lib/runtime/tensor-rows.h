// Descriptor layout shared with std/tensor/batch. A batch uses one
// validation pass. Ordered reductions stay within a single worker.
static size_t check_row_input(Slice src, Slice dst, size_t span, size_t rows,
                              size_t cols, size_t stride, bool in_place) {
  if (!cols)
    return 0;
  if (!fits(src, rows, cols, stride))
    return 1;
  if (in_place && dst.data == src.data)
    return 0;
  return overlap(dst, span, src, (rows - 1) * stride + cols) ? 2 : 0;
}

static size_t decode_rows(const Slice *src, Slice dst, const size_t *d,
                          Rows &r) {
  uint32_t bits = d[7];
  float eps;
  memcpy(&eps, &bits, 4);
  r = {src[0].data, src[1].data, src[2].data, dst.data, d[0], d[1], d[2], d[3],
       d[4],        d[5],        d[6],        d[7],     d[8], d[9], eps};
  if (r.op != Rope)
    r.half = 0;
  if (r.op == Rope && (r.offset > r.n || r.half > (r.n - r.offset) / 2 ||
                       r.position > SIZE_MAX - r.m))
    return 1;
  if (!r.m)
    return 0;
  if (!r.n)
    return r.op <= Softmax ? 5 : 0;
  if (!fits(dst, r.m, r.n, r.so))
    return 1;
  size_t span = (r.m - 1) * r.so + r.n;
  if (auto e = check_row_input(src[0], dst, span, r.m, r.n, r.sx,
                               r.m == 1 || r.sx == r.so))
    return e;
  if (r.op == RMS)
    return check_row_input(src[1], dst, span, 1, r.n, r.n, false);
  if (r.op == SwiGLU)
    return check_row_input(src[1], dst, span, r.m, r.n, r.sb,
                           r.m == 1 || r.sb == r.so);
  if (r.op == Rope) {
    if (auto e = check_row_input(src[1], dst, span, r.position + r.m, r.half,
                                 r.sb, false))
      return e;
    return check_row_input(src[2], dst, span, r.position + r.m, r.half, r.sc,
                           false);
  }
  return 0;
}

struct RowTask {
  const Rows &rows;
  size_t jobs;
  bool vector;
};
static void row_partition(void *ctx, size_t job) {
  auto &t = *static_cast<RowTask *>(ctx);
  size_t m = t.rows.m;
  for (size_t i = m * job / t.jobs; i < m * (job + 1) / t.jobs; i++)
    compute_row(t.rows, i, t.vector);
}
static void cpu_rows(const Rows &r) {
  bool serial =
      forced == Scalar || (!forced && !(available & (Vector | Matrix)));
  size_t n = serial ? 1 : std::min({r.m, size_t(16), 1 + r.m * r.n / 8192});
  if (trace & 2)
    fprintf(stderr, "tensor path=rows-host-%zu\n", n);
  RowTask task{r, n, !serial};
  if (n == 1)
    row_partition(&task, 0);
  else
    parallel_for(n, &task, row_partition);
}

#if TF_METAL
#include "tensor-rows-metal.h"
#else
static bool row_range(const Rows &) { return false; }
static bool metal_rows(const Rows &, DeviceBuffer const * = nullptr) {
  return false;
}
#endif

static size_t run_rows(const Slice *src, Slice dst, const size_t *d) {
  Rows r{};
  auto status = decode_rows(src, dst, d, r);
  if (status || !r.m || !r.n)
    return status;
  ensure_detected();
  if (forced == GPU) {
    TF_POOL {
      pthread_mutex_lock(&gpu_lock);
      bool ok = metal_rows(r);
      pthread_mutex_unlock(&gpu_lock);
      if (!ok)
        return 4;
      report_kernel(GPU, "rows");
      return 0;
    }
  }
  cpu_rows(r);
  return 0;
}
