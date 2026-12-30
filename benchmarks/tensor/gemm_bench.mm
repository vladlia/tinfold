// Compare production Metal entry points without host staging or policy changes.
// Build with run.build("gemm_bench") from benchmarks/tensor/run.py.
#define TF_BENCH
#include "../../lib/runtime/tensor.mm"
#include <algorithm>
#include <array>
#include <cmath>
#include <random>
#include <vector>

struct GemmSample {
  unsigned m, n, k;
  bool bf;
  id<MTLBuffer> a, b, c, status;

  id<MTLBuffer> allocate(size_t bytes) {
    return [device newBufferWithLength:bytes
                               options:MTLResourceStorageModeShared];
  }
  void prepare() {
    a = allocate(4 * m * k);
    b = allocate((bf ? 2 : 4) * n * k);
    c = allocate(4 * m * n);
    status = allocate(4);
    if (!a || !b || !c || !status)
      abort();
    std::mt19937 gen(41);
    std::uniform_real_distribution<float> real(-1, 1);
    for (unsigned i = 0; i < m * k; i++)
      ((float *)a.contents)[i] = real(gen);
    for (unsigned i = 0; i < n * k; i++) {
      if (bf)
        ((uint16_t *)b.contents)[i] =
            (gen() % 1000 + 0x3d00) | ((gen() & 1) << 15);
      else
        ((float *)b.contents)[i] = real(gen);
    }
  }

  double time_product(id<MTLComputePipelineState> pipe, bool tiled) {
    auto cmd = [queue commandBuffer];
    auto enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipe];
    [enc setBuffer:a offset:0 atIndex:0];
    [enc setBuffer:b offset:0 atIndex:1];
    if (!bf)
      [enc setBuffer:b offset:0 atIndex:2]; // FP32 bias
    unsigned dims[] = {m, n, k, 1, bf ? 0u : 1u};  // Linear BF16 or fused FP32 ReLU.
    unsigned dst = bf ? 2 : 3;
    [enc setBuffer:c offset:0 atIndex:dst];
    [enc setBytes:dims length:sizeof dims atIndex:dst + 1];
    [enc setBuffer:status offset:0 atIndex:dst + 2];
    unsigned reps = std::clamp(unsigned(8e8 / (double(m) * n * k)), 2u, 12u);
    for (unsigned i = 0; i < reps; i++) {
      if (tiled)
        dispatch_gemm(enc, m, n);
      else
        [enc dispatchThreads:MTLSizeMake(n / 4, m / 4, 1)
            threadsPerThreadgroup:bf ? MTLSizeMake(pipe.threadExecutionWidth, 1,
                                                   1)
                                     : MTLSizeMake(8, 8, 1)];
    }
    [enc endEncoding];
    if (!row_submit(cmd) || *(uint32_t *)status.contents)
      abort();
    return 1e6 * (cmd.GPUEndTime - cmd.GPUStartTime) / reps;
  }

  float matrix_error(const std::vector<float> &ref) const {
    auto actual = static_cast<const float *>(c.contents);
    float error = 0;
    for (size_t i = 0; i < ref.size(); ++i) {
      float delta = std::abs(actual[i] - ref[i]);
      if (!std::isfinite(delta) || delta > 1e-4f * (1 + std::abs(ref[i])))
        abort();
      error = std::max(error, delta);
    }
    return error;
  }

  void run() {
    auto tile = gemm_pipeline(m, n, k, bf);
    auto base = bf ? load_pipeline(@"resident_bf16_product") : pipeline;
    if (!base || !tile) {
      fprintf(stderr, "GEMM pipeline unavailable\n");
      exit(2);
    }
    prepare();
    std::vector<float> ref(m * n);
    auto matrix = bf ? block_matrix_pipeline(m, n, k) : nil;
    id<MTLComputePipelineState> pipes[] = {base, tile, matrix};
    int count = matrix ? 3 : 2;
    std::vector<double> times[3];
    float error = 0;
    for (int trial = 0; trial < 6; trial++)
      for (int j = 0; j < count; j++)
        @autoreleasepool {
          int index = (trial + j) % count;
          double us = time_product(pipes[index], index != 0);
          if (!trial && !j)
            memcpy(ref.data(), c.contents, m * n * 4);
          else if (index == 2)
            error = std::max(error, matrix_error(ref));
          else if (memcmp(ref.data(), c.contents, m * n * 4))
            abort();
          if (trial)
            times[index].push_back(us);
        }
    for (auto &t : times)
      std::sort(t.begin(), t.end());
    size_t terms = size_t(m) * n * k;
    size_t bytes = terms * (bf ? 6 : 8);
    printf("%s,%u,%u,%u,%.2f,%.2f,%zu,%zu", bf ? "bf16" : "fp32", m, n, k,
           times[0][2], times[1][2], bytes / 4, bytes / 32);
    if (matrix)
      printf(",%.2f,%g\n", times[2][2], error);
    else
      puts(",,");
  }
};

int main() {
  @autoreleasepool {
    if (!ensure_device())
      return 2;
    puts("rhs,m,n,k,baseline_us,tiled_us,baseline_operand_bytes,tiled_operand_"
         "bytes,mma_us,mma_max_abs");
    for (auto [m, n, k] :
         std::initializer_list<std::array<unsigned, 3>>{{256, 576, 576},
                                                        {256, 192, 576},
                                                        {256, 1536, 576},
                                                        {256, 576, 1536},
                                                        {128, 768, 1024},
                                                        {64, 2048, 768},
                                                        {512, 1024, 1024},
                                                        {1024, 1024, 1024}})
      for (bool bf : {true, false})
        @autoreleasepool {
          GemmSample{m, n, k, bf}.run();
        }
  }
}
