// One process per mode, capability policy and shape. Include the same
// checked descriptor boundary used by the generated product call.
#include <time.h>
#include <unistd.h>
#define TF_BENCH
#define TF_TENSOR_TEST
#include "../../lib/runtime/tensor.mm"
#include <algorithm>
#include <vector>

static double now() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-6; }
static const char *backend(Backend b) { return names[__builtin_ctz(b)]; }
static void wait_ready() {
  while (__atomic_load_n(&warming, __ATOMIC_ACQUIRE))
    usleep(50);
}
int main(int argc, char **argv) {
  if (argc != 6)
    return 1;
  size_t m = atoi(argv[1]), n = atoi(argv[2]), k = atoi(argv[3]);
  bool fused = atoi(argv[4]);
  bool automatic = !strcmp(argv[5], "auto"), planned = !strcmp(argv[5], "plan");
  bool lead = !strcmp(argv[5], "prepared_ready");
  std::vector<float> a(m * k), b(k * n), bias(n), c(m * n), first(m * n),
      ref(m * n);
  srand(12);
  for (auto buf : {&a, &b, &bias})
    for (float &x : *buf)
      x = float(rand()) / float(RAND_MAX) - 0.5f;
  Slice src[] = {{a.data(), a.size()},
                 {b.data(), b.size()},
                 {bias.data(), bias.size()}};
  Slice dst = {c.data(), c.size()};
  size_t d[] = {m, n, k, k, n, n, size_t(fused ? 3 : 0), 0, 0, 0};
  size_t bound = std::max({m, n, k});
  size_t setup[] = {planned ? m : bound,
                    planned ? n : bound,
                    planned ? k : bound,
                    0,
                    0,
                    0,
                    size_t(planned ? 8
                           : fused ? 5
                                   : 4),
                    0,
                    0,
                    0};
  auto call = [&]() {
    if (tf_tensor_product(src, &dst, d))
      exit(1);
  };
  double start = now();
  if (!automatic) {
    size_t token = tf_tensor_product(src, &dst, setup);
    if (!token)
      return 1;
    if (planned)
      d[6] |= token;
  }
  double submitted = automatic ? start : now();
  if (lead)
    wait_ready();
  double before = now();
  call();
  double end = now();
  Backend initial = completed;
  first = c;
  wait_ready();
  double ready = ready_ns ? ready_ns * 1e-6 : submitted;
  // Prime a GPU dispatch if the first call overlapped preparation on CPU.
  call();
  std::vector<double> samples;
  int reps = std::clamp(int(3e6 / (m * n * k)), 1, 500);
  for (int i = 0; i < 11; i++) {
    double t = now();
    for (int r = 0; r < reps; r++)
      call();
    samples.push_back((now() - t) / reps);
  }
  std::sort(samples.begin(), samples.end());
  Product p = {a.data(),   b.data(), fused ? bias.data() : nullptr,
               ref.data(), m,        n,
               k,          k,        n,
               n,          fused};
  if (m * n * k <= 20000000)
    scalar_product(p);
  else
    vector_product(p);
  if (memcmp(first.data(), ref.data(), ref.size() * 4) ||
      memcmp(c.data(), ref.data(), ref.size() * 4)) {
    fprintf(stderr, "incorrect first or warm product\n");
    return 1;
  }
  printf("%s,%s,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f\n", backend(initial),
         backend(completed), submitted - start, ready - start, end - before,
         end - start, samples[5], samples.back());
}
