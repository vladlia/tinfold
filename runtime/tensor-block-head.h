// Select before reserving scratch. Both formats share the same output
// layout. Each 32-lane group compares four scores per lane.
struct BlockHead {
  id<MTLComputePipelineState> project = nil, reduce = nil;
  size_t pairs = 0;

  size_t words(size_t vocab) const { return pairs ? 2 * pairs : vocab; }
  static bool supports(id<MTLComputePipelineState> pipe, size_t threads) {
    return pipe && pipe.threadExecutionWidth == 32 &&
           pipe.maxTotalThreadsPerThreadgroup >= threads &&
           pipe.staticThreadgroupMemoryLength <= device.maxThreadgroupMemoryLength;
  }

  // Pipeline caches are protected by gpu_lock. A declined fused kernel
  // can still use the ordinary projection and standalone GPU argmax.
  bool prepare(const BlockRun &s) {
    if (!s.weight) return true;
    if (!ensure_device()) return false;
    bool bf = s.weight->bf_cols != 0;
    static id<MTLComputePipelineState> fused[2], plain[2];
    if (s.greedy) {
      if (!fused[bf])
        fused[bf] = load_pipeline(bf ? @"block_head_greedy" : @"moe_head_greedy");
      static auto merge = load_pipeline(@"block_greedy_merge");
      if (supports(fused[bf], 32) && supports(merge, 256)) {
        project = fused[bf];
        reduce = merge;
        pairs = (s.vocab() + 127) / 128;
        return true;
      }
      static auto scan = load_pipeline(@"block_greedy");
      if (!supports(scan, 256)) return false;
      reduce = scan;
    }
    if (!plain[bf])
      plain[bf] = load_pipeline(bf ? @"block_head" : @"moe_head");
    project = plain[bf];
    return project != nil;
  }
};
