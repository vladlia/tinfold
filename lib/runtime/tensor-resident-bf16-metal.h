// Encodes the resident BF16 SwiGLU chain for Metal.
// The final word of the pending output buffer is the chain status.
// It shares the staging budget and never overlaps a result element.
static size_t bf_status_offset() {
  return buffers[3].length - sizeof(uint32_t);
}

static bool encode_bf16(id<MTLCommandBuffer> cmd, id<MTLBuffer> x, Resident *b,
                        id<MTLBuffer> out, size_t rows, bool check,
                        size_t input_offset = 0) {
  auto tile = gemm_pipeline(rows, b->bf_cols, b->rows, true);
  static id<MTLComputePipelineState> fallback;
  if (!tile && !fallback)
    fallback = load_pipeline(@"resident_bf16_product");
  auto pipe = tile ?: fallback;
  if (!pipe)
    return false;
  auto enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  [enc setComputePipelineState:pipe];
  [enc setBuffer:x offset:input_offset * 4 atIndex:0];
  [enc setBuffer:b->metal offset:0 atIndex:1];
  [enc setBuffer:out offset:0 atIndex:2];
  uint32_t dims[] = {uint32_t(rows), uint32_t(b->bf_cols), uint32_t(b->rows),
                     uint32_t(check), uint32_t(b->panels16)};
  [enc setBytes:dims length:sizeof dims atIndex:3];
  [enc setBuffer:buffers[3] offset:bf_status_offset() atIndex:4];
  if (tile)
    dispatch_gemm(enc, rows, b->bf_cols);
  else
    [enc dispatchThreads:MTLSizeMake((b->bf_cols + 3) / 4, (rows + 3) / 4, 1)
        threadsPerThreadgroup:MTLSizeMake(pipe.threadExecutionWidth, 1, 1)];
  [enc endEncoding];
  return true;
}

static bool encode_bf_gate(id<MTLCommandBuffer> cmd,
                           id<MTLComputePipelineState> pipe, size_t count) {
  auto enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  [enc setComputePipelineState:pipe];
  for (int i = 0; i < 3; i++)
    [enc setBuffer:buffers[i] offset:0 atIndex:i];
  [enc setBuffer:buffers[3] offset:bf_status_offset() atIndex:3];
  row_grid(enc, pipe, count);
  return true;
}

// The fourth staging buffer keeps failed submissions invisible even when
// the destination already has a live Metal binding.
static bool submit_bf16(BFChain b) {
  for (auto r : {b.x, b.gate, b.up, b.down})
    if (!r->bind() || !r->eligible())
      return false;
  static id<MTLComputePipelineState> gate;
  if (!gate)
    gate = load_pipeline(@"resident_bf16_swiglu");
  size_t m = b.x->rows, h = m * b.gate->bf_cols, count = m * b.out->cols;
  size_t sizes[] = {h, h, h, count + 1};
  if (!gate || !reserve_sizes(sizes))
    return false;
  auto bad = (uint32_t *)((uint8_t *)buffers[3].contents + bf_status_offset());
  *bad = 0;
  auto cmd = [queue commandBuffer];
  if (!encode_bf16(cmd, b.x->metal, b.gate, buffers[0], m, true) ||
      !encode_bf16(cmd, b.x->metal, b.up, buffers[1], m, true) ||
      !encode_bf_gate(cmd, gate, h) ||
      !encode_bf16(cmd, buffers[2], b.down, buffers[3], m, false) ||
      !row_submit(cmd) || *bad)
    return false;
  memcpy(b.out->data, buffers[3].contents, count * sizeof(float));
  return true;
}
