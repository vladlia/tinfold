// Scratch 0..2 alternates between Q/K/V and gate/up/hidden. Buffer 3
// holds the running residual, normalized rows, scores and a rejection word.
// All offsets here are in FP32 elements.
struct BlockView {
  id<MTLBuffer> buf;
  size_t offset;
  BlockView(id<MTLBuffer> b, size_t i = 0) : buf(b), offset(i) {}
};

// A nonzero group width selects dispatchThreadgroups. The default
// dispatches individual threads, including partial SIMD groups.
struct BlockGrid {
  size_t x, y = 1, z = 1, tx = 0, ty = 1, local = 0;
  void dispatch(id<MTLComputeCommandEncoder> enc, size_t lanes) const {
    if (local)
      [enc setThreadgroupMemoryLength:local atIndex:0];
    if (tx)
      [enc dispatchThreadgroups:MTLSizeMake(x, y, z)
          threadsPerThreadgroup:MTLSizeMake(tx, ty, 1)];
    else
      [enc dispatchThreads:MTLSizeMake(x, y, z)
          threadsPerThreadgroup:MTLSizeMake(lanes, 1, 1)];
  }
};

static void encode_grid(id<MTLComputeCommandEncoder> enc,
                        id<MTLComputePipelineState> pipe, BlockGrid grid,
                        std::initializer_list<BlockView> views,
                        std::initializer_list<uint32_t> dims, int slot) {
  [enc setComputePipelineState:pipe];
  size_t i = 0;
  for (auto &v : views) {
    if (int(i) == slot)
      ++i;
    [enc setBuffer:v.buf offset:v.offset * 4 atIndex:i++];
  }
  if (dims.size())
    [enc setBytes:dims.begin()
           length:dims.size() * 4
          atIndex:slot < 0 ? i : size_t(slot)];
  grid.dispatch(enc, pipe.threadExecutionWidth);
}

static bool block_tile_fits(id<MTLComputePipelineState> pipe) {
  return pipe.maxTotalThreadsPerThreadgroup >= 64 &&
         pipe.staticThreadgroupMemoryLength <=
             device.maxThreadgroupMemoryLength;
}

// Share each KV tile once the average prefix spans eight key tiles.
static bool share_kv_tiles(const BlockRun &s) {
  return (s.start + s.m / 2) / 32 >= 8;
}

// Prefer eight SIMD groups. Four groups cover odd multiples of 32 queries
// and need less threadgroup storage and fewer threads.
static id<MTLComputePipelineState> shared_kv_pipeline(const BlockRun &s, size_t &tile) {
  size_t queries = s.m * (s.heads / s.kv);
  if (!share_kv_tiles(s) || queries % 32 || s.dim() != 64)
    return nil;
  static id<MTLComputePipelineState> cache[2][2];
  NSString *fp[] = {@"block_shared64", @"block_shared64_half"};
  NSString *bf[] = {@"block_bf_shared64", @"block_bf_shared64_half"};
  for (size_t i = 0; i < 2; ++i) {
    size_t rows = 64 >> i;
    if (queries % rows)
      continue;
    auto &pipe = cache[s.compact][i];
    if (!pipe)
      pipe = load_pipeline(s.compact ? bf[i] : fp[i]);
    if (pipe.threadExecutionWidth == 32 &&
        pipe.maxTotalThreadsPerThreadgroup >= rows * 4 &&
        pipe.staticThreadgroupMemoryLength <= device.maxThreadgroupMemoryLength) {
      tile = rows;
      return pipe;
    }
  }
  return nil;
}

static id<MTLComputePipelineState> vector_attention_pipeline(const BlockRun &s) {
  if (!ensure_device())
    return nil;
  static id<MTLComputePipelineState> cache[2][3];
  size_t i = s.dim() == 32 ? 0 : s.dim() == 64 ? 1 : 2;
  auto &pipe = cache[s.compact][i];
  if (!pipe) {
    NSString *names[] = {@"block_vector32", @"block_vector64", @"block_vector128"};
    NSString *compact[] = {@"block_bf_vector32", @"block_bf_vector64", @"block_bf_vector128"};
    pipe = load_pipeline(s.compact ? compact[i] : names[i]);
  }
  return pipe.threadExecutionWidth == 32 && pipe.maxTotalThreadsPerThreadgroup >= 256 &&
                 pipe.staticThreadgroupMemoryLength <= device.maxThreadgroupMemoryLength
             ? pipe : nil;
}

