// The tensor runtime. tensor.mm builds it with Metal and tensor-cpu.cpp without.
#include "tensor-kernels.h"
#include "tensor-policy.h"

#if defined(TF_TENSOR_SHARED) && !TF_METAL
static uint64_t (*tf_host_simd_tier)(void);
static uint64_t (*tf_host_cpu_count)(void);
extern "C" void tf_tensor_lib_init(uint64_t (*tier)(void),
                                   uint64_t (*cpus)(void)) {
  tf_host_simd_tier = tier;
  tf_host_cpu_count = cpus;
}
extern "C" uint64_t tf_simd_tier(void) {
  return tf_host_simd_tier ? tf_host_simd_tier() : 0;
}
extern "C" uint64_t tf_cpu_count(void) {
  return tf_host_cpu_count ? tf_host_cpu_count() : 1;
}
extern "C" void *tf_tensor_pages_alloc(size_t bytes) {
  return calloc(1, bytes ? bytes : 1);
}
extern "C" int tf_tensor_pages_release(void *base) {
  free(base);
  return 0;
}
#endif

#include "tensor-budget.h"
#if TF_METAL
#include "tensor-metal.h"
#include <sys/sysctl.h>
#else
#include "tensor-host.h"
#endif
#include <pthread.h>

// Operations that only a Metal device can run. The others have CPU paths.
#if TF_METAL && !defined(TF_NO_RESIDENT)
#define TF_DEVICE_STATE 1
#endif
#if defined(TF_DEVICE_STATE) && !defined(TF_NO_PANELS)
#define TF_DEVICE_HYBRID 1
#endif
#if defined(TF_DEVICE_HYBRID) && !defined(TF_NO_CHAIN)
#define TF_DEVICE_STACKS 1
#endif

#ifdef TF_TENSOR_TEST
static unsigned mask(const char *s, unsigned fallback) {
  if (!s)
    return fallback;
  if (!strcmp(s, "all"))
    return 15;
  if (!strcmp(s, "none"))
    return 0;
  unsigned result = 0;
  do {
    size_t n = strcspn(s, ",");
    unsigned bit = 0;
    for (int i = 0; i < 4; i++)
      if (strlen(names[i]) == n && !strncmp(names[i], s, n))
        bit = 1u << i;
    if (n == 3 && !strncmp(s, "sme", 3))
      bit = Matrix;
    if (!bit) {
      fprintf(stderr, "invalid tensor capability\n");
      exit(2);
    }
    result |= bit;
    s += n;
  } while (*s++);
  return result;
}
#endif
static void detect() {
  const char *precision = getenv("TINFOLD_TENSOR_PRODUCT_PRECISION");
  default_relaxed_products = precision && !strcmp(precision, "relaxed");
#if TF_METAL
  int flag = 0;
  size_t n = sizeof flag;
  if (!sysctlbyname("hw.optional.arm.FEAT_SME2", &flag, &n, NULL, 0) && flag)
    detected |= Matrix;
  detected |= GPU; // Device acquisition is lazy.
#endif
#ifdef TF_TENSOR_TEST
  detected &= mask(getenv("TINFOLD_TEST_TENSOR_ALLOW"), 15);
  detected &= ~mask(getenv("TINFOLD_TEST_TENSOR_DENY"), 0);
  detected |= Scalar;
  default_trace = getenv("TINFOLD_TEST_TENSOR_BINDINGS") ? 3 : 1;
  test_force = mask(getenv("TINFOLD_TEST_TENSOR_FORCE"), 0);
  if (test_force &&
      ((test_force & (test_force - 1)) || !(test_force & detected))) {
    fprintf(stderr, "unavailable tensor backend\n");
    exit(2);
  }
#endif
}
static bool gpu_work(double macs, unsigned caps) {
  return (caps & GPU) && macs >= ((caps & Matrix) ? 2147483648.0 : 134217728);
}
static Backend choose(Product p, unsigned caps) {
  double work = (double)p.m * p.n * p.k;
  if (gpu_work(work, caps) && p.k && p.m * p.n <= 1 << 26 &&
      p.m * p.k <= 1 << 26 && p.n * p.k <= 1 << 26)
    return GPU;
  if ((caps & Matrix) && p.m >= 16 && p.n >= 16 && p.k >= 16)
    return Matrix;
  if ((caps & Vector) && p.n >= 8 && p.m >= 4)
    return Vector;
  return Scalar;
}
static void ensure_detected() {
  if (available)
    return;
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, detect);
  reset_policy();
}
static bool gpu_fits(Product p) {
  return p.m && p.n && p.k && p.m * p.n <= 1 << 26 && p.m * p.k <= 1 << 26 &&
         p.n * p.k <= 1 << 26;
}
static Backend select_backend(Product p, bool scalar) {
  if (forced) {
    if ((scalar && forced != Scalar) || (forced == GPU && !gpu_fits(p)))
      return unavailable();
    return (Backend)forced;
  }
  return scalar ? Scalar : choose(p, available);
}
#include "tensor-plans.h"
// Shared with std/tensor/resident. Only the chain crosses the GPU boundary.
// Apply the product cost model once to all three ordered reductions.
static bool plan_bf16(size_t m, size_t k, size_t h, size_t n) {
  ensure_detected();
  if (!m || !k || !h || !n || !fits_matrix(m, k) || !fits_matrix(m, h) ||
      !fits_matrix(m, n) || !fits_matrix(k, h) || !fits_matrix(h, n) ||
      std::max({m * k, m * h, m * n, k * h, h * n}) > (1u << 26))
    return false;
  if (forced)
    return forced == GPU;
  return auto_batch && gpu_work(double(m) * h * (2.0 * k + n), available);
}

