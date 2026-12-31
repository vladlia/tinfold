#include <algorithm>
#include <functional>
#include <vector>

struct BlockLayer {
  Resident *q, *k, *v, *o, *gate, *up, *down, *input, *post, *keys, *values;
};

struct BlockRun {
  Resident *x, *cosine, *sine;
  size_t start, m, heads, kv, epsilon;
  bool compact, fast, step = false;
  Resident *gain = nullptr, *weight = nullptr;
  Slice logits{};
  Slice prompt_ids{};
  bool greedy = false, discard = false;
  size_t steps = 1;
  float seed = 0, eos = 0;
  Resident *embedding = nullptr; // null for tied BF16
  size_t span() const { return steps > 1 ? steps : m; }
  size_t token_words() const { return steps > 1 ? steps + 1 : 0; }
  // The ID chain follows the one-row residual and final FP32 norm.
  size_t token_offset() const { return 2 * width(); }

  bool continuation(const Slice *args, bool routed) {
    if (m != 1 || logits.len < 2 || logits.len > 8 || args[1].len != 2)
      return false;
    steps = logits.len;
    seed = args[1].data[0];
    eos = args[1].data[1];
    if (routed) {
      if (args[2].len != 2) return false;
      size_t id;
      memcpy(&id, args[2].data, sizeof id);
      embedding = find_resident(id);
      if (!embedding) return false;
    }
    return true;
  }
  size_t publish_bytes() const { return discard ? 0 : count() * sizeof(float); }
  void publish_residual() const {
    if (discard) return;
    memcpy(x->data, buffers[3].contents, publish_bytes());
    x->range = m == x->rows ? Resident::Safe : Resident::Unknown;
  }
  size_t vocab() const {
    return weight ? (weight->bf_cols ? weight->bf_cols : weight->cols) : 0;
  }
  bool output_shape() const {
    if (steps > 1) {
      auto valid = [&](float id) {
        return id >= 0 && id < float(vocab()) && id == float(uint32_t(id));
      };
      if (!valid(seed) || !valid(eos) || width() > UINT32_MAX / vocab()) return false;
    }
    if (prompt_ids.len && width() > UINT32_MAX / vocab()) return false;
    return vocab() && (greedy ? logits.len == steps && vocab() <= (1u << 24)
                              : logits.len == vocab());
  }
  size_t head_dispatches() const { return weight ? (greedy ? 3 : 2) : 0; }
  void publish_head() const {
    if (steps > 1) {
      auto ids = static_cast<const float *>(buffers[3].contents) + token_offset() + 1;
      memcpy(logits.data, ids, steps * sizeof(float));
    } else if (weight) {
      memcpy(logits.data, buffers[greedy ? 1 : 0].contents, logits.len * sizeof(float));
    }
  }
  size_t width() const { return x->cols; }
  size_t dim() const { return width() / heads; }
  size_t end() const { return start + m; }
  size_t count() const { return m * width(); }
};

// A continuation can reuse an already prepared stack and avoid moving
// its KV prefix. Bound dispatch overhead both per layer and per submission.
static bool resident_step(const BlockRun &s, size_t h, size_t layers) {
  if (!s.fast || s.m != 1 || !s.start || !block_vector_shape(s.dim(), h))
    return false;
  ensure_detected();
  if (forced)
    return forced == GPU;
  size_t weights = s.width() * (2 * s.width() + 2 * s.dim() * s.kv + 3 * h);
  return auto_batch && (available & GPU) && dense_step_work(weights, layers);
}

static bool block_weight(Resident *r, size_t depth, size_t cols) {
  return r && r->rows == depth && r->bf_cols == cols;
}
static bool block_array(Resident *r, size_t rows, size_t cols) {
  return r && !r->bf_cols && r->rows == rows && r->cols == cols;
}
static bool valid_layer(const BlockRun &s, const BlockLayer &l, size_t h,
                        size_t capacity) {
  size_t w = s.width(), k = s.kv * s.dim();
  size_t cache_words = s.compact ? k / 2 : k;
  return block_weight(l.q, w, w) && block_weight(l.o, w, w) &&
         block_weight(l.k, w, k) && block_weight(l.v, w, k) &&
         block_weight(l.gate, w, h) && block_weight(l.up, w, h) &&
         block_weight(l.down, h, w) && block_array(l.input, 1, w) &&
         block_array(l.post, 1, w) && block_array(l.keys, capacity, cache_words) &&
         block_array(l.values, capacity, cache_words);
}

