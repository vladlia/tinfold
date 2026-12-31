#include <algorithm>

#if TF_METAL
#include "tensor-attention-metal.h"
#else
static bool metal_attention(const Attention &) { return false; }
#endif

static Backend attention_backend(const Attention &a) {
  ensure_detected();
  if (forced)
    return Backend(forced);
  if ((available & Matrix) && a.width >= 16 && a.positions() >= 64)
    return Matrix;
  return available & Vector ? Vector : Scalar;
}

// Each KV group owns disjoint head slices in both scratch rows and output.
// Reuse them across the chunk without a dispatch barrier per query pair.
static void attention_chunk(void *context, size_t g) {
  auto job = *static_cast<const AttentionJob *>(context);
  size_t active = job.a.active();
  for (; job.first < job.a.rows; job.first += active) {
    job.count = std::min(active, job.a.rows - job.first);
    attention_group(&job, g);
  }
}

// Each worker owns two score rows. Interleave causal pairs to balance
// early and late prefixes without changing any reduction order.
static void attention_pairs(void *context, size_t slot) {
  auto job = *static_cast<const AttentionJob *>(context);
  auto &a = job.a;
  a.scores += slot * 2 * a.heads * a.positions();
  for (job.first = 2 * slot; job.first < a.rows; job.first += 2 * a.slots) {
    job.count = std::min(size_t(2), a.rows - job.first);
    attention_group(&job, 0);
  }
}

static void attention_cpu(const Attention &a, Backend path) {
  AttentionJob job{a, path, 0, 0};
  if (path != Scalar && a.slots > 1 && a.positions() >= 64) {
    const size_t cores = cpu_cores();
    job.a.slots = std::min(a.slots, cores);
    parallel_for(job.a.slots, &job, attention_pairs);
    return;
  }
  if (path != Scalar && a.kv > 1 && a.positions() * a.stride() >= 32768) {
    parallel_for(a.kv, &job, attention_chunk);
    return;
  }
  size_t active = a.active();
  for (; job.first < a.rows; job.first += active) {
    job.count = std::min(active, a.rows - job.first);
    for (size_t g = 0; g < a.kv; ++g)
      attention_group(&job, g);
  }
}

// The dense descriptor stores a causal start and optional score slots.
// Explicit views supply the maximum prefix, scale bits and K, V, Q strides in slots 4, 5 and 7..9.
static size_t decode_attention(Slice *src, Slice dst, const size_t *d,
                               Attention &a) {
  size_t rows = d[0], heads = d[1], kv = d[2], width = d[3];
  bool explicit_views = d[7] != 0;
  if (!rows || !kv || !heads || heads % kv || !width || d[4] > SIZE_MAX - rows)
    return 1;
  size_t positions = explicit_views ? d[4] : d[4] + rows;
  size_t active = explicit_views ? 1 : std::min(rows, size_t(2));
  constexpr size_t limit = SIZE_MAX / sizeof(float);
  if (!positions || width > limit / heads || rows > limit / (heads * width) ||
      positions > limit / (kv * width) || positions > limit / heads / active)
    return 1;
  size_t q = rows * heads * width, scores = active * heads * positions;
  size_t slots = !explicit_views && kv == 1 && rows > 2 && d[5]
                     ? std::min(d[5], (rows + 1) / 2) : 1;
  if (scores > limit / slots)
    return 1;
  scores *= slots;
  size_t extra = explicit_views ? 2 * rows : 0;
  if (scores > limit - q || extra > limit - q - scores ||
      dst.len < q + scores + extra)
    return 1;
  a = {src[0].data,
       src[1].data,
       src[2].data,
       dst.data,
       dst.data + q,
       rows,
       heads,
       kv,
       width,
       d[4],
       1.f / sqrtf(float(width))};
  a.slots = slots;
  if (explicit_views) {
    uint32_t bits = uint32_t(d[5]);
    memcpy(&a.scale, &bits, sizeof bits);
    if (!isfinite(a.scale))
      return 1;
    a.key_stride = d[7];
    a.value_stride = d[8];
    a.query_stride = d[9];
    a.prefix = dst.data + q + scores;
    for (size_t r = 0; r < rows; ++r)
      if (!a.visible(r) || a.visible(r) > positions)
        return 1;
  }
  size_t strides[] = {a.query_stride, a.key_stride, a.value_stride};
  for (int i = 0; i < 3; ++i) {
    size_t count = i ? positions : rows, cols = (i ? kv : heads) * width;
    if (!fits(src[i], count, cols, strides[i]))
      return 1;
    size_t span = (count - 1) * strides[i] + cols;
    if (span > limit || overlap(dst, q + scores + extra, src[i], span))
      return 2;
  }
  return 0;
}

static bool locked_attention(const Attention &a) {
  TF_POOL {
    pthread_mutex_lock(&gpu_lock);
    bool ok = metal_attention(a);
    pthread_mutex_unlock(&gpu_lock);
    return ok;
  }
}

static size_t run_attention(Slice *src, Slice dst, const size_t *d) {
  Attention a{};
  if (auto status = decode_attention(src, dst, d, a))
    return status;
  Backend path = attention_backend(a);
  if (path == GPU) {
    if (!locked_attention(a))
      return 4;
  } else {
    attention_cpu(a, path);
  }
  report_kernel(path, "grouped-attention");
  return 0;
}