// Select once per submission, before budgeting the score workspace.
static id<MTLComputePipelineState> online_pipeline(const BlockRun &s) {
  if (s.end() < 32 || (!s.compact && !s.start && s.m * (s.heads / s.kv) < 8) ||
      !ensure_device())
    return nil;
  static id<MTLComputePipelineState> cache[2][3];
  size_t index;
  switch (s.dim()) {
  case 32: index = 0; break;
  case 64: index = 1; break;
  case 128: index = 2; break;
  default: return nil;
  }
  auto &pipe = cache[s.compact][index];
  if (!pipe) {
    NSString *names[] = {@"block_online32", @"block_online64", @"block_online128"};
    NSString *compact[] = {@"block_bf_online32", @"block_bf_online64", @"block_bf_online128"};
    pipe = load_pipeline(s.compact ? compact[index] : names[index]);
  }
  return pipe.threadExecutionWidth == 32 &&
                 pipe.maxTotalThreadsPerThreadgroup >= 32 &&
                 pipe.staticThreadgroupMemoryLength <= device.maxThreadgroupMemoryLength
             ? pipe
             : nil;
}

#include "tensor-block-projection.h"

#include "tensor-block-split.h"
#include "tensor-block-head.h"

// Two SIMD groups per shared head each remap one 16 × 32 score tile.
static constexpr size_t coop_score_bytes = 2 * 16 * 32 * sizeof(float);

// Indexed by the rounded 16-bit gate. Reserve the table after all V
// and hidden rows so its lifetime spans the entire submission.
struct SiluTable {
  static constexpr size_t words = 1u << 16;
  id<MTLComputePipelineState> fill = nil, apply = nil;
  size_t offset = 0;

  bool reserve(size_t sizes[4], bool reuse) {
    static auto init = load_pipeline(@"block_silu_table");
    static id<MTLComputePipelineState> lookups[2];
    auto &lookup = lookups[reuse];
    if (!lookup)
      lookup = block_tensor_pipeline(reuse ? @"block_bf_pair_table" : @"block_bf_pair_tall_table");
    if (!init || !lookup) return false;
    offset = sizes[2];
    sizes[2] += words;
    if (!reserve_sizes(sizes)) {
      sizes[2] = offset;
      return false;
    }
    fill = init;
    apply = lookup;
    return true;
  }
};

struct BlockEncoder {
  SiluTable silu;
  size_t single_tiles = 0, silu_reads = 0;
  SplitAttention split;
  id<MTLComputePipelineState> local_group = nil;
  size_t local_group_steps = 0;
  id<MTLCommandBuffer> cmd;
  const BlockRun &s;
  id<MTLComputePipelineState> fused;
  size_t query_tile;
  bool allow_mma;
  size_t coop_heads = 0, score_scratch = 0;
  ProjectionTile pair;
  id<MTLComputePipelineState> gemv = nil;
  id<MTLComputeCommandEncoder> serial = nil;
  size_t epilogues = 0, saved_bytes = 0, relaxed_count = 0, pair_saved = 0;
  size_t dispatches = 0, qkv_fusions = 0, gate_pairs = 0, norm_fusions = 0;
  size_t matrix_products = 0, wide_products = 0, tensor_products = 0;
  BlockView state, norm, scores, bad;
  size_t iteration = 0, submissions = 1, split_steps = 0;
  double gpu_ms = 0;
  BlockView angle(Resident *table) const {
    return {table->metal, iteration * table->cols};
  }
  BlockView token(size_t index) const {
    return {buffers[3], s.token_offset() + index};
  }
  bool gather() {
    static id<MTLComputePipelineState> cache[2];
    auto &pipe = cache[s.embedding != nullptr];
    if (!pipe)
      pipe = load_pipeline(s.embedding ? @"block_gather_fp" : @"block_gather_bf");
    auto table = s.embedding ? s.embedding : s.weight;
    return launch(pipe, {s.width()}, {table->metal, token(iteration), state, bad},
                  {uint32_t(s.width()), uint32_t(s.vocab())});
  }
  bool gather_prompt() {
    static auto pipe = load_pipeline(@"block_gather_bf_rows");
    if (!pipe || !s.weight || s.embedding || buffers[0].length < s.m * sizeof(float))
      return false;
    memcpy(buffers[0].contents, s.prompt_ids.data, s.m * sizeof(float));
    return launch(pipe, {s.width(), s.m}, {s.weight->metal, buffers[0], state, bad},
                  {uint32_t(s.width()), uint32_t(s.vocab()), uint32_t(s.m)});
  }
  BlockEncoder(id<MTLCommandBuffer> b, const BlockRun &run,
               id<MTLComputePipelineState> pipe, size_t shared_tile, bool mma)
      : cmd(b), s(run), fused(pipe), query_tile(shared_tile ? shared_tile : 8),
        allow_mma(mma), state(buffers[3]),
        norm(buffers[3], s.count()),
        scores(buffers[3], 2 * s.count()),
        bad(buffers[3], bf_status_offset() / 4) {}

  // Serial dispatches preserve dependencies while reusing one encoder
  // for all the small kernels in a token.
  bool begin_step() {
    static id<MTLComputePipelineState> cache[2];
    auto &pipe = cache[s.compact];
    if (!pipe)
      pipe = load_pipeline(s.compact ? @"block_bf_gemv" : @"block_gemv");
    if (pipe.threadExecutionWidth != 32 || pipe.maxTotalThreadsPerThreadgroup < 32)
      return false;
    gemv = pipe;
    query_tile = 1;
    serial = [cmd computeCommandEncoder];
    return serial != nil;
  }