static Backend execute(Product p, bool scalar, size_t planned = 0,
                       DeviceBuffer const *bound = nullptr) {
  ensure_detected();
  bool strict = planned & 64;
  planned &= ~size_t(64);
  if (strict &&
      (!(planned & available) || (planned & (planned - 1)) ||
       (forced && forced != planned) || (planned == GPU && !gpu_fits(p))))
    return unavailable();
  Backend b;
  if (planned && !scalar && (planned & available) &&
      !(planned & (planned - 1)) && (planned != GPU || gpu_fits(p))) {
    b = (Backend)planned;
  } else {
    b = select_backend(p, scalar);
    if (b == GPU && __atomic_load_n(&warming, __ATOMIC_ACQUIRE)) {
      // For expensive CPU products waiting for Metal can be faster.
      Backend cpu = choose(p, available & ~GPU);
      double work = double(p.m) * p.n * p.k;
      if ((cpu == Matrix && work < 8589934592.0) ||
          (cpu == Vector && work < 1073741824.0))
        b = cpu;
    }
  }
  if (forced)
    b = select_backend(p, scalar);
  if (!b)
    return Unavailable;
  if (b == GPU && !(bound ? (bound[0] && submit_product(p, bound))
                          : gpu_product(p, strict || forced))) {
    if (strict || forced)
      return unavailable();
    if (trace & 1)
      fprintf(stderr, "tensor attempt=gpu outcome=fallback\n");
    b = choose(p, available & ~GPU);
  }
  if (b == Matrix)
    matrix_product(p);
  if (b == Vector)
    vector_product(p);
  if (b == Scalar)
    scalar_product(p);
  report_kernel(b);
  return b;
}

// Descriptors use the two-word native slice ABI `(data, len)`. Copy from
// frame slots because Tinfold makes no native struct alignment promise.
struct Slice {
  float *data;
  size_t len;
};
static bool fits(Slice s, size_t rows, size_t cols, size_t stride) {
  return stride >= cols &&
         (!rows || !cols ||
          (s.len >= cols && (rows - 1) <= (s.len - cols) / stride));
}
static bool overlap(Slice a, size_t an, Slice b, size_t bn) {
  uintptr_t x = (uintptr_t)a.data, y = (uintptr_t)b.data;
  return an && bn && (x <= y ? y - x < an * 4 : x - y < bn * 4);
}
constexpr size_t resident_row_offset = 4;
constexpr size_t resident_attention_op = Rope + resident_row_offset + 1;
constexpr size_t write_rows_op = resident_attention_op + 1;
#include "tensor-resident.h"
#include "tensor-kv-transfer.h"
#include "tensor-stack-op.h"

constexpr size_t attention_op = 275;
#include "tensor-panels.h"

