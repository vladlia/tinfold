#ifndef TF_NO_RESIDENT
#include <algorithm>
#include <vector>

struct KvSegDesc {
  Resident *node;
  size_t layer_row, node_row, count, block_rows;
};

static bool decode_u64_words(Slice s, size_t index, size_t &out) {
  if (index * 2 + 2 > s.len)
    return false;
  memcpy(&out, s.data + index * 2, sizeof out);
  return true;
}

#if TF_METAL
// Copies on the device when every buffer is bound to it.
static bool transfer_kv_metal(const std::vector<Resident *> &kv,
                              const std::vector<KvSegDesc> &plan,
                              size_t row_bytes, bool save, bool &all_bound) {
  pthread_mutex_lock(&gpu_lock);
  all_bound = ensure_device();
  for (Resident *r : kv)
    all_bound = all_bound && r->bind();
  for (const auto &s : plan)
    all_bound = all_bound && s.node->bind();
  id<MTLCommandBuffer> cmd = all_bound ? [queue commandBuffer] : nil;
  id<MTLBlitCommandEncoder> blit = cmd ? [cmd blitCommandEncoder] : nil;
  if (blit) {
    for (const auto &s : plan)
      for (size_t i = 0; i < kv.size(); ++i) {
        size_t layer = s.layer_row * row_bytes;
        size_t node = (i * s.block_rows + s.node_row) * row_bytes;
        [blit copyFromBuffer:save ? kv[i]->metal : s.node->metal
                 sourceOffset:save ? layer : node
                     toBuffer:save ? s.node->metal : kv[i]->metal
            destinationOffset:save ? node : layer
                         size:s.count * row_bytes];
      }
    [blit endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
  }
  pthread_mutex_unlock(&gpu_lock);
  return blit && cmd.status == MTLCommandBufferStatusCompleted;
}
#else
static bool transfer_kv_metal(const std::vector<Resident *> &,
                              const std::vector<KvSegDesc> &, size_t, bool,
                              bool &) {
  return false;
}
#endif

static size_t transfer_kv_plan(const size_t *d, const Slice *args) {
  size_t layers = d[0], segs = d[1];
  bool compact = d[2] != 0, save = d[3] != 0;
  if (!layers || !segs || args[0].len != layers * 4 ||
      args[1].len != segs * 2 || args[2].len != segs * 8)
    return 1;
  TF_POOL {
    std::lock_guard<std::mutex> lock(resident_lock);
    std::vector<Resident *> kv(layers * 2);
    size_t capacity = 0, cols = 0;
    for (size_t i = 0; i < layers * 2; ++i) {
      size_t h = 0;
      if (!decode_u64_words(args[0], i, h))
        return 1;
      Resident *r = find_resident(h, compact);
      if (!r || r->bf_cols || !r->cols)
        return 1;
      if (i == 0) {
        capacity = r->rows;
        cols = r->cols;
      } else if (r->rows != capacity || r->cols != cols) {
        return 1;
      }
      if (!save && r->immutable)
        return 2;
      kv[i] = r;
    }
    // Reject duplicate layer handles on restore (write targets).
    if (!save) {
      std::vector<Resident *> sorted = kv;
      std::sort(sorted.begin(), sorted.end());
      if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
        return 2;
    }
    std::vector<KvSegDesc> plan;
    plan.reserve(segs);
    for (size_t i = 0; i < segs; ++i) {
      size_t h = 0, lr = 0, nr = 0, cnt = 0, br = 0;
      if (!decode_u64_words(args[1], i, h) ||
          !decode_u64_words(args[2], i * 4 + 0, lr) ||
          !decode_u64_words(args[2], i * 4 + 1, nr) ||
          !decode_u64_words(args[2], i * 4 + 2, cnt) ||
          !decode_u64_words(args[2], i * 4 + 3, br))
        return 1;
      Resident *n = find_resident(h, compact);
      if (!n || n->bf_cols || n->cols != cols || !br || !cnt ||
          layers > SIZE_MAX / 2 || n->rows % (2 * layers) != 0 ||
          n->rows / (2 * layers) != br || lr > capacity ||
          cnt > capacity - lr || nr > br || cnt > br - nr)
        return 1;
      if (save && n->immutable)
        return 2;
      // Reject aliasing between any node and any layer KV buffer.
      for (Resident *l : kv)
        if (l == n)
          return 2;
      plan.push_back({n, lr, nr, cnt, br});
    }
    // Reject duplicate node targets on save.
    if (save) {
      std::vector<Resident *> nodes;
      nodes.reserve(segs);
      for (const auto &s : plan)
        nodes.push_back(s.node);
      std::sort(nodes.begin(), nodes.end());
      if (std::adjacent_find(nodes.begin(), nodes.end()) != nodes.end())
        return 2;
    }

    size_t row_bytes = cols * sizeof(float);
    bool all_bound = false;
    bool blit_ok = transfer_kv_metal(kv, plan, row_bytes, save, all_bound);

    if (!blit_ok) {
      if (all_bound)
        return 4;
      for (const auto &s : plan) {
        size_t words = s.count * cols;
        for (size_t i = 0; i < layers * 2; ++i) {
          float *lp = kv[i]->data + s.layer_row * cols;
          float *np = s.node->data + (i * s.block_rows + s.node_row) * cols;
          if (save)
            memcpy(np, lp, words * sizeof(float));
          else
            memcpy(lp, np, words * sizeof(float));
        }
      }
    }

    // Preserve Resident::Safe only when both source and destination are known Safe.
    if (save) {
      bool src_safe = true;
      for (Resident *l : kv)
        if (l->range != Resident::Safe)
          src_safe = false;
      for (const auto &s : plan)
        if (!src_safe || s.node->range != Resident::Safe)
          s.node->range = Resident::Unknown;
    } else {
      bool src_safe = true;
      for (const auto &s : plan)
        if (s.node->range != Resident::Safe)
          src_safe = false;
      for (Resident *l : kv)
        if (!src_safe || l->range != Resident::Safe)
          l->range = Resident::Unknown;
    }
    return 0;
  }
}
#endif
