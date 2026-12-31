// A mixed stack of projected delta scans and gated causal attention.
// The resident and GPU locks protect handles and staging, respectively.
#include <unordered_set>
#include <vector>
namespace hybrid {
using delta::Pass;
#include "tensor-hybrid-attention.h"

struct Shape {
  size_t rows, width, capacity, start, heads, kv, hk, hv, pairs;
  size_t scans = 0, full = 0, hidden = 0;

  delta::Shape scan() const { return {rows, hk, hv, width, width}; }
  Attention attention() const { return {rows, start, heads, kv, pairs}; }
  size_t count() const { return rows * width; }
  size_t cache() const { return capacity * kv * 128; }
  size_t fixed() const { return scan().state() + scan().history(); }
  size_t states() const { return scans * fixed() + 2 * full * cache(); }
  size_t active() const { return scans * fixed() + 2 * full * rows * kv * 128; }
  size_t candidates() const { return states() + count(); }
  size_t work() const {
    return std::max(
        {scan().status(), attention().scratch(), 2 * rows * hidden});
  }
  size_t scratch() const { return 4 * count() + work() + 1; }
  size_t weights() const {
    auto d = scan();
    size_t common = 2 * width + 3 * width * hidden / 2;
    size_t linear = d.resident_words() - fixed() - 2 * count();
    size_t att = 256 + width * 128 * (3 * heads + 2 * kv) / 2;
    return (scans + full) * common + scans * linear + full * att;
  }
  bool valid() const {
    // All indexing is uint in Metal. Bound counts before combining them
    // and keep the vector scratch regions four-word aligned.
    if (!scans || !full || scans > UINT16_MAX || full > UINT16_MAX || !rows ||
        start > capacity || rows > capacity - start || capacity > UINT32_MAX ||
        !heads || heads > UINT32_MAX / 256 || !kv || heads % kv || !pairs ||
        pairs > 64 || pairs % 4 || !width || width % 4 || !hidden ||
        hidden % 4 || !scan().supported())
      return false;
    return hidden <= UINT32_MAX / rows && hidden <= UINT32_MAX / width &&
           capacity <= UINT32_MAX / (kv * 128) &&
           rows <= UINT32_MAX / (heads * 256) &&
           width <= UINT32_MAX / (heads * 256) && scratch() <= UINT32_MAX;
  }
  bool allowed() const {
    return start + rows >= 8 &&
           (forced ? forced == GPU : auto_batch && scan().worthwhile());
  }
  bool fits(bool warm) const {
    size_t inputs = count() + rows * pairs * 2 + states();
    return inputs + (warm ? 0 : weights()) <= (owned.limit - owned.used) / 4 &&
           scratch() + candidates() <= staging.limit / 4;
  }
};

static size_t word(Slice ids, size_t i) {
  size_t value;
  memcpy(&value, ids.data + 2 * i, sizeof value);
  return value;
}

static bool matrix(Resident *r, size_t rows, size_t cols, bool bf = false) {
  return r && r->rows == rows && bool(r->bf_cols) == bf &&
         (bf ? r->bf_cols : r->cols) == cols;
}

#include "tensor-hybrid-head.h"

struct Layer {
  bool full;
  Resident *input, *post, *gate, *up, *down, *mix[9], *first, *second;
  id<MTLBuffer> next[2];

  bool valid(const Shape &s) const {
    auto d = s.scan();
    size_t w = s.width, h = s.hidden, q = s.heads * 128, k = s.kv * 128;
    if (!matrix(input, 1, w) || !matrix(post, 1, w) ||
        !matrix(gate, w, h, true) || !matrix(up, w, h, true) ||
        !matrix(down, h, w, true))
      return false;
    if (full)
      return matrix(mix[0], w, 2 * q, true) && matrix(mix[1], w, k, true) &&
             matrix(mix[2], w, k, true) && matrix(mix[3], q, w, true) &&
             matrix(mix[4], 1, 128) && matrix(mix[5], 1, 128) &&
             matrix(first, s.capacity, k) && matrix(second, s.capacity, k);
    return matrix(mix[0], w, d.channels(), true) &&
           matrix(mix[1], w, d.width(), true) &&
           matrix(mix[2], w, s.hv, true) && matrix(mix[3], w, s.hv, true) &&
           matrix(mix[4], d.width(), w, true) &&
           matrix(mix[5], d.channels(), 4) && matrix(mix[6], 1, 128) &&
           matrix(mix[7], 1, s.hv) && matrix(mix[8], 1, s.hv) &&
           matrix(first, d.width(), 128) && matrix(second, d.channels(), 3);
  }
};

struct Stack {
  Shape s;
  Resident *x, *co, *si;
  std::vector<Layer> layers;
  std::unordered_set<Resident *> reads, writes;
  size_t validation = 0;
  bool writable(Resident *r) {
    return !r->immutable && writes.insert(r).second;
  }