#if !defined(TF_NO_CHAIN) && !defined(TF_NO_RESIDENT)
static void trim_quant_scratch();
#endif
#include "tensor-memory.h"
#ifndef TF_NO_RESIDENT
#include "tensor-batch.h"
#endif
#ifdef TF_DEVICE_STATE
#include "tensor-delta.h"
#endif
#ifdef TF_DEVICE_HYBRID
#include "tensor-hybrid.h"
#endif
#ifndef TF_NO_CHAIN
#include "tensor-prefill.h"
#include "tensor-moe-plan.h"
#include "tensor-fusion.h"
#include "tensor-attention.h"
#include "tensor-rows.h"
#ifndef TF_NO_RESIDENT
#include "tensor-resident-decoder.h"
#include "tensor-quant.h"
#if TF_METAL
#include "tensor-q4.h"
#endif
#include "gguf-experts.h"
#ifndef TF_NO_PANELS
#include "tensor-resident-bf16.h"
#endif
#ifdef TF_DEVICE_STACKS
#include "tensor-blocks.h"
#include "tensor-moe.h"
#include "tensor-stream-stack.h"
#endif
#endif
#endif
static size_t run_tiles(Product p, const size_t *d) {
  size_t m = p.m, n = p.n, k = p.k, sa = p.sa, sc = p.sc;
  size_t rows = d[8] ? d[8] : m, cols = d[9] ? d[9] : n;
  for (size_t i = 0; i < m;) {
    size_t height = rows < m - i ? rows : m - i;
    for (size_t j = 0; j < n;) {
      size_t width = cols < n - j ? cols : n - j;
      if (d[7] > 1 && d[7] < width)
        width = d[7];
      Product tile = p;
      tile.m = height;
      tile.n = width;
      if (k) {
        tile.a += i * sa;
        tile.b += j;
      }
      if (tile.bias)
        tile.bias += j;
      tile.c += i * sc + j;
      if (forced == GPU) {
        if (!gpu_fits(tile) || !gpu_run(tile, true))
          return 4;
        report_kernel(GPU);
      } else if (!execute(tile, d[7] == 1))
        return 4;
      j += width;
    }
    i += height;
  }
  return 0;
}

// A later tile can still fail under forced GPU policy. Charge a private
// output to the staging budget and publish only after the last tile.
static size_t strict_tiles(Product p, const size_t *d) {
  size_t bytes = p.m * p.n * sizeof(float);
  if (bytes > staging.limit || d[7] == 1)
    return 4;
  if (bytes > staging.limit - staging.used)
    clear_staging();
  auto data = static_cast<float *>(malloc(bytes));
  if (!data)
    return 4;
  pending_output = bytes;
  staging.add(bytes);
  Product staged = p;
  staged.c = data;
  staged.sc = p.n;
  size_t result = run_tiles(staged, d);
  if (!result)
    copy_rows(p.c, p.sc, data, p.n, p.m, p.n);
  free(data);
  staging.used -= bytes;
  pending_output = 0;
  return result;
}

