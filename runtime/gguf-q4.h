id<MTLComputePipelineState> routes = nil;
// Prepare once at graph binding. Forks share the resulting immutable step.
// Preserve the raw mapping and pipeline on any allocation failure.
id<MTLComputePipelineState> preparedQ8 = nil;
void prepareSharedQ8(Step &st, unsigned k, unsigned m) {
  if (!gg_prepare_q8_shape(k, m))
    return;
  if (!preparedQ8)
    preparedQ8 = load_pipeline(@"gg_graph_p8");
  size_t groups = size_t(k) * m / 256;
  size_t bytes = groups * 272;
  auto raw = st.buffers[0];
  if (!preparedQ8 || !raw.contents || st.delta > raw.length ||
      bytes > raw.length - st.delta)
    return;
  auto dst = allocate(bytes);
  if (!dst)
    return;
  gg_prepare_q8((const unsigned char *)raw.contents + st.delta,
                (unsigned char *)dst.contents, groups);
  st.buffers[0] = dst;
  st.delta = 0;
  st.pipe = preparedQ8;
  st.isPreparedQ8 = true;
}

// Expert IDs never make a round trip through host memory.
size_t packedStep(const size_t *d) {
  const auto x = d[2], y = d[3], mode = d[1] - 38;
  if (x >= 23 || (mode != 3 && y >= 23) || (mode == 3 && y != 24))
    return 1;
  Step st{};
  unsigned k, m, type;
  if (mode == 1 || mode == 2) {
    if (mode == 1 && y == 10) {
      if (!routes)
        routes = load_pipeline(@"gg_routes");
      if (!routes)
        return 1;
      Step group{};
      group.pipe = routes;
      group.depth = group.groups = 1;
      group.threads = 64;
      group.once = true;
      group.isRoutes = true;
      target.push_back(group);
    }
    k = mode == 1 ? 2048 : 512;
    m = mode == 1 ? 512 : 2048;
    if (d[7] > INT_MAX || d[8] > INT64_MAX || d[9] > 30 || !gg_stride(d[9]) ||
        (mode == 2 && y != 12))
      return 1;
    type = d[9];
    size_t bytes = 256ull * m * (k / gg_width(type)) * gg_stride(type);
    struct stat info;
    if (fstat(int(d[7]), &info) || !S_ISREG(info.st_mode) ||
        d[8] > size_t(info.st_size) || bytes > size_t(info.st_size) - d[8])
      return 1;
    // Unlike streamed target-only execution, the graph keeps each bank
    // mapped. Charge the page-aligned Metal view once across all forks.
    size_t page = getpagesize();
    size_t extent = (bytes + d[8] % page + page - 1) & ~(page - 1);
    if (!budget->reserve(extent)) return 1;
    if (gg_mpp_available() && useMpp &&
        (type == 12 || type == 13 || type == 14 || type == 23)) {
      st.buffers[0] = gg_map_soa_expert_bank(int(d[7]), info, d[8], bytes, k, m,
                                             type, st.delta);
      if (st.buffers[0]) st.isSoaExpert = true;
    }
    if (!st.buffers[0])
      st.buffers[0] = gg_map(int(d[7]), d[8], bytes, st.delta);
    if (!st.buffers[0]) budget->release(extent);
  } else {
    std::lock_guard<std::mutex> guard(resident_lock);
    auto it = quant_matrices.find(d[7]);
    if (it == quant_matrices.end() || !it->second.gg_type ||
        it->second.segs.empty())
      return 1;
    auto &q = it->second;
    type = q.gg_type;
    k = q.in_cols;
    m = q.out_rows;
    if (!k || k % 256 || k > 8192 || !m || (mode == 3 ? m != 248320 : m > 8192))
      return 1;
    if (!gg_ensure_metal(q))
      return 1;
    if (type == 8 && (k % 256) == 0 && gg_mpp_available() && useMpp) {
      if (gg_rearrange_q8_soa32(q))
        st.isSoaQ8 = true;
    }
    auto &seg = q.segs.front();
    st.buffers[0] = seg.metal;
    st.delta = seg.file_delta;
  }
  if (!st.buffers[0])
    return 1;
  if (!ggPipes[type])
    ggPipes[type] =
        load_pipeline([NSString stringWithFormat:@"gg_graph_%u", type]);
  st.pipe = ggPipes[type];
  if (!st.pipe)
    return 1;
  if (mode == 0 && type == 8 && !st.isSoaQ8)
    prepareSharedQ8(st, k, m);
  st.ggType = uint8_t(type);
  st.isSharedProj = mode == 0;
  st.isExpert = mode == 1 || mode == 2;
  st.p = {0, 0, 0, k, m, unsigned(x), unsigned(y), unsigned(mode + 1)};
  st.groups = (m + 7) / 8;
  st.threads = 128;
  st.depth = mode == 1 || mode == 2 ? 8 : 1;
  st.once = st.depth == 1;
  st.splitWide = st.once;
  st.count = 1;
  target.push_back(st);
  return 0;
}