  size_t resolve(Slice ids) {
    if (!x || !co || !si)
      return 1;
    s.rows = x->rows;
    s.width = x->cols;
    if (!matrix(x, s.rows, s.width) || !matrix(co, s.rows, s.pairs) ||
        !matrix(si, s.rows, s.pairs))
      return 1;
    if (!writable(x))
      return 2;
    reads.insert(co);
    reads.insert(si);
    return resolve_layers(ids);
  }

  size_t resolve_layers(Slice ids) {
    if (!ids.len || ids.len % 34 || ids.len / 34 > 2 * UINT16_MAX)
      return 1;
    layers.resize(ids.len / 34);
    for (size_t i = 0; i < layers.size(); ++i) {
      auto &l = layers[i];
      auto id = [&](size_t j) { return word(ids, i * 17 + j); };
      if (id(0) > 1)
        return 1;
      l.full = id(0);
      auto read = [&](size_t j) {
        auto r = find_resident(id(j));
        reads.insert(r);
        return r;
      };
      l.input = read(1);
      l.post = read(2);
      l.gate = read(3);
      l.up = read(4);
      l.down = read(5);
      for (int j = 0; j < (l.full ? 6 : 9); ++j)
        l.mix[j] = read(6 + j);
      l.first = find_resident(id(15));
      l.second = find_resident(id(16));
      if (!l.first || !l.second || !l.gate || reads.count(nullptr))
        return 1;
      if (!writable(l.first) || !writable(l.second))
        return 2;
      if (!i)
        s.hidden = l.gate->bf_cols;
      if (l.full) {
        if (!s.full++)
          s.capacity = l.first->rows;
      } else
        ++s.scans;
    }
    if (!s.valid())
      return 1;
    for (auto &l : layers)
      if (!l.valid(s))
        return 1;
    for (auto r : writes)
      if (reads.count(r))
        return 2;
    return 0;
  }
  bool bind_input(Resident *r, Resident::Range continuation = Resident::Safe) {
    if (!r->bind())
      return false;
    if (r->range == continuation)
      return true;
    return r->eligible(&validation);
  }

  bool bind() {
    if (x && !bind_input(x))
      return false;
    for (auto r : reads)
      if (!bind_input(r))
        return false;
    for (auto &l : layers) {
      if (!bind_input(l.first,
                      l.full ? Resident::HybridKey : Resident::DeltaState) ||
          !bind_input(l.second,
                      l.full ? Resident::HybridValue : Resident::DeltaHistory))
        return false;
    }
    return true;
  }
};

#include "tensor-hybrid-encode.h"

#include "tensor-hybrid-continuation.h"

static size_t request(const size_t *d, Slice ids) {
  bool plan = d[6] == 344;
  ensure_detected();
  Shape s{d[0], d[1], d[2], d[3], d[4], d[5], d[7], d[8], d[9]};
  if (!(available & GPU))
    return plan ? 0 : 4;
  @autoreleasepool {
    std::lock_guard<std::mutex> lock(resident_lock);
    if (plan) {
      if (ids.len != 8)
        return 0;
      s.scans = word(ids, 0);
      s.full = word(ids, 1);
      s.hidden = word(ids, 2);
      return s.valid() && s.allowed() && s.fits(word(ids, 3)) ? s.rows : 0;
    }
    try {
      Stack stack{s, find_resident(d[0]), find_resident(d[1]),
                  find_resident(d[2])};
      if (auto err = stack.resolve(ids))
        return err;
      if (!stack.s.allowed())
        return 4;
      pthread_mutex_lock(&gpu_lock);
      bool ok = submit(stack);
      pthread_mutex_unlock(&gpu_lock);
      if (!ok)
        return 4;
      report_kernel(GPU, "resident-hybrid");
      return 0;
    } catch (const std::bad_alloc &) {
      return 3;
    }
  }
}
} // namespace hybrid
