#import <Metal/Metal.h>
#include <initializer_list>
#include <memory>
#include <pthread.h>

#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>

typedef id<MTLBuffer> DeviceBuffer;
#define TF_POOL @autoreleasepool

static id<MTLDevice> device;
#include "tensor-pages.h"
#include "tensor-staging.h"
static id<MTLLibrary> library;
static id<MTLCommandQueue> queue;
static id<MTLComputePipelineState> pipeline;
static id<MTLBuffer> buffers[4];
static pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;
static void prepare_device(void) {
  device = MTLCreateSystemDefaultDevice();
  if (!device)
    return;
  unsigned long size = 0;
#ifdef TF_TENSOR_SHARED
  auto bytes =
      getsectiondata(&_mh_dylib_header, "__TEXT", "__tfmetal", &size);
#else
  auto bytes =
      getsectiondata(&_mh_execute_header, "__TEXT", "__tfmetal", &size);
#endif
  if (!bytes || !size)
    return;
  auto data = dispatch_data_create(bytes, size, NULL,
                                   ^{
                                   });
  NSError *error = nil;
  library = [device newLibraryWithData:data error:&error];
  if (library)
    pipeline = [device
        newComputePipelineStateWithFunction:[library
                                                newFunctionWithName:@"product"]
                                      error:&error];
#ifdef TF_TENSOR_TEST
  if (error)
    NSLog(@"%@", error);
#endif
  queue = [device newCommandQueue];
}
static bool ensure_device() {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, prepare_device);
  return pipeline && queue;
}
static bool shared_memory() { return device.hasUnifiedMemory; }
static id<MTLBuffer> new_buffer(size_t bytes) {
  return [device newBufferWithLength:bytes
                             options:MTLResourceStorageModeShared];
}
static size_t max_buffer_bytes() { return device.maxBufferLength; }
static size_t working_set_bytes() { return device.recommendedMaxWorkingSetSize; }
static void *buffer_bytes(id<MTLBuffer> buffer) { return buffer.contents; }
static id<MTLComputePipelineState> load_pipeline(NSString *name) {
  id<MTLFunction> f = [library newFunctionWithName:name];
  return f ? [device newComputePipelineStateWithFunction:f error:nil] : nil;
}

// Called under gpu_lock after device setup. Only complete aligned tiles
// use the cooperative shader. The ordinary pipelines cover all tails.
static id<MTLComputePipelineState> gemm_pipeline(size_t m, size_t n, size_t k,
                                                 bool bf16) {
  if (!m || !n || !k || m % 32 || n % 32 || k % 8)
    return nil;
  static id<MTLComputePipelineState> tiles[2];
  if (!tiles[bf16])
    tiles[bf16] =
        load_pipeline(bf16 ? @"tiled_bf16_product" : @"tiled_product");
  auto pipe = tiles[bf16];
  return pipe.maxTotalThreadsPerThreadgroup >= 64 &&
                 pipe.staticThreadgroupMemoryLength <=
                     device.maxThreadgroupMemoryLength
             ? pipe
             : nil;
}

