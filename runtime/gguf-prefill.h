// Dedicated Qwen4 batched linear prefill path (n = 9..256, interior chunks).
// Included inside q4::Graph. Lazily allocates its scratch buffers on first
// batched prefill call so decode-only graphs keep their exact 14.24 MiB footprint.
// Invariant: P_SLOT = 256 * 8192 guarantees round_up_64(n) <= 256 for MPP m64.
id<MTLBuffer> prefillWork = nil;
id<MTLBuffer> prefillHalf = nil;
id<MTLBuffer> prefillIndirect = nil;
void releasePrefillScratch() {
  if (prefillWork) {
    budget->release(prefillWork.length);
    prefillWork = nil;
  }
  if (prefillHalf) {
    budget->release(prefillHalf.length);
    prefillHalf = nil;
  }
}
id<MTLComputePipelineState> prePipes[sizeof(kernels) / sizeof(Kernel)] = {};
id<MTLComputePipelineState> preConvCommit = nil;
id<MTLComputePipelineState> preRoutes = nil;
id<MTLComputePipelineState> preGraphP8 = nil;
id<MTLComputePipelineState> preGraphPipes[31] = {};
id<MTLComputePipelineState> preExpertPipes[31] = {};
id<MTLComputePipelineState> preExpertMppPipes[31] = {};
id<MTLComputePipelineState> preExpertSoaMppPipes[31] = {};
id<MTLComputePipelineState> preStage = nil;
id<MTLComputePipelineState> preMpp16 = nil;
id<MTLComputePipelineState> preMpp64 = nil;
id<MTLComputePipelineState> preMppP16 = nil;
id<MTLComputePipelineState> preMppP64 = nil;
id<MTLComputePipelineState> preMppSoa16 = nil;
id<MTLComputePipelineState> preMppSoa64 = nil;

bool ensurePrefillBuffers() {
  if (prefillWork && prefillHalf && prefillIndirect)
    return true;
  auto pw = prefillWork ? prefillWork : allocate(24ull * 2097152ull * 4ull);
  auto ph = prefillHalf ? prefillHalf : (pw ? allocate(256ull * 8192ull * 2ull) : nil);
  auto pi = prefillIndirect ? prefillIndirect : (ph ? allocate(80) : nil);
  if (!pw || !ph || !pi) {
    if (pw && !prefillWork) budget->release(pw.length);
    if (ph && !prefillHalf) budget->release(ph.length);
    if (pi && !prefillIndirect) budget->release(pi.length);
    return false;
  }
  if (!prefillHalf)
    memset(ph.contents, 0, ph.length);
  prefillWork = pw;
  prefillHalf = ph;
  prefillIndirect = pi;
  return true;
}

id<MTLComputePipelineState> prefillOpPipe(unsigned op) {
  if (op >= sizeof(kernels) / sizeof(Kernel))
    return nil;
  if (!prePipes[op]) {
    NSString *name = nil;
    switch (op) {
    case 5: name = @"q4_pre_router"; break;
    case 6: name = @"q4_pre_top"; break;
    case 7:
    case 8: name = @"q4_pre_act"; break;
    case 9: name = @"q4_pre_reduce"; break;
    case 10: name = @"q4_pre_norm"; break;
    case 11: name = @"q4_pre_low"; break;
    case 12: name = @"q4_pre_mix"; break;
    case 13: name = @"q4_pre_add"; break;
    case 14:
    case 15: name = @"q4_pre_conv_eval"; break;
    case 16: name = @"q4_pre_l2"; break;
    case 17: name = useMpp ? @"q4_pre_delta_bf16" : @"q4_pre_delta"; break;
    case 18: name = @"q4_pre_gate"; break;
    case 19: name = @"q4_pre_ple"; break;
    case 20: name = @"q4_pre_rope"; break;
    case 21: name = @"q4_pre_attention"; break;
    case 23: name = @"q4_pre_tap"; break;
    default: return nil;
    }
    prePipes[op] = load_pipeline(name);
  }
  return prePipes[op];
}