size_t floats(Slice values) {
  if (!values.len || values.len > 524288)
    return 0;
  auto b = allocate(4 * values.len);
  if (b) memcpy(b.contents, values.data, 4 * values.len);
  if (!b)
    return 0;
  buffers.push_back(b);
  bufferSizes.push_back(4 * values.len);
  return buffers.size() - 1;
}

// Convert only draft projections. Prefix and proposal K/V projections
// refer to the same upload, so retain its index when replacing the bytes.
id<MTLComputePipelineState> packDraft = nil, packDraftSoa = nil, draftTile = nil;
std::unordered_map<size_t, size_t> compact;
std::unordered_map<size_t, bool> compactSoa;
bool prepareDraft(Step &step, size_t index, size_t bytes) {
  if (!index || index >= buffers.size())
    return false;
  bool wantSoa = (external == 2048 || external == 5120 || external == 6656) && useMpp && gg_mpp_available() &&
                 (step.p.m % 32) == 0 && (step.p.k % 64) == 0;
  if (compact.count(index)) {
    if (compact.at(index) != bytes)
      return false;
    step.isSoaDraft = compactSoa[index];
  } else {
    if (buffers[index].length != bytes)
      return false;
    if (!packDraft)
      packDraft = load_pipeline(@"gg_pack_draft");
    if (wantSoa && !packDraftSoa)
      packDraftSoa = load_pipeline(@"gg_pack_draft_soa32");
    if (!draftTile)
      draftTile = load_pipeline(@"gg_draft");
    if (!packDraft || !draftTile)
      return false;
    bool useSoa = wantSoa && packDraftSoa != nil;
    uint32_t groups = bytes / 128;
    auto dst = allocate(size_t(groups) * 36);
    if (!dst)
      return false;
    auto cb = [queue commandBuffer];
    auto enc = [cb computeCommandEncoder];
    if (useSoa) {
      uint32_t dims[2] = {groups, step.p.k / 64};
      [enc setComputePipelineState:packDraftSoa];
      [enc setBuffer:buffers[index] offset:0 atIndex:0];
      [enc setBuffer:dst offset:0 atIndex:1];
      [enc setBytes:dims length:sizeof(dims) atIndex:2];
    } else {
      [enc setComputePipelineState:packDraft];
      [enc setBuffer:buffers[index] offset:0 atIndex:0];
      [enc setBuffer:dst offset:0 atIndex:1];
      [enc setBytes:&groups length:4 atIndex:2];
    }
    [enc dispatchThreadgroups:MTLSizeMake(groups, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
      return false;
    buffers[index] = dst;
    budget->release(bytes);
    compact.emplace(index, bytes);
    compactSoa[index] = useSoa;
    step.isSoaDraft = useSoa;
  }
  step.pipe = draftTile;
  step.groups = (step.p.m + 7) / 8;
  step.count = 1;
  step.buffers[0] = buffers[index];
  return true;
}

// Slot 16 is free after the draft layers. It holds a padded 16-row
// half input for the register GEMM. Skip the anchor, just as gg_graph does.
// Returns 0 on failure, 1 on standard head, 2 on fused head+shortlist (skip q4_shortlist).
int draftMatrixHead(id<MTLComputeCommandEncoder> enc, const QuantMatrix &lm,
                    unsigned n, bool concurrent = false) {
  if (!useMpp || !gg_mpp_available() || (lm.gg_type != 14 && lm.gg_type != 8 && lm.gg_type != 12))
    return 0;
  const auto &seg = lm.segs.front();
  bool isSoa = lm.gg_type == 8 && seg.layout == WeightLayout::SoaQ8_32;
  static auto q4 = load_pipeline(@"gg_mpp_h12");
  static auto q4p = load_pipeline(@"gg_mpp_ph12");
  static auto q4p8 = load_pipeline(@"gg_mpp_m8_ph12");
  static auto q4Short = load_pipeline(@"gg_draft_head_shortlist_ph12");
  static auto q6 = load_pipeline(@"gg_mpp_14");
  static auto q8 = load_pipeline(@"gg_mpp_8");
  static auto q8s = load_pipeline(@"gg_mpp_soa8");
  static auto q8m8 = load_pipeline(@"gg_mpp_m8_soa8");
  static auto q8Short = load_pipeline(@"gg_draft_head_shortlist_soa8");
  bool useFusedShort = isSoa && n <= 7 && q8Short != nil && lm.out_rows == 248320;
  bool useFusedQ4Short = lm.gg_type == 12 && seg.rearranged && n > 8 && n <= 15 &&
                         q4Short != nil && lm.out_rows == 202048;
  auto pipe = lm.gg_type == 12 ? (seg.rearranged ? (n <= 8 && q4p8 ? q4p8 : (q4p ? q4p : q4)) : q4) : (lm.gg_type == 14 ? q6 : (isSoa ? (n <= 8 && q8m8 ? q8m8 : q8s) : q8));
  static auto cast2d = load_pipeline(@"gg_cast_f16_2d");
  static auto cast = load_pipeline(@"quant_f32_to_f16");
  if ((!useFusedShort && !useFusedQ4Short && !pipe) || (!cast2d && !cast))
    return 0;
  const auto dg = draftGeom();
  size_t scratch = 16 * dg.slot_stride * 4;
  uint32_t width = lm.in_cols;
  uint32_t dstRows = (isSoa && n <= 8 && (useFusedShort || q8m8)) ? 8u : 16u;
  if (cast2d) {
    uint32_t cshape[] = {width, n, 8192u, dstRows};
    [enc setComputePipelineState:cast2d];
    [enc setBuffer:work offset:(4 * dg.slot_stride + 8192) * 4 atIndex:0];
    [enc setBuffer:work offset:scratch atIndex:1];
    [enc setBytes:cshape length:sizeof(cshape) atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake(((width / 4) + 63) / 64, dstRows, 1)
        threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  } else {
    [enc setComputePipelineState:cast];
    [enc setBytes:&width length:4 atIndex:2];
    for (unsigned i = 0; i < n; ++i) {
      [enc setBuffer:work offset:(4 * dg.slot_stride + (i + 1) * 8192) * 4 atIndex:0];
      [enc setBuffer:work offset:scratch + i * width * 2 atIndex:1];
      [enc dispatchThreadgroups:MTLSizeMake(width / 1024, 1, 1)
          threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
    }
  }
  if (concurrent) [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
  if (useFusedShort) {
    uint32_t draftRows = 96064u;
    if (const char *dr = getenv("TINFOLD_DRAFT_ROWS")) {
      uint32_t v = uint32_t(atoi(dr));
      if (v >= 16384u && v <= 96064u) draftRows = (v / 32u) * 32u;
    }
    uint32_t dims[] = {width, draftRows, n, 0u};
    [enc setComputePipelineState:q8Short];
    [enc setBuffer:seg.metal offset:seg.file_delta atIndex:0];
    [enc setBuffer:work offset:scratch atIndex:1];
    [enc setBuffer:work offset:0 atIndex:2];
    [enc setBytes:dims length:sizeof(dims) atIndex:3];
    [enc dispatchThreadgroups:MTLSizeMake(256, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
    return 2;
  }
  if (useFusedQ4Short) {
    uint32_t dims[] = {width, 202048u, n, uint32_t(dg.slot_stride)};
    [enc setComputePipelineState:q4Short];
    [enc setBuffer:seg.metal offset:0 atIndex:0];
    [enc setBuffer:work offset:scratch atIndex:1];
    [enc setBuffer:work offset:0 atIndex:2];
    [enc setBytes:dims length:sizeof(dims) atIndex:3];
    [enc dispatchThreadgroups:MTLSizeMake(256, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
    return 2;
  }
  [enc setComputePipelineState:pipe];
  [enc setBuffer:work offset:scratch atIndex:1];
  if (lm.out_rows == 202048) {
    uint32_t dims[] = {width, 202048u, n, 248320u};
    [enc setBuffer:seg.metal offset:(seg.rearranged ? 0 : seg.file_delta) atIndex:0];
    [enc setBuffer:work offset:(24 * dg.slot_stride + 248320) * 4 atIndex:2];
    [enc setBytes:dims length:sizeof(dims) atIndex:3];
    [enc dispatchThreadgroups:MTLSizeMake((202048u + 127u) / 128u, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
    return 1;
  }
  for (unsigned part = 0; part < 2; ++part) {
    unsigned start = part ? 248000 : 0, rows = part ? 320 : 95744;
    uint32_t dims[] = {width, rows, n, 248320};
    [enc setBuffer:seg.metal
            offset:seg.file_delta + start * lm.w_row_bytes
           atIndex:0];
    [enc setBuffer:work
            offset:(24 * 65536 + 248320 + (part ? 95744 : 0)) * 4
           atIndex:2];
    [enc setBytes:dims length:sizeof(dims) atIndex:3];
    [enc dispatchThreadgroups:MTLSizeMake((rows + 127) / 128, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
  }
  return 1;
}

int draftHead(id<MTLComputeCommandEncoder> enc, const QuantMatrix &lm,
              unsigned n, bool concurrent = false) {
  const auto &seg = lm.segs.front();
  int mr = draftMatrixHead(enc, lm, n, concurrent);
  if (mr)
    return mr;
  if (lm.out_rows != 248320 || seg.rearranged)
    return 0;
  auto &pipe = ggPipes[lm.gg_type];
  if (!pipe)
    pipe =
        load_pipeline([NSString stringWithFormat:@"gg_graph_%u", lm.gg_type]);
  if (!pipe)
    return 0;
  [enc setComputePipelineState:pipe];
  Params params{n, 0, 0, unsigned(lm.in_cols), 95744, 4, 24, 5};
  for (unsigned part = 0; part < 2; ++part) {
    unsigned start = part ? 248000 : 0;
    params.m = part ? 320 : 95744;
    [enc setBytes:&params length:sizeof(params) atIndex:0];
    [enc setBuffer:seg.metal
            offset:seg.file_delta + start * lm.w_row_bytes
           atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake(params.m / 8, n >= 6 ? 2 : 1, 1)
        threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
  }
  return 1;
}

// Stage a contiguous 16-row tile in stream-private storage. Only the live
// rows are read back. A missing matrix pipeline leaves the vector step intact.
id<MTLBuffer> draftInput = nil;
int draftLastSrc = -1;
unsigned draftLastK = 0;
bool matrixDraft(id<MTLComputeCommandEncoder> enc, const Step &st, unsigned n,
                 bool concurrent = false) {
  const auto &p = st.p;
  if (p.m % 32 || !useMpp || !gg_mpp_available())
    return false;
  const auto dg = draftGeom();
  static auto stage = load_pipeline(@"gg_draft_stage");
  static auto project = load_pipeline(@"gg_draft_matrix");
  static auto project8 = load_pipeline(@"gg_draft_matrix_m8");
  static auto project8Soa = load_pipeline(@"gg_draft_matrix_m8_soa");
  static auto project16Soa = load_pipeline(@"gg_draft_matrix_m16_soa");
  if (st.isSoaDraft && ((n <= 8 && !project8Soa) || (n > 8 && (n > 16 || !project16Soa))))
    return false;
  auto pipe = st.isSoaDraft
                  ? (n <= 8 ? project8Soa : project16Soa)
                  : ((n <= 8 && project8) ? project8 : project);
  if (!stage || !pipe)
    return false;
  if (!draftInput)
    draftInput = allocate(16 * std::max<size_t>(25600, 5 * external) * 2);
  if (!draftInput)
    return false;
  unsigned src = (p.x == 21 && p.k > 10240) ? 24 : p.x;
  if (draftLastSrc != int(src) || draftLastK != p.k) {
    [enc setComputePipelineState:stage];
    [enc setBuffer:work offset:src * dg.slot_stride * 4 atIndex:0];
    [enc setBuffer:draftInput offset:0 atIndex:1];
    [enc setBytes:&p.k length:4 atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake((p.k + 511) / 512, n, 1)
        threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
    if (concurrent) [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
    draftLastSrc = int(src);
    draftLastK = p.k;
  }
  uint32_t shape[] = {p.k, p.m, n, std::max(8192u, p.m)};
  [enc setComputePipelineState:pipe];
  [enc setBuffer:st.buffers[0] offset:0 atIndex:0];
  [enc setBuffer:draftInput offset:0 atIndex:1];
  [enc setBuffer:work offset:p.y * dg.slot_stride * 4 atIndex:2];
  [enc setBytes:shape length:sizeof(shape) atIndex:3];
  [enc dispatchThreadgroups:MTLSizeMake(p.m / 32, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
  [enc setBuffer:work offset:0 atIndex:1];
  if (int(p.y) == draftLastSrc) draftLastSrc = -1;
  return true;
}
