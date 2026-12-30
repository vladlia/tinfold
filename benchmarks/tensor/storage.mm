// Benchmark the native descriptor ABI used by the Tinfold library.
#include <time.h>
#include <unistd.h>
#define TF_BENCH
#define TF_TENSOR_TEST
#include "../../lib/runtime/tensor.mm"
#include <algorithm>
#include <vector>

static double now() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-6; }

// Mirror a fresh Tinfold arena allocation for eligible matrices. The
// staged control uses ordinary allocations with the same initialization.
struct Host {
  size_t count;
  bool mapped;
  float *ptr;
  Host(size_t count, bool automatic)
      : count(count), mapped(automatic && count * sizeof(float) >= 65536) {
    ptr = mapped ? (float *)tf_tensor_pages_alloc(count * sizeof(float) + 32)
                 : new float[count];
    if (!ptr)
      exit(1);
    memset(ptr, 0, count * sizeof(float));
  }
  Host(const Host &) = delete;
  ~Host() {
    if (mapped) {
      if (!tf_tensor_pages_release(ptr))
        exit(1);
    } else
      delete[] ptr;
  }
  float *data() { return ptr; }
  size_t size() { return count; }
  float *begin() { return ptr; }
  float *end() { return ptr + count; }
};

struct Inputs {
  size_t n;
  Host a, b, bias, c;
  Slice src[3], dst;
  size_t op[10];
  Inputs(size_t n, bool automatic)
      : n(n), a(n * n, automatic), b(n * n, automatic), bias(n, automatic),
        c(n * n, automatic), src{{a.data(), a.size()},
                                 {b.data(), b.size()},
                                 {bias.data(), bias.size()}},
        dst{c.data(), c.size()}, op{n, n, n, n, n, n, 3, 0, 0, 0} {}
  void populate() {
    srand(12);
    for (auto buf : {&a, &b, &bias})
      for (auto &x : *buf)
        x = float(rand()) / float(RAND_MAX) - 0.5f;
  }
  size_t request(size_t code, size_t x = 0, size_t y = 0, Slice input = {}) {
    size_t d[10] = {x, y, 0, 0, 0, 0, code};
    Slice s[3] = {input};
    return tf_tensor_product(s, &dst, d);
  }
  void upload() {
    op[0] = request(9, n, n, src[0]);
    op[1] = request(9, n, n, src[1]);
    op[2] = request(10, n, n);
    op[3] = request(9, 1, n, src[2]);
    op[6] = 14;
    for (int i = 0; i < 4; i++)
      if (!op[i])
        exit(1);
  }
  void run() {
    if (tf_tensor_product(src, &dst, op))
      exit(1);
  }
  void download() {
    if (request(11, op[2]))
      exit(1);
  }
  void release() {
    for (int i = 0; i < 4; i++)
      if (request(12, op[i]))
        exit(1);
    if (!residents.empty())
      exit(1);
  }
  void check_binding() {
    // The allocation includes 32 metadata bytes and page rounding.
    // Reject unaligned views and ranges reaching into the page padding.
    size_t offset = 0;
    auto base = bind_pages(a.data(), a.size(), offset);
    if (!base || offset != 0 ||
        bind_pages(a.data() + 4, a.size() - 4, offset) != base ||
        offset != 16 || bind_pages(a.data() + 1, a.size() - 1, offset) ||
        bind_pages(a.data(), a.size() + 9, offset))
      exit(1);
  }
  void check(const std::vector<float> &first) {
    std::vector<float> ref(n * n);
    Product p = {a.data(), b.data(), bias.data(), ref.data(), n,   n,
                 n,        n,        n,           n,          true};
    if (n <= 128)
      scalar_product(p);
    else
      vector_product(p);
    if (memcmp(ref.data(), first.data(), c.size() * 4) ||
        memcmp(ref.data(), c.data(), c.size() * 4)) {
      fprintf(stderr, "incorrect first or repeated result\n");
      exit(1);
    }
  }
};

int main(int argc, char **argv) {
  if (argc != 4)
    return 1;
  size_t n = atoi(argv[1]), level = atoi(argv[2]);
  bool resident = atoi(argv[3]) == 1, automatic = atoi(argv[3]) == 2;
  double allocation = now();
  Inputs io(n, automatic);
  allocation = now() - allocation;
  io.populate();
  size_t setup[10] = {n, n, n, 0, 0, 0, size_t(level == 2 ? 7 : 5)};
  double start = now();
  if (level && !tf_tensor_product(io.src, &io.dst, setup))
    return 1;
  double submitted = level ? now() : start;
  while (__atomic_load_n(&warming, __ATOMIC_ACQUIRE))
    usleep(50);
  double ready = ready_ns ? ready_ns * 1e-6 : submitted;
  double before = now();
  if (resident)
    io.upload();
  double uploaded = resident ? now() : before;
  io.run();
  double end = now();
  Backend first_backend = completed;
  if (resident)
    io.download();
  double visible = resident ? now() : end;
  if (first_backend == GPU && automatic && n >= 128 &&
      (direct_mask & 11) != 11) {
    fprintf(stderr, "unexpected staging: %u\n", direct_mask);
    return 1;
  }
  std::vector<float> first(io.c.begin(), io.c.end());
  std::vector<double> samples;
  int reps = std::clamp(int(3000000 / (n * n * n)), 1, 200);
  int batches = first_backend == Scalar && n >= 1024 ? 3 : 11;
  for (int i = 0; i < batches; i++) {
    double t = now();
    for (int j = 0; j < reps; j++)
      io.run();
    samples.push_back((now() - t) / reps);
  }
  std::sort(samples.begin(), samples.end());
  if (resident) {
    io.download();
    io.release();
  }
  io.check(first);
  if (automatic && first_backend == GPU && io.a.mapped)
    io.check_binding();
  printf("%s,%s,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%d,%.6f,%u\n",
         names[__builtin_ctz(first_backend)], names[__builtin_ctz(completed)],
         submitted - start, ready - start, uploaded - before, end - uploaded,
         visible - end, visible - start, samples[batches / 2], batches,
         allocation, direct_mask);
}
