// Reuse dense block normalization, rotary tables, attention and residuals.
// Q/K/V scratch becomes expert pairs, hidden rows and route descriptors.
struct MoeEncoder : BlockEncoder {
  size_t experts, hidden;
  bool batch;
  MoeEncoder(id<MTLCommandBuffer> cmd, const BlockRun &s,
             id<MTLComputePipelineState> attention, size_t e, size_t h, bool tiled)
      : BlockEncoder(cmd,s,attention,0,false), experts(e), hidden(h), batch(tiled) {
    if (batch) {
      // Q occupies the first half of the pair slot. Both norms fit in
      // its second half until down projection writes the expert pairs.
      norm = BlockView(buffers[0], s.count());
      scores = BlockView(buffers[3], s.count());
    }
  }

  bool output_head(const BlockHead &head) {
    // The head may overwrite the entire pair slot. Hidden rows are now
    // dead, and their slot holds at least one full normalized row.
    if (batch) norm = BlockView(buffers[1]);
    return BlockEncoder::output_head(head);
  }

  BlockView value_rows() const {
    size_t k = s.kv * s.dim();
    return moe_separate_v(s.width(), hidden, k) ? BlockView(buffers[2])
                                                : BlockView(buffers[1], s.m*k);
  }

  bool project(BlockView x, Resident *w, BlockView dst,
               Resident *k = nullptr, Resident *v = nullptr) {
    // Only the storage width changes. Every projection consumes and
    // produces FP32 rows, including the keys and values before RoPE.
    bool bf = w->routed_bf16;
    bool tile = s.m >= 8;
    static id<MTLComputePipelineState> cache[2][2];
    auto &pipe = cache[bf][tile];
    if (!pipe)
      pipe = load_pipeline(tile ? (bf ? @"moe_bf_gemm" : @"moe_gemm")
                                : (bf ? @"moe_bf_gemv" : @"moe_gemv"));
    if (pipe.threadExecutionWidth != 32) return false;
    size_t width = bf ? w->bf_cols : w->cols;
    if (tile) {
      if (!block_tile_fits(pipe)) return false;
      return launch(pipe,{width/16,(s.m+15)/16,1,32},{x,w->metal,dst,bad},
                    {uint32_t(s.m),uint32_t(width),uint32_t(w->rows)},3) &&
             (!k || (project(x,k,buffers[1]) && project(x,v,value_rows())));
    }
    // moe_shape guarantees 16-column alignment, including both KV widths.
    size_t n = k ? (bf ? k->bf_cols : k->cols) : 0;
    return launch(pipe,{(width+2*n)/8,s.m,1,32},
                  {x,w->metal,k?k->metal:w->metal,v?v->metal:w->metal,
                   dst,buffers[1],value_rows(),bad},
                  {uint32_t(w->rows),uint32_t(width),uint32_t(n)});
  }

  bool attention_moe(const MoeLayer &l) {
    static auto rope = load_pipeline(@"block_rope");
    float scale = 1.f/sqrtf(float(s.dim()));
    uint32_t bits;
    memcpy(&bits,&scale,4);
    Dims d = {uint32_t(s.heads),uint32_t(s.kv),uint32_t(s.dim()),
              uint32_t(s.end()),uint32_t(s.start),uint32_t(s.m),bits,uint32_t(split.stripes)};
    return project(norm,l.q,buffers[0],l.k,l.v) &&
           launch(rope,{s.count()/2},
                  {buffers[0],buffers[1],value_rows(),angle(s.cosine),angle(s.sine),
                   l.keys->metal,l.values->metal,bad},d) &&
           attend(l,d) && project(buffers[1],l.o,buffers[0]);
  }

  bool feed_forward(const MoeLayer &l) {
    static auto route = load_pipeline(@"moe_route");
    static auto bucket = load_pipeline(@"moe_bucket");
    static auto combine = load_pipeline(@"moe_combine");
    // Loaded under gpu_lock. Pick the storage format from the validated
    // expert triplet independently of activation and vocabulary precision.
    static id<MTLComputePipelineState> gate[2][2], down[2][2];
    bool bf = l.gate->bf_cols != 0;
    auto &g = gate[bf][batch];
    auto &u = down[bf][batch];
    if (!g)
      g = load_pipeline(batch ? (bf ? @"moe_bf_gate_batch" : @"moe_gate_batch")
                              : (bf ? @"moe_bf_gate" : @"moe_gate"));
    if (!u)
      u = load_pipeline(batch ? (bf ? @"moe_bf_down_batch" : @"moe_down_batch")
                              : (bf ? @"moe_bf_down" : @"moe_down"));
    if ((batch && (!block_tile_fits(g) || !block_tile_fits(u))) ||
        route.threadExecutionWidth != 32 || g.threadExecutionWidth != 32 ||
        u.threadExecutionWidth != 32 || (batch && bucket.threadExecutionWidth != 32))
      return false;
    size_t span = 4;
    while (span < experts) span *= 2;
    size_t rows_per_group = 32 / span;
    Dims d = {uint32_t(s.m),uint32_t(s.width()),uint32_t(hidden),uint32_t(experts),
              uint32_t(l.gate->panels16),uint32_t(span)};
    size_t tiles = (s.m+7)/8;
    BlockGrid gate_grid{hidden/(batch?16:8),batch?tiles:2*s.m,batch?experts:1,32};
    BlockGrid down_grid{s.width()/(batch?16:8),batch?tiles:s.m,batch?experts:1,32};
    BlockView dst = batch ? BlockView(buffers[0]) : state;
    if (!launch(route,{(s.m+rows_per_group-1)/rows_per_group,1,1,32},{norm,l.router->metal,buffers[2],bad},d) ||
        (batch && !launch(bucket,{experts,1,1,32},{buffers[2]},d)) ||
        !launch(g,gate_grid,{norm,l.gate->metal,l.up->metal,buffers[2],buffers[1],bad},d) ||
        !launch(u,down_grid,{buffers[1],l.down->metal,l.down->metal,buffers[2],dst,bad},d))
      return false;
    if (!batch) return true; // moe_down already added the update to state.
    static auto plus = load_pipeline(@"block_add");
    return launch(combine,{s.count()/4},{buffers[0],buffers[2],buffers[1],bad},d) &&
           launch(plus,{s.count()},{state,buffers[1],state,bad});
  }

