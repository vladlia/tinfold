// Independent one-thread FP32 layout experiment. Compile with -O3 -std=c++17.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using Buffer = std::vector<float>;
using Clock = std::chrono::steady_clock;
using Vector = float __attribute__((ext_vector_type(4)));

static double elapsed(Clock::time_point start) {
  return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

struct Problem {
  size_t n, k;
  Buffer x, w, result, reference;
  explicit Problem(size_t n, size_t k)
      : n(n), k(k), x(k), w(n*k), result(n), reference(n) {
    for (auto buf : {&x, &w})
      for (auto &v : *buf)
        v = float(rand()) / float(RAND_MAX) - 0.5f;
    for (size_t j = 0; j < n; ++j)
      for (size_t d = 0; d < k; ++d)
        reference[j] = std::fma(w[j*k+d], x[d], reference[j]);
  }
  size_t winner = 0;
  template<class F>
  void measure(const char *layout, size_t unroll, size_t bytes, double init, F run) {
    bool greedy = strcmp(layout,"greedy") == 0;
    const auto want = size_t(std::max_element(reference.begin(),reference.end()) - reference.begin());
    double samples[10];
    for (auto &time : samples) {
      auto start = Clock::now();
      run();
      time = elapsed(start);
      if (greedy ? winner != want : memcmp(reference.data(), result.data(), n*sizeof(float)) != 0)
        abort();
    }
    std::sort(samples+1, samples+10);
    printf("%zu,%zu,%s,%zu,%zu,%.3f,%.3f,%.3f\n", k,n,layout,unroll,bytes,init,samples[0],samples[5]);
  }
  void direct() {
    measure("checkpoint",0,0,0,[&] {
      for (size_t j = 0; j < n; j += 8) {
        float sums[8] = {};
        size_t count = std::min(n-j,size_t(8));
        for (size_t d = 0; d < k; ++d)
          for (size_t r = 0; r < count; ++r)
            sums[r] = std::fma(w[(j+r)*k+d], x[d], sums[r]);
        memcpy(result.data()+j,sums,count*sizeof(float));
      }
    });
  }
  template<size_t U, bool DepthMajor = false, bool Greedy = false> void packed() {
    constexpr size_t lanes = sizeof(Vector)/sizeof(float), width = U*lanes;
    const size_t panels = (n+width-1)/width;
    auto offset = [&](size_t j, size_t d) {
      return (DepthMajor ? d*panels+j : j*k+d)*U;
    };
    auto start = Clock::now();
    std::vector<Vector> storage(panels*k*U);
    for (size_t j = 0; j < panels; ++j)
      for (size_t d = 0; d < k; ++d)
        for (size_t r = 0; r < width && j*width+r < n; ++r)
          storage[offset(j,d)+r/lanes][r%lanes] = w[(j*width+r)*k+d];
    measure(Greedy ? "greedy" : DepthMajor ? "depth" : "panel",U,
            storage.size()*sizeof(Vector),elapsed(start),[&] {
      float best = -INFINITY;
      winner = 0;
      for (size_t j = 0; j < panels; ++j) {
        Vector sums[U] = {};
        for (size_t d = 0; d < k; ++d)
          for (size_t r = 0; r < U; ++r)
            sums[r] = __builtin_elementwise_fma(storage[offset(j,d)+r],Vector(x[d]),sums[r]);
        if constexpr (Greedy) {
          for (size_t r = 0; r < width && j*width+r < n; ++r) {
            float value = sums[r/lanes][r%lanes];
            if (value > best) {
              best = value;
              winner = j*width+r;
            }
          }
        } else {
          memcpy(result.data()+j*width,sums,std::min(width,n-j*width)*sizeof(float));
        }
      }
    });
  }
};

int main() {
  size_t k,n;
  puts("k,n,layout,unroll,extra_bytes,init_us,first_us,repeat_us");
  while (scanf("%zu%zu",&k,&n) == 2) {
    if (!k || !n || k > 4096 || n > 150000) return 1;
    Problem p(n,k);
    p.direct();
    p.packed<1,true>();
    p.packed<1>();
    p.packed<2>();
    p.packed<3>();
    p.packed<4>();
    if (n > 4096) p.packed<4,false,true>();
  }
}