  bool launch(id<MTLComputePipelineState> pipe, BlockGrid grid,
              std::initializer_list<BlockView> views,
              std::initializer_list<uint32_t> dims = {}, int slot = -1) {
    if (!pipe)
      return false;
    auto enc = serial ?: [cmd computeCommandEncoder];
    if (!enc)
      return false;
    encode_grid(enc, pipe, grid, views, dims, slot);
    ++dispatches;
    if (!serial)
      [enc endEncoding];
    return true;
  }

  bool projections(Resident *a, Resident *b, Resident *c = nullptr) {
    if (!gemv)
      return product(norm, a, buffers[0]) && product(norm, b, buffers[1]) &&
             (!c || product(norm, c, buffers[2]));
    size_t n = a->bf_cols + b->bf_cols + (c ? c->bf_cols : 0);
    return launch(gemv, {n / 16, 1, 1, 32},
                  {norm, a->metal, b->metal, c ? c->metal : b->metal,
                   buffers[0], buffers[1], buffers[2], bad},
                  {uint32_t(a->rows), uint32_t(a->bf_cols), uint32_t(b->bf_cols),
                   uint32_t(a->panels16), uint32_t(b->panels16), uint32_t(c && c->panels16)});
  }
  bool product(BlockView src, Resident *w, id<MTLBuffer> dst) {
    // Only the relaxed projection contract permits matrix reductions.
    auto tile = allow_mma ? projection_tile(s.m, w->bf_cols, w->rows, s.compact, w->panels16)
                          : ProjectionTile{};
    if (tile.pipe) {
      ++matrix_products;
      wide_products += tile.cols == 64;
      tensor_products += tile.cooperative;
      relaxed_count += tile.cooperative && !s.compact && relaxed_products;
      return launch(tile.pipe, {w->bf_cols / tile.cols, (s.m + tile.rows - 1) / tile.rows, 1, 8, tile.threads / 8},
                    {src, w->metal, dst, bad},
                    {uint32_t(s.m), uint32_t(w->bf_cols), uint32_t(w->rows), 1, uint32_t(w->panels16)}, 3);
    }
    if (s.compact || !encode_bf16(cmd, src.buf, w, dst, s.m, true, src.offset))
      return false;
    ++dispatches;
    return true;
  }
  // A standalone residual addition can consume the next gain and emit
  // both state and norm. The projection stays in scratch 0 until then.
  BlockView pending_residual{nil};
  bool normalize(BlockView src, Resident *gain, bool final = false) {
    if (pending_residual.buf) {
      auto residual = pending_residual;
      pending_residual.buf = nil;
      return add_normalized(residual, gain);
    }
    static id<MTLComputePipelineState> cache[2];
    bool compact = s.compact && !final;
    auto &pipe = cache[compact];
    if (!pipe)
      pipe = load_pipeline(compact ? @"block_bf_norm" : @"block_norm");
    // The vocabulary head consumes only the last active residual row.
    size_t rows = final ? 1 : s.m;
    if (final)
      src.offset += (s.m - 1) * s.width();
    if ((rows == 1 || !compact) && s.width() >= 128 && s.width() <= 1024) {
      static auto wide = load_pipeline(@"block_norm_parallel");
      if (wide.threadExecutionWidth == 32 && wide.maxTotalThreadsPerThreadgroup >= 128 &&
          wide.staticThreadgroupMemoryLength <= device.maxThreadgroupMemoryLength)
        return launch(wide, {rows,1,1,128}, {src, gain->metal, norm, bad},
                      {uint32_t(compact), uint32_t(s.width()), uint32_t(s.epsilon)}, 3);
    }
    return launch(pipe, {rows * pipe.threadExecutionWidth},
                  {src, gain->metal, norm, bad},
                  {uint32_t(rows), uint32_t(s.width()), uint32_t(s.epsilon)}, 3);
  }
  // After the last layer Q holds either full scores or (key, id)
  // pairs. Only the final ID needs to survive the merge in K.
  bool output_head(const BlockHead &head) {
    // The last residual has no full-row normalization consumer.
    if (pending_residual.buf && !add(pending_residual)) return false;
    pending_residual.buf = nil;
    if (!s.weight) return true;
    BlockGrid grid = head.pairs ? BlockGrid{head.pairs,1,1,32}
                                : BlockGrid{s.vocab() / 4};
    if (!normalize(state, s.gain, true) ||
        !launch(head.project, grid, {norm, s.weight->metal, buffers[0]},
                {1, uint32_t(s.vocab()), uint32_t(s.width())}))
      return false;
    BlockView winner = s.steps > 1 ? token(iteration + 1) : BlockView(buffers[1]);
    return !s.greedy ||
           launch(head.reduce, {1,1,1,256}, {buffers[0],winner},
                  {uint32_t(head.pairs ? head.pairs : s.vocab())});
  }
  bool add(BlockView src) {
    static id<MTLComputePipelineState> cache[2];
    auto &pipe = cache[s.compact];
    if (!pipe)
      pipe = load_pipeline(s.compact ? @"block_bf_add" : @"block_add");
    return launch(pipe, {s.count()}, {src, buffers[0], state, bad});
  }

