// Additional pipelines are lazy and use the same embedded metallib.
static id<MTLComputePipelineState> panel_pipeline, fusion_pipeline;
static id<MTLBuffer> rejected;

// No caller storage escapes to this worker. Publish completion only after
// pipeline creation. The first medium product can run on the CPU meanwhile.
static int panel_state;
static bool prepare_panels() {
  if (!ensure_device())
    return false;
  if (!panel_pipeline)
    panel_pipeline = load_pipeline(@"panel_product");
  if (!rejected)
    rejected = [device newBufferWithLength:4
                                   options:MTLResourceStorageModeShared];
  bool ok = panel_pipeline && rejected;
  __atomic_store_n(&panel_state, ok ? 2 : 3, __ATOMIC_RELEASE);
  return ok;
}
static void warm_panels(void *) {
  @autoreleasepool {
    pthread_mutex_lock(&gpu_lock);
    if (!prepare_panels())
      __atomic_store_n(&panel_state, 3, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&gpu_lock);
  }
}
static bool panels_ready() {
  int state = __atomic_load_n(&panel_state, __ATOMIC_ACQUIRE);
  if (!state && __atomic_compare_exchange_n(&panel_state, &state, 1, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                     nullptr, warm_panels);
  return state == 2;
}

static bool metal_panels(Product p, Panel a, Panel b) {
  if (!prepare_panels())
    return false;
  size_t sizes[] = {a.width ? (a.bytes + 3) / 4 : p.m * p.k,
                    b.width ? (b.bytes + 3) / 4 : p.k * p.n, p.bias ? p.n : 0,
                    p.m * p.n};
  size_t offsets[4] = {};
  id<MTLBuffer> bound[4] = {};
  if (device.hasUnifiedMemory) {
    if ((a.width && a.bytes % 4 == 0) || (!a.width && p.sa == p.k))
      bound[0] = bind_pages(p.a, sizes[0], offsets[0]);
    if ((b.width && b.bytes % 4 == 0) || (!b.width && p.sb == p.n))
      bound[1] = bind_pages(p.b, sizes[1], offsets[1]);
    if (!forced && p.sc == p.n)
      bound[3] = bind_pages(p.c, sizes[3], offsets[3]);
  }
  for (int i = 0; i < 4; i++)
    if (bound[i])
      sizes[i] = 0;
  if (!reserve_sizes(sizes))
    return false;
  if (a.width) {
    if (!bound[0])
      memcpy(buffers[0].contents, a.base, a.bytes);
  } else if (!stage(bound[0] ? nullptr : (float *)buffers[0].contents, p.a,
                    p.sa, p.m, p.k))
    return false;
  if (b.width) {
    if (!bound[1])
      memcpy(buffers[1].contents, b.base, b.bytes);
  } else if (!stage(bound[1] ? nullptr : (float *)buffers[1].contents, p.b,
                    p.sb, p.k, p.n))
    return false;
  if (p.bias && !stage((float *)buffers[2].contents, p.bias, p.n, 1, p.n))
    return false;
  *(uint32_t *)rejected.contents = 0;
  id<MTLCommandBuffer> cmd = [queue commandBuffer];
  id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  [enc setComputePipelineState:panel_pipeline];
  if (!p.bias)
    bound[2] = bound[0] ? bound[0] : buffers[0];
  for (int i = 0; i < 4; i++)
    [enc setBuffer:bound[i] ? bound[i] : buffers[i]
            offset:offsets[i]
           atIndex:i];
  uint32_t dims[] = {(uint32_t)p.m,
                     (uint32_t)p.n,
                     (uint32_t)p.k,
                     p.bias != nullptr,
                     p.relu,
                     (uint32_t)a.width,
                     (uint32_t)b.width,
                     (uint32_t)(p.block && p.block < 8 ? p.block : 8),
                     b.bf16};
  [enc setBytes:dims length:sizeof dims atIndex:4];
  [enc setBuffer:rejected offset:0 atIndex:5];
  [enc dispatchThreadgroups:MTLSizeMake((p.n + 31) / 32, (p.m + 31) / 32, 1)
      threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
  [enc endEncoding];
  [cmd commit];
  [cmd waitUntilCompleted];
  if (cmd.status != MTLCommandBufferStatusCompleted ||
      *(uint32_t *)rejected.contents)
    return false;
  if (sizes[3])
    copy_rows(p.c, p.sc, (float *)buffers[3].contents, p.n, p.m, p.n);
  return true;
}
