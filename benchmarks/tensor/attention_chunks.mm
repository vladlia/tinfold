// Validate every output against a materialized score matrix, then time a
// single layer at the end of each model's full cache. Oracle storage is
// excluded from reported kernel scratch.
#define TF_BENCH
#define TF_TENSOR_TEST
#include "../../lib/runtime/tensor.mm"
#include <time.h>

using Buffer = std::vector<float>;

static Buffer reference(const Attention &a) {
  Buffer scores(a.rows * a.heads * a.positions()),
      out(a.rows * a.heads * a.width);
  for (size_t r = 0; r < a.rows; ++r) {
    size_t n = a.start + r + 1;
    for (size_t h = 0; h < a.heads; ++h) {
      size_t i = r * a.heads + h, base = (h / a.group()) * a.width;
      float *row = scores.data() + i * a.positions();
      for (size_t p = 0; p < n; ++p)
        for (size_t j = 0; j < a.width; ++j)
          row[p] = fmaf(a.q[i * a.width + j],
                        a.keys[p * a.key_stride + base + j], row[p]);
      normalize_scores(row, n, a.scale);
      for (size_t j = 0; j < a.width; ++j) {
        float acc = 0;
        for (size_t p = 0; p < n; ++p)
          acc = fmaf(row[p], a.values[p * a.value_stride + base + j], acc);
        out[i * a.width + j] = acc;
      }
    }
  }
  return out;
}

static void evaluate(const char *model, size_t rows, size_t heads, size_t kv,
                     size_t width, size_t n, bool shared) {
  size_t count = rows * heads * width,
         scratch = std::min(rows, size_t(2)) * heads * n;
  Buffer q(count), k(n * kv * width), v(shared ? 0 : k.size()),
      work(count + scratch);
  for (auto buf : {&q, &k, &v})
    for (auto &x : *buf)
      x = float(int(rand() % 257) - 128) / 256.f;
  Attention a{q.data(),
              k.data(),
              shared ? k.data() : v.data(),
              work.data(),
              work.data() + count,
              rows,
              heads,
              kv,
              width,
              n - rows,
              1.f / sqrtf(float(width))};
  auto want = reference(a);
  Slice src[] = {{q.data(), count},
                 {k.data(), k.size()},
                 {shared ? k.data() : v.data(), k.size()}};
  Slice dst{work.data(), work.size()};
  size_t d[10] = {rows, heads, kv, width, n - rows, 0, attention_op};
  for (auto backend : {Unavailable, Scalar, Vector, Matrix, GPU}) {
    if (backend && !(available & backend))
      continue;
    forced = backend;
    double times[6];
    for (auto &us : times) {
      auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      if (run_attention(src, dst, d))
        abort();
      us = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) * 1e-3;
      if (memcmp(want.data(), work.data(), count * sizeof(float)))
        abort();
    }
    std::sort(times + 1, times + 6);
    printf("%s,%zu,%zu,%s,%s,%zu,%.3f,%.2f\n", model, n, rows,
           backend ? names[__builtin_ctz(backend)] : "auto",
           names[__builtin_ctz(completed)], scratch * sizeof(float), times[3],
           rows * 1e6 / times[3]);
  }
}

int main() {
  ensure_detected();
  puts("model,positions,rows,policy,backend,score_bytes,median_us,rows_per_"
       "second");
  char model[64];
  size_t h, kv, w, capacity, shared;
  while (scanf("%63s%zu%zu%zu%zu%zu", model, &h, &kv, &w, &capacity, &shared) ==
         6) {
    if (!h || h > 128 || !kv || h % kv || !w || w > 512 || capacity < 128 ||
        capacity > 65536)
      return 1;
    for (size_t r : {1, 3, 16})
      evaluate(model, r, h, kv, w, capacity, shared);
  }
}