  using Dims = std::initializer_list<uint32_t>;
  bool score(const BlockLayer &l, Dims d) {
    size_t rows = s.m * (s.heads / s.kv);
    if (rows >= 32 && s.end() >= 32 && s.dim() % 8 == 0) {
      static auto tile = load_pipeline(@"block_score_tile");
      if (block_tile_fits(tile))
        return launch(tile, {(s.end() + 31) / 32, (rows + 31) / 32, s.kv, 8, 8},
                      {buffers[0], l.keys->metal, scores}, d);
    }
    static auto dot = load_pipeline(@"block_scores");
    return launch(dot, {s.end(), s.heads * s.m},
                  {buffers[0], l.keys->metal, scores}, d);
  }

  bool probabilities(Dims d) {
    size_t rows = s.m * s.heads, bytes = (s.end() * 4 + 15) & ~size_t(15);
    // Reserve room for several concurrent rows. Larger prefixes use the
    // existing global score workspace and a wider threadgroup.
    if (bytes <= device.maxThreadgroupMemoryLength / 4) {
      static auto local = load_pipeline(@"block_local_softmax");
      if (local &&
          local.staticThreadgroupMemoryLength + bytes <=
              device.maxThreadgroupMemoryLength &&
          local.threadExecutionWidth <= local.maxTotalThreadsPerThreadgroup)
        return launch(local, {rows, 1, 1, local.threadExecutionWidth, 1, bytes},
                      {scores, bad}, d);
    }
    static auto softmax = load_pipeline(@"block_softmax");
    return launch(softmax, {rows, 1, 1, 128}, {scores, bad}, d);
  }

  // Once RoPE has consumed Q/K/V, the normalized input is dead until
  // the post-attention norm. Paired gate/up needs no separate up slot,
  // so only the narrower K projection must ever occupy buffer 1.
  BlockView attended() const {
    return pair.pipe ? norm : BlockView(buffers[1]);
  }

  bool values(const BlockLayer &l, Dims d) {
    size_t rows = s.m * (s.heads / s.kv);
    if (rows >= 16 && s.dim() % 32 == 0 && s.end() >= 32 && s.end() % 4 == 0) {
      static auto tile = load_pipeline(@"block_value_tile");
      if (block_tile_fits(tile))
        return launch(tile, {s.dim() / 32, (rows + 15) / 16, s.kv, 8, 8},
                      {scores, l.values->metal, attended(), bad}, d);
    }
    static auto weighted = load_pipeline(@"block_values");
    return launch(weighted, {s.dim(), s.heads * s.m},
                  {scores, l.values->metal, attended(), bad}, d);
  }

