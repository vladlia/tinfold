#if TF_METAL
static bool metal_chain(float *dst, const float *x, const float *bias,
                        float scale, size_t n) {
  if (n > 1 << 26 || !ensure_device() || !stage(nullptr, &scale, 1, 1, 1))
    return false;
  if (!fusion_pipeline)
    fusion_pipeline = load_pipeline(@"scale_bias_relu");
  if (!fusion_pipeline)
    return false;
  size_t offsets[3] = {}, counts[4] = {n, n, n, 0};
  id<MTLBuffer> bound[3] = {};
  const float *input[] = {x, bias, dst};
  if (device.hasUnifiedMemory)
    for (int i = 0; i < 3; i++)
      if ((bound[i] = bind_pages(input[i], n, offsets[i])))
        counts[i] = 0;
  if (!reserve_sizes(counts))
    return false;
  for (int i = 0; i < 2; i++)
    if (counts[i] && !stage((float *)buffers[i].contents, input[i], n, 1, n))
      return false;
  // A strict request cannot repair speculative output on the CPU.
  if (forced && ((!counts[0] && !stage(nullptr, x, n, 1, n)) ||
                 (!counts[1] && !stage(nullptr, bias, n, 1, n))))
    return false;
  id<MTLCommandBuffer> cmd = [queue commandBuffer];
  id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  [enc setComputePipelineState:fusion_pipeline];
  for (int i = 0; i < 3; i++)
    [enc setBuffer:bound[i] ? bound[i] : buffers[i]
            offset:offsets[i]
           atIndex:i];
  [enc setBytes:&scale length:4 atIndex:3];
  [enc dispatchThreads:MTLSizeMake(n, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
  [enc endEncoding];
  [cmd commit];
  bool valid = forced || ((counts[0] || stage(nullptr, x, n, 1, n)) &&
                          (counts[1] || stage(nullptr, bias, n, 1, n)));
  [cmd waitUntilCompleted];
  if (!valid || cmd.status != MTLCommandBufferStatusCompleted)
    return false;
  if (counts[2])
    memcpy(dst, buffers[2].contents, n * 4);
  return true;
}
#else
static bool metal_chain(float *, const float *, const float *, float, size_t) {
  return false;
}
#endif
static size_t run_chain(Slice *s, Slice dst, size_t n) {
  if (s[0].len != n || s[1].len != n || dst.len != n || s[2].len != 1)
    return 1;
  if (!n)
    return 0;
  if (overlap(dst, n, s[0], n) || overlap(dst, n, s[1], n) ||
      overlap(dst, n, s[2], 1))
    return 2;
  ensure_detected();
  auto x = s[0].data, b = s[1].data;
  float scale = s[2].data[0];
  Backend choice = (available & Vector) && n >= 4 ? Vector : Scalar;
  if ((available & GPU) && !(available & Vector) && n >= 1 << 22)
    choice = GPU;
  if (forced)
    choice = (Backend)forced;
  if (choice == GPU) {
    bool ok;
    TF_POOL {
      pthread_mutex_lock(&gpu_lock);
      ok = metal_chain(dst.data, x, b, scale, n);
      pthread_mutex_unlock(&gpu_lock);
    }
    if (!ok) {
      if (forced) {
        unavailable();
        return 4;
      }
      choice = (available & Vector) ? Vector : Scalar;
    }
  }
  if (choice == Matrix)
    streaming_chain(dst.data, x, b, scale, n);
  else if (choice != GPU)
    cpu_chain(dst.data, x, b, scale, n, choice == Scalar);
  report_kernel(choice, "scale-bias-relu");
  return 0;
}
