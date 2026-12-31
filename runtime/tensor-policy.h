#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// The process mask is an upper bound. Per-thread options can only remove
// capabilities and never modify another thread's choice.
static const char *names[] = {"scalar", "vector", "sme2", "gpu"};
static unsigned detected = Scalar | Vector, test_force, default_trace;
static thread_local unsigned available, forced, trace;
static thread_local size_t projection_workers;
static bool default_relaxed_products;
static thread_local bool relaxed_products;
static thread_local bool auto_batch = true;
extern "C" size_t tf_tensor_batching() { return auto_batch; }
static void reset_policy() {
  projection_workers = 0;
  auto_batch = true;
  relaxed_products = default_relaxed_products;
  available = detected;
  forced = test_force;
  trace = default_trace;
}
static void ensure_detected();
extern "C" void tf_tensor_policy_save(size_t out[6]) {
  out[0] = available;
  out[1] = forced;
  out[2] = trace;
  out[3] = projection_workers;
  out[4] = relaxed_products ? 1 : 0;
  out[5] = auto_batch ? 1 : 0;
}
extern "C" void tf_tensor_policy_load(const size_t in[6]) {
  if (!in[0]) {
    ensure_detected();
    reset_policy();
    return;
  }
  available = (unsigned)in[0];
  forced = (unsigned)in[1];
  trace = (unsigned)in[2];
  projection_workers = in[3];
  relaxed_products = in[4] != 0;
  auto_batch = in[5] != 0;
}
static bool configure_policy(const size_t *d) {
  ensure_detected();
  if (d[6] == 259) {
    reset_policy();
    return true;
  }
  if (d[0] > 15 || d[1] > 15 || d[2] > 8 || d[3] > 3)
    return false;
  unsigned allow = (detected & d[0] & ~d[1]) | Scalar;
  unsigned pick = d[2] ? d[2] : test_force;
  if (pick && ((pick & (pick - 1)) || !(allow & pick) ||
               (test_force && pick != test_force)))
    return false;
  available = allow;
  forced = pick;
  trace = d[3];
  return true;
}
static Backend unavailable() {
#ifdef TF_TENSOR_TEST
  if (test_force)
    exit(2);
#endif
  return Unavailable;
}
#ifdef TF_BENCH
static thread_local Backend completed;
#endif
static void report_kernel(Backend b, const char *path = nullptr) {
#ifdef TF_BENCH
  completed = b;
#else
  if (path && (trace & 2))
    fprintf(stderr, "tensor path=%s\n", path);
  if (trace & 1)
    fprintf(stderr, "tensor completed=%s\n", names[__builtin_ctz(b)]);
#endif
}
