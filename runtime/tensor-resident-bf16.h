struct BFChain {
  Resident *x, *gate, *up, *down, *out;
  bool valid() const {
    return x && gate && up && down && out &&
           !gate->panels16 && !up->panels16 && !down->panels16 && !x->bf_cols && !out->bf_cols &&
           x->rows && x->rows == out->rows && gate->bf_cols &&
           gate->rows == x->cols && up->rows == x->cols &&
           up->bf_cols == gate->bf_cols && down->rows == gate->bf_cols &&
           down->bf_cols && down->bf_cols == out->cols &&
           fits_matrix(x->rows, gate->bf_cols);
  }
};

#if TF_METAL
#include "tensor-resident-bf16-metal.h"
#else
static bool submit_bf16(BFChain) { return false; }
#endif

static bool bf_product(size_t m, const float *x, Resident *w, float *dst) {
  Panel panel{(const uint8_t *)w->data,
              w->rows * w->cols * 4,
              8,
              w->bf_cols,
              w->rows,
              true};
  Product p{x,       w->data, nullptr, dst,        m,    w->bf_cols,
            w->rows, w->rows, 0,       w->bf_cols, false};
  return run_panels(p, {}, panel, false, false);
}

// Separate execution uses the same packed projections and row math as separate
// calls. No activation escapes until the final product.
static size_t separate_bf16(BFChain b) {
  size_t m = b.x->rows, n = b.gate->bf_cols, count = m * n;
  if (count > (owned.limit - owned.used) / 8)
    return 3;
  std::unique_ptr<float, decltype(&free)> tmp((float *)malloc(count * 8), free);
  if (!tmp)
    return 3;
  owned.add(count * 8);
  auto gate = tmp.get(), up = gate + count;
  bool ok = bf_product(m, b.x->data, b.gate, gate) &&
            bf_product(m, b.x->data, b.up, up);
  if (ok) {
    cpu_rows({gate, up, nullptr, gate, m, n, n, n, 0, n, SwiGLU, 0, 0, 0, 0});
    ok = bf_product(m, gate, b.down, b.out->data);
  }
  owned.used -= count * 8;
  return ok ? 0 : 4;
}

static size_t resident_bf16(const size_t *d) {
  TF_POOL {
    std::lock_guard<std::mutex> lock(resident_lock);
    BFChain b{find_resident(d[0]), find_resident(d[1]), find_resident(d[2]),
              find_resident(d[3]), find_resident(d[4])};
    if (!b.valid())
      return 1;
    if (b.out->immutable || b.x == b.out)
      return 2;
    if (plan_bf16(b.x->rows, b.x->cols, b.gate->bf_cols, b.out->cols)) {
      pthread_mutex_lock(&gpu_lock);
      bool done = submit_bf16(b);
      pthread_mutex_unlock(&gpu_lock);
      if (done) {
        b.out->range = Resident::Unknown;
        report_kernel(GPU, "resident-bf16-swiglu");
        return 0;
      }
    }
    if (forced == GPU)
      return 4;
    size_t status = separate_bf16(b);
    if (!status)
      b.out->range = Resident::Unknown;
    return status;
  }
}