size_t runPrefill(const size_t *d, Slice *s, Slice out) {
  size_t pos = d[1], n = s[0].len, prev = d[2];
  if (n <= 8 || n > 256 || pos > 2048 - n || prev > 8 || !d[3] ||
      d[3] > target.size() || d[8] != 0)
    return 1;
  if (s[1].len != n * 2048 || s[2].len != n * 2048 || out.len < n)
    return 1;
  if (!ensurePrefillBuffers())
    return 1;

  constexpr size_t kPSlot = 2097152;
  auto a = (float *)prefillWork.contents;
  for (size_t t = 0; t < n; ++t) {
    for (size_t j = 0; j < 4; ++j)
      memcpy(a + t * 8192 + j * 2048, s[1].data + t * 2048, 8192);
    memcpy(a + 20 * kPSlot + t * 8192, s[2].data + t * 2048, 8192);
  }

  const char *tracePath = getenv("TINFOLD_TRACE_ROUTES");
  bool traceOn = tracePath && *tracePath;
  if (traceOn) {
    if (!traceBitmap) traceBitmap = allocate(320 * 4);
    if (!ggTraceRoutes) ggTraceRoutes = load_pipeline(@"gg_trace_routes");
    if (traceBitmap && ggTraceRoutes) memset(traceBitmap.contents, 0, 320 * 4);
    else traceOn = false;
  }
  unsigned routeLayer = 0;
  const uint64_t tDispatch0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

  auto cb = [queue commandBuffer];
  auto enc = [cb computeCommandEncoder];
  auto failEnc = [&](const char *why, unsigned v) -> size_t {
    [enc endEncoding];
    fprintf(stderr, "[prefill] missing pipeline: %s (%u)\n", why, v);
    return 1;
  };
  [enc setBuffer:prefillWork offset:0 atIndex:1];
  for (size_t j = 0; j < target.size() - d[3]; ++j) {
    auto &st = target[j];
    if (st.features && !d[5])
      continue;
    st.p.branch = 0;
    st.p.n = unsigned(n);
    st.p.pos = unsigned(pos);
    st.p.prev = unsigned(prev);
    if (st.recurrent)
      st.p.mode = 1;

    if (st.isRoutes) {
      if (!preRoutes)
        preRoutes = load_pipeline(@"gg_pre_routes");
      if (!preRoutes)
        return failEnc("gg_pre_routes", 0);
      [enc setComputePipelineState:preRoutes];
      [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
      [enc setBuffer:prefillIndirect offset:0 atIndex:2];
      [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
          threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
      if (traceOn && routeLayer < 40) {
        Params tp = st.p;
        tp.x = routeLayer;
        tp.k = unsigned(kPSlot);
        [enc setComputePipelineState:ggTraceRoutes];
        [enc setBytes:&tp length:sizeof(Params) atIndex:0];
        [enc setBuffer:traceBitmap offset:0 atIndex:2];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
      }
      routeLayer++;
      continue;
    }

    if (st.isExpert) {
      if (st.isSoaExpert) {
        auto &sp = preExpertSoaMppPipes[st.ggType];
        if (!sp)
          sp = load_pipeline([NSString
              stringWithFormat:@"gg_pre_expert_soa_mpp_%u", st.ggType]);
        if (!sp)
          return failEnc("gg_pre_expert_soa_mpp", st.ggType);
        [enc setComputePipelineState:sp];
        [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
        [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
        [enc dispatchThreadgroupsWithIndirectBuffer:prefillIndirect
                               indirectBufferOffset:(st.p.mode == 3 ? 48 : 32)
                              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
        continue;
      }
      if (gg_mpp_available() &&
          (st.ggType == 12 || st.ggType == 13 || st.ggType == 14 ||
           st.ggType == 23)) {
        auto &mp = preExpertMppPipes[st.ggType];
        if (!mp)
          mp = load_pipeline(
              [NSString stringWithFormat:@"gg_pre_expert_mpp_%u", st.ggType]);
        if (mp) {
          [enc setComputePipelineState:mp];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
          [enc dispatchThreadgroupsWithIndirectBuffer:prefillIndirect
                                 indirectBufferOffset:(st.p.mode == 3 ? 48 : 32)
                                threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          continue;
        }
      }
      auto &ep = preExpertPipes[st.ggType];
      if (!ep)
        ep = load_pipeline(
            [NSString stringWithFormat:@"gg_pre_expert_%u", st.ggType]);
      if (!ep)
        return failEnc("gg_pre_expert", st.ggType);
      [enc setComputePipelineState:ep];
      [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
      [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
      [enc dispatchThreadgroupsWithIndirectBuffer:prefillIndirect
                             indirectBufferOffset:(st.p.mode == 3 ? 16 : 0)
                            threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
      continue;
    }

    if (st.isSharedProj) {
      // Use Metal 4 MPP tensor cores for Q8_0 (raw and prepared) with m % 32 == 0 or SoaQ8_32.
      if (st.isSoaQ8 && (!gg_mpp_available() || !useMpp))
        return failEnc("gg_mpp_soa8", st.ggType);
      if (st.ggType == 8 && (st.p.m % 32 == 0 || st.isSoaQ8) && gg_mpp_available() && useMpp) {
        if (!preStage)
          preStage = load_pipeline(@"gg_draft_stage");
        id<MTLComputePipelineState> mpp = nil;
        if (st.isSoaQ8) {
          if (!preMppSoa16)
            preMppSoa16 = load_pipeline(@"gg_mpp_soa8");
          if (!preMppSoa64)
            preMppSoa64 = load_pipeline(@"gg_mpp_m64_soa8");
          // Narrow projections need more independent token tiles.
          mpp = n <= 16 || st.p.m <= 512 ? preMppSoa16 : preMppSoa64;
          if (!mpp || !preStage)
            return failEnc("gg_mpp_soa8", st.ggType);
        } else if (st.isPreparedQ8) {
          if (!preMppP16)
            preMppP16 = load_pipeline(@"gg_mpp_p8");
          if (!preMppP64)
            preMppP64 = load_pipeline(@"gg_mpp_m64_p8");
          mpp = n <= 16 ? preMppP16 : preMppP64;
        } else {
          if (!preMpp16)
            preMpp16 = load_pipeline(@"gg_mpp_8");
          if (!preMpp64)
            preMpp64 = load_pipeline(@"gg_mpp_m64_8");
          mpp = n <= 16 ? preMpp16 : preMpp64;
        }
        if (preStage && mpp) {
          [enc setComputePipelineState:preStage];
          [enc setBuffer:prefillWork
                  offset:size_t(st.p.x) * kPSlot * 4
                 atIndex:0];
          [enc setBuffer:prefillHalf offset:0 atIndex:1];
          [enc setBytes:&st.p.k length:4 atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake((st.p.k + 511) / 512, n, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          uint32_t shape[] = {st.p.k, st.p.m, unsigned(n), 8192u};
          [enc setComputePipelineState:mpp];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:0];
          [enc setBuffer:prefillHalf offset:0 atIndex:1];
          [enc setBuffer:prefillWork
                  offset:size_t(st.p.y) * kPSlot * 4
                 atIndex:2];
          [enc setBytes:shape length:sizeof(shape) atIndex:3];
          size_t tile = n <= 16 || mpp == preMppSoa16 ? 16 : 64;
          size_t width = tile == 64 && !st.isSoaQ8 ? 32 : 128;
          [enc dispatchThreadgroups:MTLSizeMake((st.p.m + width - 1) / width,
                                                (n + tile - 1) / tile, 1)
              threadsPerThreadgroup:MTLSizeMake(width, 1, 1)];
          [enc setBuffer:prefillWork offset:0 atIndex:1];
          continue;
        }
      }
      id<MTLComputePipelineState> gp = nil;
      if (st.isPreparedQ8) {
        if (!preGraphP8)
          preGraphP8 = load_pipeline(@"gg_pre_graph_p8");
        gp = preGraphP8;
      } else {
        auto &slot = preGraphPipes[st.ggType];
        if (!slot)
          slot = load_pipeline(
              [NSString stringWithFormat:@"gg_pre_graph_%u", st.ggType]);
        gp = slot;
      }
      if (!gp)
        return failEnc("gg_pre_graph", st.ggType);
      [enc setComputePipelineState:gp];
      [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
      [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
      [enc dispatchThreadgroups:MTLSizeMake(st.groups, (n + 7) / 8, 1)
          threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
      continue;
    }

    auto pipe = prefillOpPipe(st.op);
    if (!pipe)
      return failEnc("prefillOpPipe", st.op);
    [enc setComputePipelineState:pipe];
    [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
    for (unsigned i = 0; i < st.count; ++i)
      [enc setBuffer:st.buffers[i] offset:(i ? 0 : st.delta) atIndex:2 + i];
    size_t rows = st.op == 5 ? (n + 3) / 4 : n;
    [enc dispatchThreadgroups:MTLSizeMake(st.groups, st.once ? 1 : rows, st.depth)
        threadsPerThreadgroup:MTLSizeMake(st.threads, 1, 1)];

    if (st.op == 14 || st.op == 15) {
      if (!preConvCommit)
        preConvCommit = load_pipeline(@"q4_pre_conv_commit");
      if (!preConvCommit)
        return failEnc("q4_pre_conv_commit", st.op);
      [enc setComputePipelineState:preConvCommit];
      [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
      [enc setBuffer:st.buffers[1] offset:0 atIndex:2];
      [enc dispatchThreadgroups:MTLSizeMake(64, std::min<size_t>(n, 32), 1)
          threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
    }
  }
  [enc endEncoding];
  if (d[5] && !steps.empty() && external == 2048) {
    for (size_t off = 0; off < n; off += 8) {
      size_t c = std::min<size_t>(8, n - off);
      auto blit = [cb blitCommandEncoder];
      if (!blit)
        return 1;
      [blit copyFromBuffer:prefillWork
              sourceOffset:(21 * kPSlot + off * 10240) * 4
                  toBuffer:work
         destinationOffset:21 * 65536 * 4
                      size:c * 10240 * 4];
      [blit endEncoding];
      auto denc = [cb computeCommandEncoder];
      if (!denc)
        return 1;
      encodeSteps(denc, pos + off, c);
      [denc endEncoding];
    }
  }
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted)
    return 1;
  if (traceOn) {
    uint32_t us = uint32_t((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - tDispatch0) / 1000);
    writeRouteTrace(1, uint16_t(n), us);
    logPhase0Mem("prefill", n, us);
  }
  if (out.len >= n * 10240 + n)
    memcpy(out.data + n, a + 21 * kPSlot, n * 10240 * 4);
  return 0;
}
