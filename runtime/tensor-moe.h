struct MoeLayer : BlockLayer {
  Resident *router;
};

// Attention, expert and head weights may independently use BF16.
// Router, activations and KV always remain FP32.
static bool moe_weight(Resident *r, size_t rows, size_t cols, bool bf) {
  return bf ? r && r->routed_bf16 && block_weight(r,rows,cols)
            : block_array(r,rows,cols);
}

static bool moe_attention_layout(const MoeLayer &l, size_t w, size_t k, bool bf) {
  for (auto r : {l.q,l.k,l.v,l.o})
    if (r->panels16) return false;
  return moe_weight(l.q,w,w,bf) && moe_weight(l.k,w,k,bf) &&
         moe_weight(l.v,w,k,bf) && moe_weight(l.o,w,w,bf);
}

static bool moe_layout(const BlockRun &s, const MoeLayer &l, size_t h, size_t e,
                       size_t capacity, bool bf, bool bf_attention) {
  size_t w = s.width(), k = s.dim() * s.kv;
  return l.gate->panels16 == l.up->panels16 && l.gate->panels16 == l.down->panels16 &&
         moe_attention_layout(l,w,k,bf_attention) && block_array(l.router,w,e) &&
         moe_weight(l.gate,e*w,h,bf) && moe_weight(l.up,e*w,h,bf) &&
         moe_weight(l.down,e*h,w,bf) && block_array(l.input,1,w) &&
         block_array(l.post,1,w) && block_array(l.keys,capacity,k) &&
         block_array(l.values,capacity,k);
}

static size_t moe_layers(BlockRun &s, Slice src, size_t e,
                         std::vector<MoeLayer> &layers) {
  size_t count = src.len / 24;
  if (!count || !s.x || s.x->bf_cols || s.m > s.x->rows || !s.m ||
      !same_shape(s.cosine, s.sine) || s.cosine->bf_cols || s.sine->bf_cols ||
      src.len % 24 != (s.logits.len ? 4 : 0))
    return 1;
  static std::vector<Resident *> writes;
  writes.clear();
  writes.push_back(s.x);
  for (size_t i = 0; i < count; ++i) {
    size_t ids[12];
    memcpy(ids, src.data + 24*i, sizeof ids);
    Resident *r[12];
    for (int j = 0; j < 12; ++j)
      if (!(r[j] = find_resident(ids[j], false, j <= 6))) return 1;
    MoeLayer layer;
    static_cast<BlockLayer&>(layer) = {r[0],r[1],r[2],r[3],r[4],r[5],r[6],r[7],r[8],r[9],r[10]};
    layer.router = r[11];
    layers.push_back(layer);
    writes.push_back(r[9]);
    writes.push_back(r[10]);
  }
  const auto *gate = layers.front().gate;
  size_t capacity = layers.front().keys->rows;
  size_t h = gate->bf_cols ? gate->bf_cols : gate->cols;
  if (!moe_shape(s.width(),h,s.heads,s.kv,capacity,e) ||
      !block_shape(s.m,s.width(),h,s.heads,s.kv,capacity) ||
      s.start > capacity || s.span() > capacity - s.start ||
      s.cosine->rows < s.span() || s.cosine->cols != s.dim()/2)
    return 1;
  for (auto r : writes)
    if (r->immutable) return 2;
  std::less<Resident *> less;
  std::sort(writes.begin(), writes.end(), less);
  auto written = [&](Resident *r) {
    return std::binary_search(writes.begin(), writes.end(), r, less);
  };
  if (std::adjacent_find(writes.begin(), writes.end()) != writes.end() ||
      written(s.cosine) || written(s.sine)) return 2;
  for (auto &l : layers) {
    if (!moe_layout(s,l,h,e,capacity,gate->routed_bf16,layers.front().q->routed_bf16)) return 1;
    for (auto r : {l.q,l.k,l.v,l.o,l.input,l.post,l.gate,l.up,l.down,l.router})
      if (written(r)) return 2;
  }
  if (s.logits.len) {
    size_t ids[2];
    memcpy(ids,src.data + count*24,sizeof ids);
    s.gain = find_resident(ids[0]);
    s.weight = find_resident(ids[1], false, true);
    if ((!s.greedy && s.m != 1) || !s.output_shape() || !block_array(s.gain,1,s.width()) ||
        !s.weight || s.weight->panels16 || !moe_weight(s.weight,s.width(),s.vocab(),s.weight->routed_bf16)) return 1;
    if (written(s.gain) || written(s.weight)) return 2;
    if (s.embedding) {
      if (!block_array(s.embedding, s.vocab(), s.width())) return 1;
      if (written(s.embedding)) return 2;
    }
    if (s.vocab() % 4) return 4;
  }
  return s.m <= 4096 && moe_allowed(s.width(),h,s.kv*s.dim(),count) ? 0 : 4;
}

#include "tensor-moe-encode.h"

static size_t resident_moe(const size_t *d, const Slice *args, Slice dst) {
  Slice src = args[0];
  @autoreleasepool {
    std::lock_guard<std::mutex> lock(resident_lock);
    BlockRun s{find_resident(d[0]),find_resident(d[1]),find_resident(d[2]),
               d[3],d[4],d[5],d[7],d[8],false,true};
    s.logits = dst;
    StackOp op{d[6]};
    if (op.cache_only() && dst.len) return 1;
    s.discard = op.token_only() || op.cache_only();
    s.greedy = op.greedy();
    if (op.continuation() && !s.continuation(args, true)) return 1;
    if (s.greedy && dst.len != s.steps) return 1;
    static std::vector<MoeLayer> layers;
    layers.clear();
    try {
      size_t status = moe_layers(s,src,d[9],layers);
      if (status) return status;
    } catch (const std::bad_alloc &) { return 3; }
    pthread_mutex_lock(&gpu_lock);
    bool ok = submit_moe(s,layers,d[9]);
    pthread_mutex_unlock(&gpu_lock);
    if (!ok) return 4;
    report_kernel(GPU,"resident-moe");
    return 0;
  }
}
