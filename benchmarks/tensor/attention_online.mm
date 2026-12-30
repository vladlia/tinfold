// Numerical experiment only. Use the same dot and exp as the ordered path.
#define TF_BENCH
#include "../../lib/runtime/tensor.mm"
#include <time.h>

static void online(const Attention &a, float *out) {
  for (size_t h = 0; h < a.heads; ++h) {
    auto y = out + h * a.width;
    std::fill_n(y, a.width, 0.f);
    float high = -INFINITY, total = 0;
    for (size_t p = 0; p < a.positions(); ++p) {
      size_t offset = p * a.stride() + (h / a.group()) * a.width;
      float score;
      score_tile<1>(a.q + h * a.width, a.keys + offset, a.stride(), a.width,
                    &score);
      score *= a.scale;
      float next = std::max(high, score);
      float factor = shifted_exp(high - next),
            weight = shifted_exp(score - next);
      total = fmaf(total, factor, weight);
      for (size_t j = 0; j < a.width; ++j)
        y[j] = fmaf(weight, a.values[offset + j], factor * y[j]);
      high = next;
    }
    for (size_t j = 0; j < a.width; ++j)
      y[j] /= total;
  }
}

static void compare(const char *model, size_t heads, size_t kv, size_t width,
                    size_t n, bool shared) {
  std::vector<float> q(heads * width), keys(n * kv * width),
      values(shared ? 0 : keys.size());
  for (auto data : {&q, &keys, &values})
    for (auto &x : *data)
      x = float(rand()) / float(RAND_MAX) - .5f;
  std::vector<float> y(q.size()), ref(q.size()), scores(n * heads);
  Attention a{q.data(),
              keys.data(),
              shared ? keys.data() : values.data(),
              ref.data(),
              scores.data(),
              1,
              heads,
              kv,
              width,
              n - 1,
              1.f / sqrtf(float(width))};
  double times[2][9];
  for (int i = 0; i < 9; ++i)
    for (int j = 0; j < 2; ++j) {
      int mode = (j + i) % 2;
      auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      if (mode)
        online(a, y.data());
      else
        attention_cpu(a, Scalar);
      times[mode][i] = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) * 1e-3;
    }
  for (auto &samples : times)
    std::sort(samples, samples + 9);
  float error = 0;
  size_t changed = 0;
  for (size_t i = 0; i < y.size(); ++i) {
    if (!isfinite(y[i]) || !isfinite(ref[i]))
      abort();
    error = std::max(error, fabsf(y[i] - ref[i]));
    changed += y[i] != ref[i];
  }
  printf("%s,%zu,%zu,%zu,%zu,%.3f,%.3f,%zu,%zu,%.9g\n", model, heads, kv, width,
         n, times[0][4], times[1][4], changed, y.size(), error);
}

int main() {
  puts("model,heads,kv_heads,width,positions,ordered_us,online_us,changed,"
       "elements,"
       "max_abs_error");
  char model[64];
  size_t h, kv, w, capacity, shared;
  while (scanf("%63s%zu%zu%zu%zu%zu", model, &h, &kv, &w, &capacity, &shared) ==
         6) {
    if (!h || h > 128 || !kv || h % kv || !w || w > 512 || capacity < 128 ||
        capacity > 65536)
      return 1;
    for (size_t n : {size_t(128), capacity / 2, capacity})
      compare(model, h, kv, w, n, shared);
  }
}
