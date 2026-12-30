// Caller holds gpu_lock until the last encoder finishes. Reserve a status
// word after the staged result so rejection never writes the destination.
static bool row_submit(id<MTLCommandBuffer> cmd) {
  [cmd commit];
  [cmd waitUntilCompleted];
  return cmd.status == MTLCommandBufferStatusCompleted;
}

static void row_grid(id<MTLComputeCommandEncoder> enc,
                     id<MTLComputePipelineState> pipe, size_t count) {
  [enc dispatchThreads:MTLSizeMake(count, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(
                                std::min(count,
                                         size_t(pipe.threadExecutionWidth)),
                                1, 1)];
  [enc endEncoding];
}

static bool publish_rows(id<MTLCommandBuffer> cmd, id<MTLBuffer> dst,
                         size_t count) {
#ifndef TF_NO_RESIDENT
  static id<MTLComputePipelineState> pipe;
  if (!pipe)
    pipe = load_pipeline(@"publish_rows");
  if (!pipe)
    return false;
  auto enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  [enc setComputePipelineState:pipe];
  [enc setBuffer:buffers[3] offset:0 atIndex:0];
  [enc setBuffer:dst offset:0 atIndex:1];
  [enc setBuffer:buffers[3] offset:count * 4 atIndex:2];
  row_grid(enc, pipe, count);
  return true;
#else
  return false;
#endif
}

static bool encode_rows(id<MTLCommandBuffer> cmd, const Rows &r, unsigned op,
                        id<MTLBuffer> x, id<MTLBuffer> b, id<MTLBuffer> c,
                        id<MTLBuffer> out) {
  static id<MTLComputePipelineState> pipe;
  if (!pipe)
    pipe = load_pipeline(@"decoder_rows");
  if (!pipe)
    return false;
  auto enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  [enc setComputePipelineState:pipe];
  [enc setBuffer:x offset:0 atIndex:0];
  [enc setBuffer:b ?: x offset:0 atIndex:1];
  [enc setBuffer:c ?: x offset:0 atIndex:2];
  [enc setBuffer:out offset:0 atIndex:3];
  [enc setBuffer:buffers[3] offset:r.m * r.n * 4 atIndex:4];
  uint32_t args[] = {
      op, uint32_t(r.n),       uint32_t(r.offset), uint32_t(r.half),
      0,  uint32_t(r.position)};
  memcpy(args + 4, &r.epsilon, 4);
  [enc setBytes:args length:sizeof args atIndex:5];
  row_grid(enc, pipe, op <= Softmax ? r.m : r.m * r.n);
  return true;
}

static bool stage_rows(const Rows &r) {
  if (!stage((float *)buffers[0].contents, r.x, r.sx, r.m, r.n))
    return false;
  if (r.op == RMS)
    return stage((float *)buffers[1].contents, r.b, r.n, 1, r.n);
  if (r.op == SwiGLU)
    return stage((float *)buffers[1].contents, r.b, r.sb, r.m, r.n);
  if (r.op != Rope || !r.half)
    return true;
  return stage((float *)buffers[1].contents, r.b + r.position * r.sb, r.sb, r.m,
               r.half) &&
         stage((float *)buffers[2].contents, r.c + r.position * r.sc, r.sc, r.m,
               r.half);
}

static bool row_range(const Rows &r) {
  return r.m * r.n <= (1u << 26) &&
         (r.op != RMS || (r.epsilon >= 0x1p-40f && r.epsilon <= 0x1p45f));
}

static bool metal_rows(const Rows &r, id<MTLBuffer> const *bound = nullptr) {
  if (!row_range(r))
    return false;
  size_t count = r.m * r.n;
  size_t side = r.op == RMS ? r.n : r.op == SwiGLU ? count : r.m * r.half;
  size_t sizes[] = {bound ? 0 : count, bound ? 0 : side,
                    bound ? 0 : r.m * r.half, count + 1};
  if (!reserve_sizes(sizes) || (!bound && !stage_rows(r)))
    return false;
  id<MTLBuffer> inputs[3];
  for (int i = 0; i < 3; i++)
    inputs[i] = bound ? bound[i] : buffers[i];
  auto bad = (uint32_t *)buffers[3].contents + count;
  *bad = 0;
  auto cmd = [queue commandBuffer];
  Rows plan = r;
  if (!bound)
    plan.position = 0;
  if (!encode_rows(cmd, plan, r.op, inputs[0], inputs[1], inputs[2],
                   buffers[3]))
    return false;
  if (bound && !publish_rows(cmd, bound[3], count))
    return false;
  if (!row_submit(cmd) || *bad)
    return false;
  if (!bound)
    copy_rows(r.out, r.so, (float *)buffers[3].contents, r.n, r.m, r.n);
  return true;
}
