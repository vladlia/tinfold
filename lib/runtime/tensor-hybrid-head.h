// Depth-major BF16 tables with FP32 residual and normalized rows.
// The caller checks eligibility and keeps intermediate IDs private until
// the whole continuation has completed without a rejection.
struct Head {
  Resident *embed, *gain, *weight;

  bool valid(size_t width) const {
    size_t n = weight ? weight->bf_cols : 0;
    return width && width % 4 == 0 && n && n <= (1u << 24) && n % 4 == 0 &&
           width <= UINT32_MAX / n && matrix(weight, width, n, true) &&
           matrix(embed, width, n, true) && matrix(gain, 1, width) &&
           !embed->panels16 && !weight->panels16;
  }

  size_t pairs() const { return (weight->bf_cols + 127) / 128; }
  size_t scratch() const {
    return weight->rows + std::max(weight->rows, 2 * pairs());
  }

  bool gather(id<MTLComputeCommandEncoder> enc, Pass token, Pass x,
              Pass bad) const {
    static auto p = load_pipeline(@"block_gather_bf");
    if (!delta::suitable(p))
      return false;
    uint32_t d[] = {uint32_t(embed->rows), uint32_t(embed->bf_cols)};
    [enc setComputePipelineState:p];
    [enc setBuffer:embed->metal offset:0 atIndex:0];
    token.bind(enc, 1);
    x.bind(enc, 2);
    bad.bind(enc, 3);
    [enc setBytes:d length:sizeof d atIndex:4];
    [enc dispatchThreadgroups:MTLSizeMake((embed->rows + 31) / 32, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    return true;
  }

  bool greedy(id<MTLComputeCommandEncoder> enc, Pass x, Pass work, Pass token,
              Pass bad) const {
    static auto norm = load_pipeline(@"hybrid_norm");
    static auto head = load_pipeline(@"block_head_greedy");
    static auto merge = load_pipeline(@"block_greedy_merge");
    if (!delta::suitable(norm) || !delta::suitable(head) ||
        !delta::suitable(merge) || merge.maxTotalThreadsPerThreadgroup < 256)
      return false;

    // The unused residual copy becomes the partial pair array. Never
    // overwrite x, which is the committed result if this step succeeds.
    Pass partial = work.at(weight->rows);
    uint32_t shape[] = {1, uint32_t(weight->rows), 0};
    [enc setComputePipelineState:norm];
    x.bind(enc, 0);
    x.bind(enc, 1);
    [enc setBuffer:gain->metal offset:0 atIndex:2];
    partial.bind(enc, 3);
    work.bind(enc, 4);
    [enc setBytes:shape length:sizeof shape atIndex:5];
    bad.bind(enc, 6);
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];

    uint32_t d[] = {1, uint32_t(weight->bf_cols), uint32_t(weight->rows)};
    [enc setComputePipelineState:head];
    work.bind(enc, 0);
    [enc setBuffer:weight->metal offset:0 atIndex:1];
    partial.bind(enc, 2);
    [enc setBytes:d length:sizeof d atIndex:3];
    [enc dispatchThreadgroups:MTLSizeMake(pairs(), 1, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];

    uint32_t count = uint32_t(pairs());
    [enc setComputePipelineState:merge];
    partial.bind(enc, 0);
    token.bind(enc, 1);
    [enc setBytes:&count length:sizeof count atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
    return true;
  }
};