  bool attend(const BlockLayer &l, Dims d) {
    if (!fused)
      return score(l, d) && probabilities(d) && values(l, d);
    size_t rows = s.m * (s.heads / s.kv);
    if (split.scan)
      return launch(split.scan, {split.stripes / 4, s.heads / split.group, 1, 32},
                    {buffers[0], l.keys->metal, l.values->metal, buffers[2]}, d, 5) &&
             launch(split.merge, {s.heads, 1, 1, 256}, {buffers[2], attended(), bad}, d);
    if (local_group)
      return launch(local_group, {s.heads / 2, 1, 1, 256},
                    {buffers[0], l.keys->metal, l.values->metal, attended(), bad}, d);
    if (gemv)
      return launch(fused, {s.heads, 1, 1, 256},
                    {buffers[0], l.keys->metal, l.values->metal, attended(), bad}, d);
    if (coop_heads)
      return launch(fused, {s.m / query_tile, s.heads / coop_heads, 1,
                            coop_heads == 1 ? 32 : 64 * coop_heads, 1,
                            coop_heads > 1 ? score_scratch : 0},
                    {buffers[0], l.keys->metal, l.values->metal, attended(), bad}, d);
    size_t groups = (rows + query_tile - 1) / query_tile;
    return launch(fused, {groups, s.kv, 1, query_tile * 4},
                  {buffers[0], l.keys->metal, l.values->metal, attended(), bad}, d);
  }
  size_t intermediate_bytes() const {
    return s.compact ? sizeof(uint16_t) : sizeof(float);
  }
  id<MTLComputePipelineState> epilogue(Resident *w, size_t &threads) const {
    if (gemv || !allow_mma || w->panels16 ||
        !cooperative_shape(s.m, w->bf_cols, w->rows, false))
      return nil;
    if (s.compact)
      return compact_projection(s.m, w->bf_cols, false, threads);
    if (relaxed_products) {
      static auto fast = block_tensor_pipeline(@"block_fp_relaxed_epilogue");
      return fast;
    }
    static auto pipe = block_tensor_pipeline(@"block_fp_epilogue");
    return pipe;
  }
  bool project_into(id<MTLComputePipelineState> pipe, BlockView src, Resident *w,
                    BlockView extra, BlockView dst, bool gate, size_t threads) {
    single_tiles += threads == 32;
    ++matrix_products;
    ++wide_products;
    ++tensor_products;
    ++epilogues;
    relaxed_count += !s.compact && relaxed_products;
    // Avoid writing the intermediate and reading it back in a later kernel.
    saved_bytes += 2 * s.m * w->bf_cols * intermediate_bytes();
    return launch(pipe, {w->bf_cols / 64, (s.m + 31) / 32, 1, 8, threads / 8},
                  {src, w->metal, dst, bad, extra},
                  {uint32_t(s.m), uint32_t(w->bf_cols), uint32_t(w->rows), uint32_t(gate)}, 3);
  }
  id<MTLComputePipelineState> add_norm_pipeline() {
    if (s.compact || s.m == 1 || s.width() < 128 || s.width() > 1024)
      return nil;
    static auto pipe = load_pipeline(@"block_add_norm");
    if (pipe.threadExecutionWidth != 32 || pipe.maxTotalThreadsPerThreadgroup < 128 ||
        pipe.staticThreadgroupMemoryLength > device.maxThreadgroupMemoryLength)
      return nil;
    return pipe;
  }
  bool add_normalized(BlockView src, Resident *gain) {
    auto pipe = add_norm_pipeline();
    ++norm_fusions;
    saved_bytes += s.count() * sizeof(float);
    return launch(pipe, {s.m,1,1,128}, {src, gain->metal, norm, bad, buffers[0], state},
                  {0, uint32_t(s.width()), uint32_t(s.epsilon)}, 3);
  }
  bool project_add(BlockView src, Resident *w, BlockView residual) {
    size_t threads = 64;
    if (auto pipe = epilogue(w, threads))
      return project_into(pipe, src, w, residual, state, false, threads);
    if (!gemv) {
      if (!product(src, w, buffers[0])) return false;
      if (!add_norm_pipeline()) return add(residual);
      pending_residual = residual;
      return true;
    }
    static id<MTLComputePipelineState> cache[2];
    auto &pipe = cache[s.compact];
    if (!pipe)
      pipe = load_pipeline(s.compact ? @"block_bf_gemv_add" : @"block_gemv_add");
    return pipe.threadExecutionWidth == 32 && pipe.maxTotalThreadsPerThreadgroup >= 32 &&
           launch(pipe, {w->bf_cols / 16, 1, 1, 32},
                  {src, w->metal, residual, state, bad},
                  {uint32_t(w->rows), uint32_t(w->bf_cols), uint32_t(w->panels16)});
  }
  id<MTLComputePipelineState> qkv_pipeline(const BlockLayer &l, size_t &threads) const {
    if (gemv || !allow_mma || s.dim() != 64 ||
        l.q->panels16 || l.k->panels16 || l.v->panels16 ||
        !cooperative_shape(s.m, s.width() + 2 * l.k->bf_cols, s.width(), false))
      return nil;
    if (s.compact)
      return compact_projection(s.m, s.width() + 2 * l.k->bf_cols, true, threads);
    if (relaxed_products) {
      static auto fast = block_tensor_pipeline(@"block_relaxed_qkv");
      return fast;
    }
    static auto pipe = block_tensor_pipeline(@"block_qkv");
    return pipe;
  }
  bool rotate_projections(const BlockLayer &l, std::initializer_list<uint32_t> d) {
    size_t threads = 64;
    if (auto pipe = qkv_pipeline(l, threads)) {
      single_tiles += threads == 32;
      ++qkv_fusions;
      matrix_products += 3;
      wide_products += 3;
      tensor_products += 3;
      if (!s.compact && relaxed_products) relaxed_count += 3;
      saved_bytes += 2 * intermediate_bytes() * s.m * (s.width() + 2 * l.k->bf_cols);
      return launch(pipe, {s.heads + 2 * s.kv, (s.m + 31) / 32, 1, 8, threads / 8},
                    {norm, l.q->metal, l.k->metal, l.v->metal, buffers[0],
                     l.keys->metal, l.values->metal, angle(s.cosine), angle(s.sine), bad}, d);
    }
    static id<MTLComputePipelineState> cache[2];
    auto &rope = cache[s.compact];
    if (!rope)
      rope = load_pipeline(s.compact ? @"block_bf_rope" : @"block_rope");
    return projections(l.q, l.k, l.v) &&
           launch(rope, {s.count() / 2},
                  {buffers[0], buffers[1], buffers[2], angle(s.cosine),
                   angle(s.sine), l.keys->metal, l.values->metal, bad},
                  d);
  }
  bool attention(const BlockLayer &l, BlockView input) {
    float scale = 1.f / sqrtf(float(s.dim()));
    uint32_t bits;
    memcpy(&bits, &scale, 4);
    std::initializer_list<uint32_t> d = {uint32_t(s.heads),
                                         uint32_t(s.kv),
                                         uint32_t(s.dim()),
                                         uint32_t(s.end()),
                                         uint32_t(s.start),
                                         uint32_t(s.m),
                                         bits, uint32_t(split.stripes)};
    return rotate_projections(l, d) &&
           attend(l, d) &&
           project_add(attended(), l.o, input);
  }
  bool swiglu(const BlockLayer &l) {
    static id<MTLComputePipelineState> cache[2];
    auto &gate = cache[s.compact];
    if (!gate)
      gate = load_pipeline(s.compact ? @"block_bf_swiglu" : @"block_swiglu");
    BlockGrid grid{s.m * l.gate->bf_cols};
    std::initializer_list<BlockView> views = {buffers[0], buffers[1], buffers[2], bad};
    return launch(gate, grid, views, {gemv ? l.down->min_input_bits : 71u << 23});
  }
  bool paired_gate(const BlockLayer &l) {
    auto w = l.gate;
    ++gate_pairs;
    if (pair.reuse_input)
      pair_saved += s.count() * sizeof(uint16_t) * (w->bf_cols / pair.cols);
    matrix_products += 2;
    tensor_products += 2;
    relaxed_count += !s.compact && relaxed_products ? 2 : 0;
    // Both gate and up projections stay local until the SwiGLU store.
    saved_bytes += 4 * s.m * w->bf_cols * intermediate_bytes();
    BlockGrid grid{w->bf_cols / pair.cols, (s.m + pair.rows - 1) / pair.rows, 1, 8, pair.threads / 8};
    Dims d = {uint32_t(s.m), uint32_t(w->bf_cols), uint32_t(w->rows)};
    if (silu.fill) {
      BlockView table(buffers[2], silu.offset);
      if (gate_pairs == 1 && !launch(silu.fill, {SiluTable::words}, {table, bad}))
        return false;
      silu_reads += s.m * w->bf_cols * sizeof(float);
      return launch(silu.apply, grid, {norm, w->metal, buffers[2], bad, l.up->metal, table}, d, 3);
    }
    return launch(pair.pipe, grid, {norm, w->metal, buffers[2], bad, l.up->metal}, d, 3);
  }
  bool hidden(const BlockLayer &l) {
    if (pair.pipe)
      return paired_gate(l);
    // The compact epilogue takes an FP32 residual. A mixed gate/up
    // layout must keep both BF16 temporaries and standalone SwiGLU.
    size_t threads = 64;
    if (auto pipe = s.compact ? nil : epilogue(l.up, threads)) {
      return product(norm, l.gate, buffers[0]) &&
             project_into(pipe, norm, l.up, buffers[0], buffers[2], true, threads);
    }
    return projections(l.gate, l.up) && swiglu(l);
  }
  bool encode(const BlockLayer &l, BlockView input) {
    return normalize(input, l.input) && attention(l, input) &&
           normalize(state, l.post) && hidden(l) &&
           project_add(buffers[2], l.down, state);
  }
};

