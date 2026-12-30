// Isolate the production short-projection scheduler from checkpoint loading.
#define TF_BENCH
#include "../../lib/runtime/tensor.mm"
#include <algorithm>
#include <time.h>

using Floats = std::vector<float>;
static double micros() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-3; }

static void sweep(Product p, Panel b, const Floats &expected, size_t limit) {
  projection_workers = limit;
  forced = limit ? Vector : 0;
  auto run = [&] {
    if (!run_panels(p, {}, b, false))
      abort();
  };
  run();
  if (memcmp(p.c, expected.data(), expected.size()*sizeof(float)))
    abort();
  double samples[11];
  for (auto &v : samples) {
    auto start = micros();
    run();
    v = micros()-start;
  }
  std::sort(samples, samples+11);
  size_t jobs = completed == Vector && short_projection(p,b) ? projection_jobs(p,b) : 1;
  printf("%zu,%zu,%zu,%s,%zu,%zu,%s,%.3f,%.3f,%.3f,%.3f\n",
         p.m,p.k,p.n,b.bf16 ? "bf16" : "fp32",limit,jobs,names[__builtin_ctz(completed)],
         samples[5],samples[10],b.bytes/(samples[5]*1e3),2.*p.m*p.n*p.k/(samples[5]*1e3));
}

static void shape(size_t k, size_t n, bool bf16) {
  size_t width = bf16 ? 8 : 16;
  size_t bytes = k*n*width/4;
  Floats w(k*n);
  std::vector<uint16_t> codes(bf16 ? k*n : 0);
  for (size_t i = 0; i < w.size(); ++i) {
    w[i] = float(rand()) / float(RAND_MAX) - .5f;
    if (bf16) {
      uint32_t bits;
      memcpy(&bits,&w[i],4);
      codes[i] = bits >> 16;
      bits &= 0xffff0000u;
      memcpy(&w[i],&bits,4);
    }
  }
  auto base = bf16 ? (const uint8_t *)codes.data() : (const uint8_t *)w.data();
  Panel b = {base,bytes,width,n,k,bf16};
  for (size_t m : {1,2,4,8,16,64,128,256}) {
    if (n > 4096 && m != 1) break;
    Floats x(m*k), y(m*n), oracle(m*n);
    for (auto &v : x)
      v = float(rand()) / float(RAND_MAX) - .5f;
    Product p = {x.data(),w.data(),nullptr,oracle.data(),m,n,k,k,n,n,false};
    scalar_product(p);
    p.c = y.data();
    sweep(p,b,oracle,0);
    if (m <= 4 && short_projection(p,b)) {
      size_t jobs = projection_jobs(p,b);
      for (size_t limit = 1; limit <= jobs; ++limit)
        sweep(p,b,oracle,limit);
    }
  }
}

int main() {
  ensure_detected();
  puts("m,k,n,format,worker_cap,stripe_jobs,backend,p50_us,p95_us,logical_GB_s,useful_GFLOP_s");
  size_t k,n,bf16;
  while (scanf("%zu%zu%zu",&k,&n,&bf16) == 3) {
    if (!k || !n || n%4 || n>150000 || k>4096) return 1;
    shape(k,n,bf16);
  }
}
