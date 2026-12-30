#define TF_BENCH
#define TF_TENSOR_TEST
#include "../../lib/runtime/tensor.mm"
#include <algorithm>
#include <time.h>
#include <vector>
static double now() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-6; }
int main(int argc, char **argv) {
  size_t m = atoi(argv[1]), n = atoi(argv[2]), k = atoi(argv[3]);
  std::vector<float> a(m * k), b(k * n), bias(n), c(m * n), ref(m * n);
  srand(12);
  for (auto buf : {&a, &b, &bias})
    for (auto &x : *buf)
      x = (float)rand() / (float)RAND_MAX - 0.5f;
  Product p = {a.data(), b.data(), argc > 4 ? bias.data() : nullptr,
               c.data(), m,        n,
               k,        k,        n,
               n,        argc > 4};
  double start = now();
  Backend used = execute(p, false);
  double cold = now() - start;
  std::vector<double> samples;
  int reps = std::clamp(int(3e6 / (m * n * k)), 1, 500);
  for (int i = 0; i < 11; i++) {
    start = now();
    for (int r = 0; r < reps; r++)
      execute(p, false);
    samples.push_back((now() - start) / reps);
  }
  std::sort(samples.begin(), samples.end());
  p.c = ref.data();
  if (m * n * k <= 20000000)
    scalar_product(p);
  else
    vector_product(p);
  for (size_t i = 0; i < c.size(); i++)
    if (memcmp(&c[i], &ref[i], 4)) {
      fprintf(stderr, "mismatch %zu %a %a\n", i, c[i], ref[i]);
      return 1;
    }
  printf("%s,%.6f,%.6f,%.6f\n", names[__builtin_ctz(used)], cold, samples[5],
         samples.back());
}