static bool bind_layer(const BlockLayer &l, size_t start) {
  for (auto r : {l.q, l.k, l.v, l.o, l.gate, l.up, l.down, l.input, l.post})
    if (!r->bind() || !r->eligible())
      return false;
  // Packed caches are zeroed on creation and writable only by checked
  // compact kernels. A float scan would interpret pairs as one value.
  if (l.keys->bf_cache)
    return l.keys->bind() && l.values->bind();
  return bind_prefix(l.keys, start) && bind_prefix(l.values, start);
}

#include "tensor-continuation.h"

// Choose before reserving scratch. Buffers 0 and 1 can shrink to the
// Q and K widths only when no layer needs separate gate/up outputs.
static ProjectionTile paired_pipeline(
    const BlockRun &s, const std::vector<BlockLayer> &layers) {
  if (!s.fast || s.step ||
      !cooperative_shape(s.m, layers.front().gate->bf_cols, s.width(), false))
    return {};
  for (const auto &l : layers)
    if (l.gate->panels16 || l.up->panels16)
      return {};
  if (!ensure_device())
    return {};
  if (s.m % 64 == 0 && (s.compact || relaxed_products)) {
    // On tall activation matrices, share each input fragment between
    // both products. Shorter grids benefit from sharing the weight tile.
    if (s.compact && s.m >= s.width()) {
      static auto reuse = block_tensor_pipeline(@"block_bf_pair_reuse");
      if (reuse)
        return {reuse, 64, 32, 64, true, true};
    }
    static id<MTLComputePipelineState> tall[2];
    auto &pipe = tall[s.compact];
    if (!pipe)
      pipe = block_tensor_pipeline(s.compact ? @"block_bf_pair_tall" : @"block_relaxed_pair_tall");
    if (pipe)
      return {pipe, 64, 32, 64, true};
  }
  if (s.compact) {
    static auto bf = block_tensor_pipeline(@"block_bf_pair");
    return {bf, 32, 32, 64, true};
  }
  if (relaxed_products) {
    static auto fast = block_tensor_pipeline(@"block_relaxed_pair");
    return {fast, 32, 32, 64, true};
  }
  static auto pipe = block_tensor_pipeline(@"block_pair");
  return {pipe, 32, 32, 64, true};
}

