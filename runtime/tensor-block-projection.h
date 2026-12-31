// Called under gpu_lock after device initialization. SIMD matrix
// projections mask partial row tiles and use 32-column, 16-depth steps.
static id<MTLComputePipelineState> block_matrix_pipeline(size_t m, size_t n,
                                                         size_t k) {
  if (!m || n % 32 || k % 16)
    return nil;
  static auto pipe = load_pipeline(@"block_mma");
  return pipe.threadExecutionWidth == 32 && block_tile_fits(pipe) ? pipe : nil;
}

// Use cooperative matrix operations only when both the embedded
// library and the running device support Metal 4.
static id<MTLComputePipelineState> block_tensor_pipeline(NSString *name, size_t threads = 64) {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
  if (@available(macOS 26.0, *)) {
    if ([device supportsFamily:MTLGPUFamilyMetal4]) {
      auto pipe = load_pipeline(name);
      if (pipe.threadExecutionWidth == 32 && pipe.maxTotalThreadsPerThreadgroup >= threads &&
          pipe.staticThreadgroupMemoryLength <= device.maxThreadgroupMemoryLength)
        return pipe;
    }
  }
#endif
  return nil;
}

static id<MTLComputePipelineState> cached_tensor_pipeline(bool compact) {
  if (compact) {
    static auto bf = block_tensor_pipeline(@"block_bf_ops", 128);
    return bf;
  }
  // Cache by arithmetic contract, including when the caller changes
  // precision while reusing the same resident weights.
  if (relaxed_products) {
    static auto fast = block_tensor_pipeline(@"block_fp_relaxed_ops");
    return fast;
  }
  static auto fp = block_tensor_pipeline(@"block_fp_ops");
  return fp;
}

struct ProjectionTile {
  id<MTLComputePipelineState> pipe = nil;
  size_t rows = 32, cols = 32, threads = 64;
  bool cooperative = false, reuse_input = false;
};

// Keep two SIMD groups per tile for small grids. A sufficiently large
// grid exposes independent work even with one group owning the tile.
static id<MTLComputePipelineState> compact_projection(size_t m, size_t n,
                                                      bool rotary, size_t &threads) {
  constexpr size_t min_tiles = 256;
  if (((m + 31) / 32) * (n / 64) >= min_tiles) {
    static id<MTLComputePipelineState> single[2];
    auto &pipe = single[rotary];
    if (!pipe)
      pipe = block_tensor_pipeline(rotary ? @"block_bf_qkv_single" : @"block_bf_epilogue_single", 32);
    if (pipe) {
      threads = 32;
      return pipe;
    }
  }
  threads = 64;
  static id<MTLComputePipelineState> dual[2];
  auto &pipe = dual[rotary];
  if (!pipe)
    pipe = block_tensor_pipeline(rotary ? @"block_bf_qkv" : @"block_bf_epilogue");
  return pipe;
}

// Two SIMD groups per FP32 rectangle expose extra independent tiles
// without reducing activation reuse across columns. Compact products
// keep four groups per square and can fall back to the portable wide tile.
static ProjectionTile projection_tile(size_t m, size_t n, size_t k, bool compact, bool panels16) {
  if (!panels16 && cooperative_shape(m, n, k, compact) && (!compact || m > 32)) {
    if (auto pipe = cached_tensor_pipeline(compact)) {
      if (compact)
        return {pipe, 64, 64, 128, true};
      return {pipe, 32, 64, 64, true};
    }
  }
  if (m % 64 == 0 && n % 64 == 0 && k % 32 == 0) {
    size_t groups = (m / 64) * (n / 64);
    if (compact && groups >= 64) {
      static auto wide = load_pipeline(@"block_bf_mma_wide");
      if (wide.threadExecutionWidth == 32 && wide.maxTotalThreadsPerThreadgroup >= 256 &&
          wide.staticThreadgroupMemoryLength <= device.maxThreadgroupMemoryLength)
        return {wide, 64, 64, 256};
    }
  }
  if (!compact)
    return {block_matrix_pipeline(m, n, k)};
  if (!m || n % 32 || k % 16)
    return {};
  static auto pipe = load_pipeline(@"block_bf_mma");
  return {pipe.threadExecutionWidth == 32 && block_tile_fits(pipe) ? pipe : nil};
}