extern "C" size_t tf_tensor_product(const void *inputs, const void *output,
                                    const void *plan) {
  Slice s[3], dst;
  size_t d[10];
  memcpy(s, inputs, sizeof s);
  memcpy(&dst, output, sizeof dst);
  memcpy(d, plan, sizeof d);
  size_t m = d[0], n = d[1], k = d[2], sa = d[3], sb = d[4], sc = d[5];
  if (d[6] == 347 || d[6] == 348)
    return scratch_request(d[6] == 347);
  if (d[6] == 287)
    return plan_bf16(d[0], d[1], d[2], d[3]);
#ifndef TF_NO_CHAIN
  if (d[6] == 309 || d[6] == 318 || (d[6] >= 332 && d[6] <= 334)) return moe_plan(d);
  if (d[6] == 294 || d[6] == 317)
    return prefill_rows(d);
  if (d[6] == 289)
    return plan_blocks(d[0], d[1], d[2], d[3], d[4], d[5]);
#endif
  StackOp stack{d[6]};
#ifdef TF_DEVICE_STACKS
  if (d[6] == 335 || d[6] == 336) return stream_request(d, s, dst);
  if (stack.routed()) return resident_moe(d, s, dst);
  if (stack.dense())
    return resident_blocks(d, s, dst);
#else
  if (d[6] == 335) return 0;
  if (d[6] == 336) return 4;
  if (stack.routed() || stack.dense()) return 4;
#endif
#if !defined(TF_NO_PANELS) && !defined(TF_NO_CHAIN) && !defined(TF_NO_RESIDENT)
  if (d[6] == 288)
    return resident_bf16(d);
#else
  if (d[6] == 288) return 4;
#endif
  if (d[6] == 337 || d[6] == 338) {
    ensure_detected();
    if (d[6] == 337) {
      relaxed_products = d[0] == 1;
      return 0;
    }
    return relaxed_products;
  }
  if (d[6] == 274) {
    ensure_detected();
    projection_workers = d[0];
    return 0;
  }
  if (d[6] == 273) {
    ensure_detected();
    auto_batch = d[0] != 0;
    return 0;
  }
  if (d[6] >= 260 && d[6] <= 271)
    return memory_request(d);
  if (d[6] == 258 || d[6] == 259)
    return configure_policy(d) ? 0 : 4;
#ifdef TF_DEVICE_HYBRID
  if (d[6] == 343 || d[6] == 344) return hybrid::request(d,s[0]);
  if (d[6] == 345 || d[6] == 346) return hybrid::continuation(d,s,dst);
#else
  if (d[6] >= 343 && d[6] <= 346) return (d[6] & 1) ? 4 : 0;
#endif
  if (d[6] > 300 && d[6] <= 308)
    return prepare_product(m, n, k, 8, d[6] - 300);
#ifndef TF_NO_RESIDENT
  if (d[6] == 349) return transfer_kv_plan(d, s);
#ifndef TF_NO_CHAIN
#if TF_METAL
  if (d[6] == 393) return gg_set_soa_cache(s[0], d[0]);
  if ((d[6] >= 380 && d[6] <= 385) || (d[6] >= 390 && d[6] <= 392))
    return q4::request(d, s, dst);
#else
  if (d[6] >= 390 && d[6] <= 393) return 0;
  if (d[6] >= 380 && d[6] <= 385) return 4;
#endif
  if (d[6] == 350 || d[6] == 373 || d[6] == 374) { TF_POOL { return quant_create(d, s); } }
  if (d[6] == 377) return open_shard(d, s);
  if (d[6] == 378) return d[1] > INT64_MAX || lseek(int(d[0]), d[1], SEEK_CUR) < 0;
  if (d[6] == 379) return storage_env(d[0], dst);
  if (d[6] == 388) { TF_POOL { return gg_experts(d,s,dst); } }
  if (d[6] == 389) return gg_gather(d,s,dst);
  if (d[6] == 386) { TF_POOL { return gg_load(d); } }
  if (d[6] == 387) return gg_vector(d,dst);
  if (d[6] == 351) return quant_write_rows(d, s);
  // Per-handle accounting remains valid across concurrent model loads.
  if (d[6] == 376) {
    if (dst.len < 4) return 1;
    std::lock_guard<std::mutex> lock(resident_lock);
    size_t bytes[] = {owned.used, live_metal_bytes()};
    memcpy(dst.data, bytes, sizeof bytes);
    return 0;
  }
  if (d[6] == 375) {
    std::lock_guard<std::mutex> lock(resident_lock);
#if TF_METAL
    if (d[1]) {
      auto it = quant_gpu_models.find(d[0]);
      return it == quant_gpu_models.end() ? 0 : it->second.vec_bytes;
    }
#else
    if (d[1]) return 0;
#endif
    auto it = quant_matrices.find(d[0]);
    return it == quant_matrices.end() ? 0 : it->second.total_alloc_bytes;
  }
  if (d[6] == 352) { TF_POOL { return quant_lifecycle(d); } }
  if (d[6] == 353) return quant_embed(d, s, dst);
  if (d[6] == 354) { TF_POOL { return quant_project(d, s, dst); } }
  if (d[6] == 355) return quant_device_limits(dst);
  if (d[6] == 356) { TF_POOL { return quant_project_multi(d, s, dst); } }
  if (d[6] == 357) { TF_POOL { return quant_ffn_swiglu(d, s, dst); } }
  if (d[6] == 358) return quant_delta_step(d, s, dst);
  if (d[6] == 359) { TF_POOL { return quant_out_ffn(d, s, dst); } }
#if TF_METAL
  if ((d[6] >= 360 && d[6] <= 371) || d[6] == 394 || d[6] == 395) {
    TF_POOL {
      if (d[6] == 360) return quant_gpu_model_create(d, s);
      if (d[6] == 361) return quant_gpu_model_add_layer(d, s);
      if (d[6] == 394) return quant_gpu_model_create_glimmer(d, s);
      if (d[6] == 395) return quant_gpu_model_add_glimmer_layer(d, s);
      if (d[6] == 362) return quant_gpu_session_create(d);
      if (d[6] == 363) return quant_gpu_decode_token(d, dst);
      if (d[6] == 364) return quant_gpu_lifecycle(d);
      if (d[6] == 365) return quant_gpu_prefill_chunk(d, s, dst);
      if ((d[6] == 366 || d[6] == 367) && d[7]) return q4::dense_cache(d, s);
      if (d[6] == 366) return quant_gpu_cache_restore(d, s);
      if (d[6] == 367) return quant_gpu_cache_save(d, s);
      if (d[6] == 368) return quant_gpu_set_progress(d);
      if (d[6] == 369) return quant_gpu_cache_configure(d);
      if (d[6] == 370) return quant_gpu_pool_free(d);
      if (d[6] == 371) return quant_gpu_pool_stats(d, dst);
    }
  }
#else
  if ((d[6] >= 360 && d[6] <= 371) || d[6] == 394 || d[6] == 395) return refuse_quant_gpu(d[6]);
#endif
  if (d[6] == 372) return quant_cache_environment(d[0], dst);
#endif
  if (d[6] == 257 || d[6] == 272)
    return resident_pair(d);
#endif
#ifdef TF_DEVICE_STATE
  if (d[6] >= 339 && d[6] <= 342) return delta::request(d,s[0]);
#else
  if (d[6] >= 339 && d[6] <= 342) return d[6] % 2 == 0 ? 0 : 4;
#endif
#ifndef TF_NO_CHAIN
  if (d[6] >= RMS && d[6] <= Rope) return run_rows(s, dst, d);
  if (d[6] == attention_op) return run_attention(s, dst, d);
  if (d[6] == 256)
    return run_chain(s, dst, m);
#endif
  if (d[6] == 15) {
    wait_prepared();
    return 0;
  }
#ifndef TF_NO_RESIDENT
#ifndef TF_NO_CHAIN
  if (d[6] >= RMS + resident_row_offset && d[6] <= resident_attention_op) return resident_decoder(d);
#endif
  if ((d[6] >= 9 && d[6] <= 14) || d[6] == write_rows_op || d[6] == 291 || d[6] == 295 || d[6] == 312 || d[6] == 316)
    return resident_request(d, s[0], dst);
#endif
  if ((d[6] >= 9 && d[6] <= 14) || d[6] == 256 || d[6] == 257 || d[6] == 272 || (d[6]>=attention_op && d[6] <= write_rows_op))
    return 4;
  if (d[6] == 295) return 0;
  if (d[6] == 291) return 4;
  if (d[6] >= 4 && d[6] <= 8)
    return prepare_product(m, n, k, d[6]);
  if (!fits(s[0], m, k, sa) || !fits(s[1], k, n, sb) || !fits(dst, m, n, sc) ||
      (d[6] & 1 && s[2].len < n))
    return 1;
  if (!m || !n)
    return 0;
  size_t dc = (m - 1) * sc + n;
  if ((k && (overlap(dst, dc, s[0], (m - 1) * sa + k) ||
             overlap(dst, dc, s[1], (k - 1) * sb + n))) ||
      (d[6] & 1 && overlap(dst, dc, s[2], n)))
    return 2;
  Product p = {s[0].data,
               s[1].data,
               d[6] & 1 ? s[2].data : nullptr,
               dst.data,
               m,
               n,
               k,
               sa,
               sb,
               sc,
               bool(d[6] & 2)};
  if (!d[8] && !d[9] && d[7] <= 1) {
    return execute(p, d[7] == 1, d[6] >> 4) ? 0 : 4;
  }
  ensure_detected();
  if (forced != GPU)
    return run_tiles(p, d);
  TF_POOL {
    pthread_mutex_lock(&gpu_lock);
    size_t status = strict_tiles(p, d);
    pthread_mutex_unlock(&gpu_lock);
    if (status)
      unavailable();
    return status;
  }
}

#ifdef TF_TENSOR_SHARED
extern "C" void tf_tensor_lib_reset(void) {
  ensure_detected();
  reset_policy();
  wait_prepared();
  TF_POOL {
    std::lock_guard<std::mutex> lock(resident_lock);
    pthread_mutex_lock(&gpu_lock);
    clear_decoded();
    clear_staging();
#if !defined(TF_NO_CHAIN) && !defined(TF_NO_RESIDENT)
    trim_quant_scratch();
    quant_matrices.clear();
#if TF_METAL
    quant_gpu_sessions.clear();
    quant_gpu_models.clear();
    g_quant_progress_override.store(-1, std::memory_order_relaxed);
#endif
#endif
#ifndef TF_NO_RESIDENT
#if TF_METAL
    q4::clear_graphs();
#endif
    residents.clear();
#endif
    expansion = TensorPool{128u << 20};
    staging = TensorPool{SIZE_MAX};
    owned = TensorPool{SIZE_MAX};
    pthread_mutex_unlock(&gpu_lock);
  }
}
#endif
