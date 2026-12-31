// Normalize each query head, rotate its leading channels, and retain
// the interleaved gate until after causal grouped attention.
struct Attention {
  size_t rows, start, heads, kv, pairs;

  // Use a second stripe per SIMD lane for more than 32 positions per
  // lane. A pair of queries shares K/V when the grouping ratio allows.
  size_t stripes() const { return start + rows > 32 * 32 ? 64 : 32; }
  size_t team() const { return kv && (heads / kv) % 2 == 0 ? 2 : 1; }
  size_t scratch() const {
    // Decode holds a peak, mass, and 128 numerators per stripe and head.
    if (rows == 1)
      return (2 * 128 + 130 * stripes()) * heads;
    // Interleaved Q and gate, plus one plane shared by K and output.
    return 3 * rows * 128 * heads;
  }

  // Prefix is committed and read-only. Pending KV starts at position prefix
  // and includes every earlier append in the same transaction.
  bool decode(id<MTLComputeCommandEncoder> enc, Pass x, Resident *const *w,
              Pass co, Pass si, Pass keys, Pass values, Pass work, Pass output,
              Pass bad, Pass prefix_keys, Pass prefix_values,
              size_t prefix) const {
    static auto project = load_pipeline(@"hybrid_step_qkv");
    static auto partial = load_pipeline(@"hybrid_step_partial");
    static auto merge = load_pipeline(@"hybrid_step_merge");
    if (rows != 1 || prefix > start || !kv || !heads || heads % kv || !pairs ||
        pairs > 64 || pairs % 4 ||
        heads > UINT32_MAX / (512 + 130 * stripes()) ||
        !delta::suitable(project) || !delta::suitable(partial) ||
        !delta::suitable(merge))
      return false;
    uint32_t d[] = {uint32_t(heads),          uint32_t(kv),
                    uint32_t(w[0]->rows),     uint32_t(start + 1),
                    uint32_t(start - prefix), uint32_t(stripes()),
                    uint32_t(team()),         uint32_t(pairs),
                    uint32_t(w[0]->panels16), uint32_t(w[1]->panels16),
                    uint32_t(w[2]->panels16), uint32_t(prefix)};
    auto run = [&](id<MTLComputePipelineState> p, size_t a, size_t b,
                   std::initializer_list<Pass> args) {
      [enc setComputePipelineState:p];
      size_t i = 0;
      for (auto &arg : args)
        arg.bind(enc, i++);
      [enc setBytes:d length:sizeof d atIndex:i];
      [enc dispatchThreadgroups:MTLSizeMake(a, b, 1)
          threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    };
    size_t width = heads * 128;
    // Partial attention is the final reader of query.
    Pass query = work, gate = work.at(width), attended = query,
         tmp = work.at(2 * width);
    run(project, 2 * (heads + kv), 1,
        {x, w[0]->metal, w[1]->metal, w[2]->metal, w[4]->metal, w[5]->metal, co,
         si, query, gate, keys, values, bad});
    run(partial, stripes(), heads / team(),
        {query, keys, values, tmp, prefix_keys, prefix_values});
    run(merge, 32, heads, {tmp, gate, attended, bad});
    return delta::project(enc, 1, attended, w[3], output, bad, true);
  }

  void launch(id<MTLComputeCommandEncoder> enc,
              id<MTLComputePipelineState> pipe, size_t x, size_t y,
              std::initializer_list<Pass> args, bool dims = true) const {
    [enc setComputePipelineState:pipe];
    size_t i = 0;
    for (auto &arg : args)
      arg.bind(enc, i++);
    if (dims) {
      // Prefix dimensions follow block_online128. The extra element
      // describes the half-width of the rotary prefix for hybrid_prepare.
      float scale = 0.08838834764831845f; // rsqrt(128)
      uint32_t d[] = {
          uint32_t(heads), uint32_t(kv),   128, uint32_t(start + rows),
          uint32_t(start), uint32_t(rows), 0,   uint32_t(pairs)};
      memcpy(&d[6], &scale, sizeof scale);
      [enc setBytes:d length:sizeof d atIndex:i];
    }
    [enc dispatchThreadgroups:MTLSizeMake(x, y, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
  }

  bool encode(id<MTLComputeCommandEncoder> enc, Pass x, Resident *const *w,
              Pass co, Pass si, Pass keys, Pass values, Pass work, Pass output,
              Pass bad) const {
    static auto prepare = load_pipeline(@"hybrid_prepare");
    static auto online = load_pipeline(@"hybrid_online128");
    static auto gate = load_pipeline(@"hybrid_gate");
    if (!delta::suitable(prepare) || !delta::suitable(online) ||
        !delta::suitable(gate) || start + rows < 8 || !pairs || pairs % 4 ||
        pairs > 64 || !kv || !heads || heads % kv)
      return false;

    size_t width = rows * heads * 128;
    Pass qg = work, k = work.at(2 * width);
    Pass v = values.at(start * kv * 128);
    if (!delta::project(enc, rows, x, w[0], qg, bad) ||
        !delta::project(enc, rows, x, w[1], k, bad) ||
        !delta::project(enc, rows, x, w[2], v, bad))
      return false;

    launch(enc, prepare, heads + kv, rows,
           {qg, k, w[4]->metal, w[5]->metal, co, si, keys, bad});
    Pass attended = k;
    launch(enc, online, (rows * (heads / kv) + 7) / 8, kv,
           {qg, keys, values, attended, bad});
    launch(enc, gate, rows * heads, 1, {qg, attended, bad}, false);
    return delta::project(enc, rows, attended, w[3], output, bad, true);
  }
};
