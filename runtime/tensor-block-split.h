// Share each KV load among adjacent queries with the same KV head.
// Amortize a second dispatch and FP32 partials over a long prefix.
struct SplitAttention {
  id<MTLComputePipelineState> scan = nil, merge = nil;
  size_t group = 1, stripes = 0;

  // RoPE consumes V before the scan. Reuse its slot for partials until
  // the next projection. A tight staging budget keeps vector attention.
  bool reserve(const BlockRun &s, size_t sizes[4]) {
    if (!scan) return reserve_sizes(sizes);
    size_t original = sizes[2];
    sizes[2] = std::max(original, stripes * s.heads * (s.dim() + 2));
    if (reserve_sizes(sizes)) return true;
    *this = {};
    sizes[2] = original;
    return reserve_sizes(sizes);
  }
};

static SplitAttention checked_split(const BlockRun &s, SplitAttention plan) {
  if (plan.scan.threadExecutionWidth != 32 || plan.merge.threadExecutionWidth != 32 ||
      plan.scan.maxTotalThreadsPerThreadgroup < 32 ||
      plan.merge.maxTotalThreadsPerThreadgroup < 256 ||
      s.heads > UINT32_MAX / (plan.stripes * (s.dim() + 2)))
    return {};
  return plan;
}

// Keep the original 32 interleaved stripes and merge order. Wait for
// 16 positions per stripe to amortize the extra dispatch and partials.
static SplitAttention moe_split(const BlockRun &s) {
  constexpr size_t stripes = 32;
  if (s.m != 1 || s.dim() != 48 || (s.heads / s.kv) % 2 || s.end() < 16 * stripes)
    return {};
  static auto scan = load_pipeline(@"block_split48_2");
  static auto merge = load_pipeline(@"block_merge48");
  return checked_split(s, {scan, merge, 2, stripes});
}

static SplitAttention split_attention(const BlockRun &s) {
  if (!s.step || s.dim() != 64 || s.end() < 1024)
    return {};
  size_t ratio = s.heads / s.kv;
  size_t group = ratio % 4 == 0 ? 4 : ratio % 3 == 0 ? 3 : ratio % 2 == 0 ? 2 : 1;
  if (group == 1 || (!s.compact && group != 3))
    return {};
  static id<MTLComputePipelineState> scans[2][3], merges[2];
  auto &scan = scans[s.compact][group - 2];
  auto &merge = merges[s.compact];
  if (!scan) {
    NSString *name = s.compact ? @"block_bf_split64_%zu" : @"block_split64_%zu";
    scan = load_pipeline([NSString stringWithFormat:name, group]);
  }
  if (!merge)
    merge = load_pipeline(s.compact ? @"block_bf_merge_vector" : @"block_merge_vector");
  size_t stripes = s.compact && group >= 3 ? 128 : 64;
  return checked_split(s, {scan, merge, group, stripes});
}

// Share KV loads without a second dispatch for medium FP32 prefixes.
// Eight to sixteen positions per stripe amortize the local transpose.
// At width 64, retain at least one pair per SIMD group in the tile
// across the grid to compensate for the higher register pressure.
static id<MTLComputePipelineState> local_pair(const BlockRun &s) {
  constexpr size_t stripes = 32, threads = 8 * stripes;
  if (s.compact || s.end() < 8 * stripes || s.end() >= 16 * stripes ||
      (s.heads / s.kv) % 2 || (s.dim() != 48 && s.dim() != 64) ||
      (s.dim() == 64 && s.heads / 2 < threads / 32))
    return nil;
  static id<MTLComputePipelineState> cache[2];
  auto &pipe = cache[s.dim() == 64];
  if (!pipe)
    pipe = load_pipeline(s.dim() == 64 ? @"block_group64_2" : @"block_group48_2");
  return pipe.threadExecutionWidth == 32 &&
                 pipe.maxTotalThreadsPerThreadgroup >= threads &&
                 pipe.staticThreadgroupMemoryLength <= device.maxThreadgroupMemoryLength
             ? pipe
             : nil;
}