static bool reserve_block_scratch(const BlockRun &s, const BlockLayer &layer,
                                  BlockHead &head, bool fused, bool paired, SiluTable &silu, bool lookup,
                                  bool reuse, SplitAttention &split, size_t sizes[4]) {
  size_t score_words = fused ? 0 : s.m * s.heads * s.end();
  size_t h = s.m * layer.gate->bf_cols, w = s.count();
  sizes[0] = paired ? w : std::max(h, w);
  sizes[1] = paired ? s.m * s.dim() * s.kv : sizes[0];
  sizes[2] = std::max(h, s.m * s.dim() * s.kv);
  sizes[3] = 2 * w + score_words + 1;
  if (s.compact) {
    for (size_t i = 0; i < 3; ++i)
      sizes[i] /= 2;
    sizes[3] = w + w / 2 + 1;
  }
  // The final projection reuses the dead Q buffer and needs an FP32
  // normalized row even when intermediate activations are compact.
  if (s.weight) {
    if (!s.weight->bind() || !s.weight->eligible() ||
        !s.gain->bind() || !s.gain->eligible())
      return false;
    sizes[0] = std::max(sizes[0], head.words(s.vocab()));
    sizes[3] = std::max(sizes[3], w + s.width() + 1);
  }
  sizes[3] += s.token_words();
  if (lookup && silu.reserve(sizes, reuse)) return true;
  return split.reserve(s, sizes);
}

static void publish_blocks(BlockRun &s, const std::vector<BlockLayer> &layers) {
  // Accepted writes are stage-safe. Preserve a known-safe suffix and
  // avoid rescanning committed KV on the next chunk.
  for (auto &l : layers)
    for (auto r : {l.keys, l.values})
      if (s.end() == r->rows || r->range != Resident::Safe)
        r->range = s.end() == r->rows ? Resident::Safe : Resident::Unknown;
  s.publish_head();
  s.publish_residual();
}

struct BlockAttentionPlan {
  id<MTLComputePipelineState> pipe = nil;
  size_t rows = 0, heads = 0, score_scratch = 0;
};

// The two groups per head share one KV tile. Only the strict compact
// pipeline needs additional scratch to exchange score layouts.
static BlockAttentionPlan cooperative_attention(const BlockRun &s, bool remap) {
  const size_t ratio = s.heads / s.kv;
  if (ratio > 1 && share_kv_tiles(s) && !s.compact) {
    static auto shared = block_tensor_pipeline(@"block_coop_shared64", 128);
    if (shared) {
      size_t limit = shared.maxTotalThreadsPerThreadgroup / 64;
      for (size_t n = std::min(limit, ratio); n > 1; --n)
        if (ratio % n == 0)
          return {shared, 32, n, 0};
    }
  }
  if (remap) {
    static auto bf = block_tensor_pipeline(@"block_coop_bf64", 32);
    return {bf, 16, 1, coop_score_bytes / 2};
  }
  if (s.compact) {
    static auto bf = block_tensor_pipeline(@"block_coop_bf_relaxed64", 32);
    return {bf, 16, 1};
  }
  static auto pipe = block_tensor_pipeline(@"block_coop64", 32);
  return {pipe, 16, 1};
}

static constexpr size_t coop_keys = 32;
// Count logical KV loads in the online prefill kernels. Each query
// workgroup fetches complete 32-position fragments including masked
// elements. This is independent of physical cache hits and DRAM traffic.
static size_t online_kv_bytes(const BlockEncoder &enc, size_t layers) {
  const auto &s = enc.s;
  if (!enc.fused || s.step)
    return 0;
  const size_t kv_bytes = s.dim() * (s.compact ? 4 : 8);
  if (enc.coop_heads) {
    size_t tiles = s.m / enc.query_tile;
    size_t rows = 0;
    for (size_t i = 1; i <= tiles; ++i)
      rows += s.start + (i * enc.query_tile + coop_keys - 1) / coop_keys * coop_keys;
    return rows * layers * (s.heads / enc.coop_heads) * kv_bytes;
  }
  size_t ratio = s.heads / s.kv, queries = s.m * ratio, positions = 0;
  for (size_t first = 0; first < queries; first += enc.query_tile) {
    size_t last = std::min(first + enc.query_tile, queries) - 1;
    size_t visible = s.start + last / ratio + 1;
    positions += (visible + 31) / 32 * 32;
  }
  return positions * layers * s.kv * kv_bytes;
}