static void dispatch_gemm(id<MTLComputeCommandEncoder> enc, size_t m,
                          size_t n) {
  [enc dispatchThreadgroups:MTLSizeMake(n / 32, m / 32, 1)
      threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
}

static bool encode_product(id<MTLCommandBuffer> cmd, Product p,
                           id<MTLBuffer> const *bound,
                           const size_t *offsets = nullptr,
                           id<MTLBuffer> rejection = nil) {
  id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  auto tile = gemm_pipeline(p.m, p.n, p.k, false);
  [enc setComputePipelineState:tile ?: pipeline];
  for (int i = 0; i < 4; i++)
    [enc setBuffer:(i == 2 && !p.bias) ? bound[0] : bound[i]
            offset:offsets ? offsets[i] : 0 atIndex:i];
  uint32_t dims[] = {(uint32_t)p.m, (uint32_t)p.n, (uint32_t)p.k,
                     p.bias != NULL, p.relu};
  [enc setBytes:dims length:sizeof dims atIndex:4];
#ifndef TF_NO_RESIDENT
  // The previous encoder publishes the validation result before this
  // dispatch. A rejected intermediate must leave the second output intact.
  uint32_t zero = 0;
  if (rejection)
    [enc setBuffer:rejection offset:0 atIndex:5];
  else
    [enc setBytes:&zero length:sizeof zero atIndex:5];
#endif
  if (tile)
    dispatch_gemm(enc, p.m, p.n);
  else
    [enc dispatchThreads:MTLSizeMake((p.n + 3) / 4, (p.m + 3) / 4, 1)
        threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
  [enc endEncoding];
  return true;
}

static bool submit_product(Product p, id<MTLBuffer> const *bound,
                           const size_t *offsets = nullptr,
                           const size_t *scratch = nullptr) {
  id<MTLCommandBuffer> cmd = [queue commandBuffer];
  if (!encode_product(cmd, p, bound, offsets))
    return false;
  [cmd commit];
  // Direct inputs are read-only until completion. Overlap their FP32
  // checks with device work. Preflight excluded output aliasing, so a
  // rejected result can be overwritten in full by the CPU before return.
  bool valid = true;
  if (scratch) {
    if (!scratch[0])
      valid = stage(nullptr, p.a, p.sa, p.m, p.k);
    if (!scratch[1] && (p.b != p.a || p.n != p.m || scratch[0]))
      valid = valid && stage(nullptr, p.b, p.sb, p.k, p.n);
  }
  [cmd waitUntilCompleted];
  return valid && cmd.status == MTLCommandBufferStatusCompleted;
}

// One spare set, shared by synchronous hybrid submissions under gpu_lock.
// Only fully overwritten buffers are eligible. Drop these with staging.
struct RecurrentStaging {
  struct Pair {
    id<MTLBuffer> state, history;
  };
  std::unique_ptr<Pair[]> slots;
  size_t scans = 0, hk = 0, hv = 0, bytes = 0;
};
static RecurrentStaging recurrent_staging;
#include "tensor-retention.h"
static size_t pending_output;
static void clear_staging() {
  retention.reset();
  recurrent_staging = {};
  for (auto &buffer : buffers)
    buffer = nil;
  staging.used = pending_output;
}
static bool reserve_sizes(const size_t sizes[4]) {
  size_t room = staging.limit - pending_output;
  size_t spare = staging.limit - staging.used;
  bool evict = false;
  for (int i = 0; i < 4; i++) {
    if (sizes[i] > room / sizeof(float))
      return false;
    size_t bytes = sizes[i] * sizeof(float);
    room -= bytes;
    size_t old = buffers[i].length;
    if (bytes > old) {
      if (bytes - old > spare)
        evict = true;
      else
        spare -= bytes - old;
    }
  }
  if (evict)
    clear_staging();
  if (!ensure_device())
    return false;

  for (int i = 0; i < 4; i++) {
    if (!sizes[i])
      continue;
    size_t bytes = sizes[i] * sizeof(float);
    if (buffers[i].length < bytes) {
      staging.used -= buffers[i].length;
      buffers[i] = nil;
      id<MTLBuffer> larger =
          [device newBufferWithLength:bytes
                              options:MTLResourceStorageModeShared];
      if (!larger)
        return false;
      buffers[i] = larger;
      staging.add(bytes);
    }
    if (!buffers[i])
      return false;
  }
  retention.record(sizes);
  return true;
}

static bool reserve_gpu(size_t m, size_t n, size_t k, bool bias = true) {
  size_t sizes[] = {m * k, n * k, bias ? n : 0, m * n};
  return reserve_sizes(sizes);
}
// The worker retains dimensions only. Coalesce repeated hints and keep at
// most one queued worker. Execution and reservation share the buffer lock.
static pthread_mutex_t hint_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hint_done = PTHREAD_COND_INITIALIZER;
static size_t requested[4];
static bool warming;
static size_t requested_side;
static void wait_prepared() {
  pthread_mutex_lock(&hint_lock);
  while (__atomic_load_n(&warming, __ATOMIC_ACQUIRE))
    pthread_cond_wait(&hint_done, &hint_lock);
  pthread_mutex_unlock(&hint_lock);
}
// Bounded even for very large hints. Scratch is private to the locked
// staging path. Resident tensors and caller data never participate.
static void prime_gpu(size_t side) {
  static size_t primed_side;
  if (side <= primed_side)
    return;
  Product sample = {};
  sample.m = sample.n = sample.k = side;
  for (int i = 0; i < 2; i++)
    memset(buffers[i].contents, 0, side * side * sizeof(float));
  for (int i = 0; i < 3; i++)
    if (!submit_product(sample, buffers))
      return;
  primed_side = side;
}
#ifdef TF_BENCH
static uint64_t ready_ns;
#endif
static bool reserve_for_plan(size_t m, size_t n, size_t k) {
  @autoreleasepool {
    pthread_mutex_lock(&gpu_lock);
    bool ok = reserve_gpu(m, n, k);
    pthread_mutex_unlock(&gpu_lock);
    return ok;
  }
}
static void warm_worker(void *) {
  pthread_mutex_lock(&hint_lock);
  while (requested[0]) {
    size_t sizes[4];
    memcpy(sizes, requested, sizeof sizes);
    memset(requested, 0, sizeof requested);
    size_t side = requested_side;
    requested_side = 0;
    pthread_mutex_unlock(&hint_lock);
    @autoreleasepool {
      pthread_mutex_lock(&gpu_lock);
      if (reserve_sizes(sizes))
        prime_gpu(side);
      pthread_mutex_unlock(&gpu_lock);
    }
    pthread_mutex_lock(&hint_lock);
  }
#ifdef TF_BENCH
  ready_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#endif
  __atomic_store_n(&warming, false, __ATOMIC_RELEASE);
  pthread_cond_broadcast(&hint_done);
  pthread_mutex_unlock(&hint_lock);
}
static void warm_gpu(size_t m, size_t n, size_t k, bool bias, bool full) {
  size_t sizes[] = {m * k, n * k, bias ? n : 0, m * n};
  pthread_mutex_lock(&hint_lock);
  for (int i = 0; i < 4; i++)
    if (requested[i] < sizes[i])
      requested[i] = sizes[i];
  if (full) {
    size_t side = 1536;
    for (size_t d : {m, n, k})
      if (d < side)
        side = d;
    if (side > requested_side)
      requested_side = side;
  }
  if (!__atomic_exchange_n(&warming, true, __ATOMIC_ACQ_REL))
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                     nullptr, warm_worker);
  pthread_mutex_unlock(&hint_lock);
}
#ifdef TF_BENCH
static thread_local unsigned direct_mask;
#endif
static bool gpu_run(Product p, bool strict) {
  if (!ensure_device())
    return false;
  size_t offsets[4] = {};
  size_t scratch[4] = {p.m * p.k, p.n * p.k, p.bias ? p.n : 0, p.m * p.n};
  id<MTLBuffer> bound[4] = {nil, nil, nil, nil};
  if (device.hasUnifiedMemory) {
    if (p.sa == p.k)
      bound[0] = bind_pages(p.a, scratch[0], offsets[0]);
    if (p.sb == p.n)
      bound[1] = bind_pages(p.b, scratch[1], offsets[1]);
    if (p.bias)
      bound[2] = bind_pages(p.bias, p.n, offsets[2]);
    if (p.sc == p.n)
      bound[3] = bind_pages(p.c, scratch[3], offsets[3]);
  }
  for (int i = 0; i < 4; i++)
    if (bound[i])
      scratch[i] = 0;
  if (!reserve_sizes(scratch))
    return false;
  // Ordinary views are mutable between calls. Validate current bits on
  // every dispatch, fusing the scan with any unavoidable staging copy.
  if ((!bound[0] &&
       !stage((float *)buffers[0].contents, p.a, p.sa, p.m, p.k)) ||
      (!bound[1] &&
       !stage((float *)buffers[1].contents, p.b, p.sb, p.k, p.n)) ||
      (p.bias && !stage(bound[2] ? nullptr : (float *)buffers[2].contents,
                        p.bias, p.n, 1, p.n)))
    return false;
  for (int i = 0; i < 4; i++)
    if (!bound[i])
      bound[i] = buffers[i];
  if (strict &&
      ((bound[0] && !scratch[0] && !stage(nullptr, p.a, p.sa, p.m, p.k)) ||
       (bound[1] && !scratch[1] && !stage(nullptr, p.b, p.sb, p.k, p.n))))
    return false;
  if (!submit_product(p, bound, offsets, strict ? nullptr : scratch))
    return false;
  if (scratch[3])
    copy_rows(p.c, p.sc, (float *)buffers[3].contents, p.n, p.m, p.n);
#ifndef TF_BENCH
  if (trace & 2) {
#endif
    unsigned mask = 0;
    for (int i = 0; i < 4; i++)
      if (!scratch[i] && (i != 2 || p.bias))
        mask |= 1u << i;
#ifdef TF_BENCH
    direct_mask = mask;
#else
  fprintf(stderr, "tensor shared=%u\n", mask);
}
#endif
    return true;
  }
  static bool gpu_product(Product p, bool strict) {
    @autoreleasepool {
      pthread_mutex_lock(&gpu_lock);
      bool ok = gpu_run(p, strict);
      pthread_mutex_unlock(&gpu_lock);
      return ok;
    }
  }
