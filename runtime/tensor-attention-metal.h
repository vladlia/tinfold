// Keep normalization on the host for identical division and exp rounding.
// Buffer 0 contains queries followed by staged output. Never publish a
// partially completed chunk or bind caller output for speculative writes.
static bool encode_attention(id<MTLCommandBuffer> cmd,
                             id<MTLComputePipelineState> pipeline, Attention a,
                             size_t row, size_t count, bool scores,
                             id<MTLBuffer> input, id<MTLBuffer> cache,
                             id<MTLBuffer> output, size_t offset,
                             bool per_head = false) {
  id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  [enc setComputePipelineState:pipeline];
  [enc setBuffer:input offset:0 atIndex:0];
  [enc setBuffer:cache offset:0 atIndex:1];
  [enc setBuffer:output offset:offset atIndex:2];
  uint32_t dims[] = {uint32_t(a.heads),
                     uint32_t(a.kv),
                     uint32_t(a.width),
                     uint32_t(a.positions()),
                     uint32_t(a.visible(row) - 1),
                     uint32_t(row)};
  [enc setBytes:dims length:sizeof dims atIndex:3];
  size_t n = scores ? a.visible(row + count - 1) : a.width;
  [enc dispatchThreads:MTLSizeMake(n,
                                   count * (per_head
                                                ? a.heads
                                                : a.kv * ((a.group() + 7) / 8)),
                                   1)
      threadsPerThreadgroup:MTLSizeMake(pipeline.threadExecutionWidth, 1, 1)];
  [enc endEncoding];
  return true;
}

static bool attention_pass(id<MTLComputePipelineState> pipeline, Attention a,
                           size_t row, size_t count, bool scores) {
  id<MTLCommandBuffer> cmd = [queue commandBuffer];
  auto bytes = a.rows * a.heads * a.width * sizeof(float);
  unsigned kv = scores || a.shared() ? 1 : 2;
  if (!encode_attention(cmd, pipeline, a, row, count, scores,
                        buffers[scores ? 0 : 3], buffers[kv],
                        buffers[scores ? 3 : 0], scores ? 0 : bytes))
    return false;
  [cmd commit];
  [cmd waitUntilCompleted];
  return cmd.status == MTLCommandBufferStatusCompleted;
}

static bool metal_attention(Attention a) {
  static id<MTLComputePipelineState> score, value;
  size_t q = a.rows * a.heads * a.width, cache = a.positions() * a.stride();
  size_t scratch = a.active() * a.heads * a.positions();
  if (std::max({q, cache, scratch}) > (1u << 26) || !ensure_device())
    return false;
  if (!score)
    score = load_pipeline(@"attention_scores");
  if (!value)
    value = load_pipeline(@"attention_values");
  size_t sizes[] = {2 * q, cache, a.shared() ? 0 : cache, scratch};
  if (!score || !value || !reserve_sizes(sizes))
    return false;
  if (!stage((float *)buffers[0].contents, a.q, a.query_stride, a.rows,
             a.heads * a.width) ||
      !stage((float *)buffers[1].contents, a.keys, a.key_stride, a.positions(),
             a.stride()) ||
      (sizes[2] && !stage((float *)buffers[2].contents, a.values,
                          a.value_stride, a.positions(), a.stride())))
    return false;
  for (size_t row = 0; row < a.rows; row += a.active()) {
    size_t count = std::min(a.active(), a.rows - row);
    if (!attention_pass(score, a, row, count, true))
      return false;
    for (size_t h = 0; h < count * a.heads; ++h) {
      auto weights = (float *)buffers[3].contents + h * a.positions();
      size_t n = a.visible(row + h / a.heads);
      normalize_scores(weights, n, a.scale);
      if (!stage(nullptr, weights, n, 1, n))
        return false;
    }
    if (!attention_pass(value, a, row, count, false))
      return false;
  }
  memcpy(a.out, (float *)buffers[0].contents + q, q * sizeof(float));
  return true;
}