static BlockAttentionPlan plan_attention(const BlockRun &s, bool online) {
  if (s.step) return {vector_attention_pipeline(s)};
  auto fused = online ? online_pipeline(s) : nil;
  if (!fused) return {};
  if (s.fast && s.dim() == 64 && s.m % coop_keys == 0 && s.start % coop_keys == 0) {
    BlockAttentionPlan plan;
    if (relaxed_products)
      plan = cooperative_attention(s, false);
    if (!plan.pipe && s.compact)
      plan = cooperative_attention(s, true);
    if (plan.pipe) return plan;
  }
  size_t rows = 0;
  if (auto shared = shared_kv_pipeline(s, rows))
    return {shared, rows};
  return {fused};
}

static void trace_blocks(const BlockEncoder &enc, const BlockHead &head,
                         size_t layers, const size_t sizes[4]) {
  const auto &s = enc.s;
  const size_t kv_bytes = online_kv_bytes(enc, layers);
  // Each compact KV tile visits the score scratch once in each direction.
  const size_t score_bytes = enc.score_scratch
      ? kv_bytes / (coop_keys * s.dim() * 2 * sizeof(uint16_t)) * enc.score_scratch * 2
      : 0;
  const char *attention = s.step ? "vector" : enc.coop_heads ? "cooperative" :
                          enc.fused ? "online" : "ordered";
  fprintf(
      stderr,
      "tensor path=block-stats blocks=%zu rows=%zu submissions=%zu steps=%zu "
      "dispatches=%zu attention=%s query_tile=%zu matrix_products=%zu "
      "publish_bytes=%zu kv_write_bytes=%zu scratch_bytes=%zu gpu_ms=%.3f compact=%d wide_products=%zu tensor_products=%zu head_bytes=%zu kv_group=%zu stripes=%zu greedy=%d vocab=%zu head_pair_bytes=%zu local_group_steps=%zu epilogues=%zu avoided_bytes=%zu relaxed_products=%zu "
      "qkv_fusions=%zu gate_pairs=%zu norm_fusions=%zu online_kv_bytes=%zu pair_rows=%zu pair_input_saved_bytes=%zu score_remap_bytes=%zu single_projections=%zu silu_read_bytes=%zu\n",
      layers, s.m, enc.submissions, s.steps,
      enc.dispatches,
      attention, enc.fused ? enc.query_tile : 0,
      enc.matrix_products, s.publish_bytes(),
      layers * s.span() * s.kv * s.dim() * (s.compact ? 4 : 8),
      (sizes[0] + sizes[1] + sizes[2] + sizes[3]) * 4,
      enc.gpu_ms, int(s.compact), enc.wide_products, enc.tensor_products, s.logits.len * 4, enc.coop_heads ? enc.coop_heads : enc.split.group, enc.split.stripes, int(s.greedy), s.vocab(), head.pairs * 8, enc.local_group_steps, enc.epilogues, enc.saved_bytes, enc.relaxed_count,
      enc.qkv_fusions, enc.gate_pairs, enc.norm_fusions,
      kv_bytes, enc.pair.pipe ? enc.pair.rows : 0, enc.pair_saved, score_bytes,
      enc.single_tiles, enc.silu_reads);
}

static bool submit_blocks(BlockRun s,
                          const std::vector<BlockLayer> &layers, bool online,
                          bool mma) {
  BlockHead head;
  if (!head.prepare(s)) return false;
  auto attention = plan_attention(s, online);
  if ((s.compact || s.step) && !attention.pipe)
    return false;
  auto split = window_split(s, split_attention);
  size_t sizes[4];
  auto pair = paired_pipeline(s, layers);
  SiluTable silu;
  // Require at least four table uses per entry on average.
  bool lookup = s.compact && pair.pipe && pair.rows == 64 &&
      s.m * layers.front().gate->bf_cols >= (4 * SiluTable::words + layers.size() - 1) / layers.size();
  if (!reserve_block_scratch(s, layers.front(), head, attention.pipe != nil, pair.pipe != nil,
                             silu, lookup, pair.reuse_input, split, sizes))
    return false;
  if (!bind_inputs(s))
    return false;
  for (auto &l : layers)
    if (!bind_layer(l, s.start))
      return false;
  auto cmd = [queue commandBuffer];
  if (!cmd)
    return false;
  BlockEncoder enc(cmd, s, attention.pipe, attention.rows, mma);
  enc.coop_heads = attention.heads;
  enc.score_scratch = attention.score_scratch;
  enc.pair = pair;
  enc.silu = silu;
  enc.split = split;
  if (s.step && !enc.begin_step())
    return false;
  if (!submit_window(s, enc, layers, head, split_attention)) {
    for (auto &l : layers)
      l.keys->range = l.values->range = Resident::Unknown;
    if (trace & 2)
      fprintf(stderr, "tensor path=blocks-rejected\n");
    return false;
  }
  publish_blocks(s, layers);
  if (trace & 2) trace_blocks(enc, head, layers.size(), sizes);
  return true;
}