  bool encode(const MoeLayer &l, BlockView x) {
    return normalize(x,l.input) && attention_moe(l) && add(x) &&
           normalize(state,l.post) && feed_forward(l);
  }

};

static id<MTLComputePipelineState> moe_attention(const BlockRun &s) {
  if (s.m > 1 && s.end() < 32) return nil;
  if (s.dim() != 48)
    return s.m == 1 ? vector_attention_pipeline(s) : online_pipeline(s);
  static auto vector = load_pipeline(@"block_vector48");
  static auto online = load_pipeline(@"block_online48");
  auto pipe = s.m == 1 ? vector : online;
  return pipe.threadExecutionWidth == 32 &&
         pipe.maxTotalThreadsPerThreadgroup >= (s.m == 1 ? 256 : 32) &&
         pipe.staticThreadgroupMemoryLength <= device.maxThreadgroupMemoryLength ? pipe : nil;
}

static bool submit_moe(BlockRun s, const std::vector<MoeLayer> &layers, size_t e) {
  if (!ensure_device()) return false;
  BlockHead head;
  if (!head.prepare(s)) return false;
  auto attention = moe_attention(s);
  if (!attention && s.m == 1) return false;
  const auto *gate = layers.front().gate;
  size_t h = gate->bf_cols ? gate->bf_cols : gate->cols;
  size_t w = s.count(), k = s.kv*s.dim();
  bool batch = s.m >= 4*e && s.m >= 32;
  size_t scores = attention ? 0 : s.m*s.heads*s.end();
  size_t sizes[] = {std::max(head.words(s.vocab()),batch?2*w:w),std::max(w,2*s.m*h),
                    std::max(s.m*moe_separate_v(s.width(),h,k),4*s.m+(batch?e*(s.m+1):0)),
                    (batch ? w : 2*w)+scores+1};
  auto split = window_split(s, moe_split);
  sizes[3] += s.token_words();
  if (!split.reserve(s, sizes)) return false;
  if (!bind_inputs(s)) return false;
  for (auto &l : layers)
    if (!bind_layer(l,s.start) || !l.router->bind() || !l.router->eligible()) return false;
  if (s.weight && (!s.weight->bind() || !s.weight->eligible() ||
                   !s.gain->bind() || !s.gain->eligible())) return false;
  auto cmd = [queue commandBuffer];
  if (!cmd) return false;
  MoeEncoder enc(cmd,s,attention,e,h,batch);
  enc.split = split;
  enc.serial = [cmd computeCommandEncoder];
  if (!enc.serial) return false;
  if (s.m == 1) enc.gemv = attention; // Use vector attention in attend().
  if (!submit_window(s, enc, layers, head, moe_split)) {
    for (auto &l : layers) l.keys->range = l.values->range = Resident::Unknown;
    if (trace & 2) fprintf(stderr,"tensor path=moe-rejected\n");
    return false;
  }
  for (auto &l : layers)
    for (auto r : {l.keys,l.values})
      if (s.end() == r->rows) r->range = Resident::Safe;
  s.publish_head();
  s.publish_residual();
  if (trace & 2)
    fprintf(stderr,"tensor path=moe-stats rows=%zu layers=%zu submissions=%zu steps=%zu tiled=%d greedy=%d vocab=%zu "
            "publish_bytes=%zu head_bytes=%zu kv_write_bytes=%zu scratch_bytes=%zu gpu_ms=%.3f head_pair_bytes=%zu kv_group=%zu stripes=%zu bf_experts=%d bf_head=%d local_group_steps=%zu bf_attention=%d\n",
            s.m,layers.size(),enc.submissions,s.steps,int(batch),int(s.greedy),s.vocab(),s.publish_bytes(),4*s.logits.len,8*k*s.span()*layers.size(),
            4*(sizes[0]+sizes[1]+sizes[2]+sizes[3]),enc.gpu_ms,head.pairs*8,split.group,split.stripes,
            int(gate->bf_cols!=0),int(s.weight && s.weight->bf_cols),enc.local_group_steps,int(layers.front().q->routed_bf16));
  return true;
}