static size_t decode_blocks(BlockRun &s, Slice src, size_t count,
                            std::vector<BlockLayer> &layers, bool prefill_head) {
  if (!s.x || s.x->bf_cols || !count || count > src.len / 22 ||
      src.len != count * 22 || s.m > s.x->rows)
    return 1;
  // Reuse descriptor capacity under resident_lock. Resolve handles on
  // every call so a dropped or replaced owner cannot leave a stale binding.
  static std::vector<Resident *> writes;
  writes.clear();
  writes.push_back(s.x);
  for (size_t i = 0; i < count; i++) {
    size_t ids[11];
    memcpy(ids, src.data + i * 22, sizeof ids);
    Resident *r[11];
    for (int j = 0; j < 11; j++)
      if (!(r[j] = find_resident(ids[j], s.compact && j >= 9)))
        return 1;
    writes.push_back(r[9]);
    writes.push_back(r[10]);
    layers.push_back(
        {r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10]});
  }
  for (auto r : writes)
    if (r->immutable) return 2;
  std::less<Resident *> less;
  std::sort(writes.begin(), writes.end(), less);
  if (std::adjacent_find(writes.begin(), writes.end()) != writes.end())
    return 2;
  auto written = [&](Resident *r) {
    return std::binary_search(writes.begin(), writes.end(), r, less);
  };
  size_t capacity = layers.front().keys->rows, h = layers.front().gate->bf_cols;
  if (!block_shape(s.m, s.width(), h, s.heads, s.kv, capacity) ||
      s.start > capacity || s.span() > capacity - s.start || !same_shape(s.cosine, s.sine) ||
      s.cosine->bf_cols || s.sine->bf_cols || s.cosine->rows < s.span() ||
      s.cosine->cols != s.dim() / 2)
    return 1;
  if (written(s.cosine) || written(s.sine))
    return 2;
  for (auto &l : layers) {
    if (!valid_layer(s, l, h, capacity))
      return 1;
    if (written(l.input) || written(l.post))
      return 2;
  }
  s.step = !prefill_head && resident_step(s, h, count);
  if (s.weight) {
    if (!block_array(s.gain, 1, s.width()) || !s.output_shape() ||
        !block_weight(s.weight, s.width(), s.vocab()) || s.weight->panels16)
      return 1;
    if (written(s.gain))
      return 2;
    if ((!s.step && !prefill_head) || s.vocab() % 4 || (!forced && s.vocab() < 4096))
      return 4;
  }
  if (s.step)
    return 0;
  if (s.compact && !block_vector_shape(s.dim(), h))
    return 4;
  return plan_blocks(s.m, s.width(), h, s.heads, s.kv, capacity,
                     s.fast ? count : 1, 0, true) ? 0 : 4;
}

#include "tensor-block-encode.h"

static size_t resident_blocks(const size_t *d, const Slice *args, Slice dst) {
  Slice src = args[0];
  @autoreleasepool {
    std::lock_guard<std::mutex> lock(resident_lock);
    StackOp op{d[6]};
    bool projected = op.projected();
    if (op.cache_only() && dst.len) return 1;
    BlockRun s{find_resident(d[0]),
               find_resident(d[1]),
               find_resident(d[2]),
               d[3],
               projected ? 1 : d[4],
               d[5],
               d[7],
               d[8],
               op.compact(), op.fast()};
    s.discard = op.token_only() || op.cache_only();
    if (op.prefill_head() && s.x) {
      if (args[2].len == 2) {
        size_t rows;
        memcpy(&rows, args[2].data, sizeof rows);
        s.m = rows;
      } else if (args[2].len == 0) {
        s.m = s.x->rows;
      } else {
        return 1;
      }
    }
    if (op.prefill_head() && args[1].len) {
      if (args[1].len != s.m)
        return 1;
      s.prompt_ids = args[1];
    }
    if (projected) {
      s.gain = find_resident(d[4]);
      s.weight = find_resident(d[9]);
      s.logits = dst;
      s.greedy = op.greedy();
      if (!s.weight)
        return 1;
    }
    if (op.continuation() && !s.continuation(args, false)) return 1;
    static std::vector<BlockLayer> layers;
    layers.clear();
    try {
      size_t status = decode_blocks(s, src, projected ? src.len / 22 : d[9],
                                    layers, op.prefill_head());
      if (status)
        return status;
    } catch (const std::bad_alloc &) {
      return 3;
    }
    pthread_mutex_lock(&gpu_lock);
    bool ok = submit_blocks(s, layers, d[6] != 290, s.fast);
    pthread_mutex_unlock(&gpu_lock);
    if (!ok)
      return 4;
    report_kernel(GPU, "resident-blocks");
    return 0;
  }
}
