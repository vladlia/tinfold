// Temporary state for a dense DFlash2 verification block. Only the last
// matching prefix becomes visible to a subsequent decode.
struct GgVerify {
  id<MTLBuffer> features = nil, scores = nil, rec = nil, conv = nil;
  id<MTLComputePipelineState> capture = nil, commit = nil;
  uint32_t heads = 0;
  bool verify = false;
  // The caller holds resident_lock until after this object is destroyed.
  // Charge features and logits before KV and scratch compete for space.
  size_t transient = 0;
  ~GgVerify() { owned.used -= transient; }

  // Convert rank-major mask bytes to one nibble per depth. Walking
  // set bits now visits siblings in physical order, including ties.
  static bool branches(size_t mask, size_t n, uint32_t &tree) {
    if (!n || n > 16 || mask > 0xffffffffu || (mask & 0x01010101u))
      return false;
    size_t leaves = __builtin_popcount(mask);
    if (leaves >= n) return false;
    tree = 0;
    while (mask) {
      unsigned bit = __builtin_ctz(mask), depth = bit % 8;
      if (depth >= n - leaves) return false;
      tree |= 1u << (4 * depth + bit / 8);
      mask &= mask - 1;
    }
    return true;
  }

  bool prepare(QuantGpuModel &m, const QuantGpuSession &s, size_t n,
               size_t mode, Slice out) {
    if (!mode)
      return true;
    if (mode > 2 || n > (mode == 2 ? 16 : 128) || m.width != 5120 ||
        m.layers != 64 || m.dk != 128 || m.dv != 128 || m.vocab != 248320 ||
        out.len < m.vocab + 5 * m.width * n)
      return false;
    static auto pipe = load_pipeline(@"gg_capture");
    capture = pipe;
    verify = mode == 2;
    auto alloc = [](size_t bytes) {
      return [device newBufferWithLength:bytes
                                 options:MTLResourceStorageModeShared];
    };
    size_t bytes = 5 * m.width * n * 4;
    size_t required = bytes + (verify ? n * m.vocab * 4 : 0);
    if (!m.fits(required))
      return false;
    transient = required;
    owned.add(required);
    features = alloc(bytes);
    if (!verify)
      return features && capture;
    scores = alloc(n * m.vocab * 4);
    static auto apply = load_pipeline(@"gg_commit_delta");
    commit = apply;
    heads = m.lin_layers * m.hv;
    if (!commit || !heads || s.rec_mem.length != size_t(heads) * 128 * 128 * 4)
      return false;
    // One key, one delta, decay and three floats of alignment per head.
    size_t updates = size_t(heads) * 260 * sizeof(float);
    size_t need = n * (updates + s.conv_hist.length);
    if (m.verify_bytes < need) {
      owned.used -= m.verify_bytes;
      m.verify_bytes = 0;
      m.verify_rec = m.verify_conv = nil;
      if (!m.fits(need))
        return false;
      rec = alloc(n * updates);
      conv = alloc(n * s.conv_hist.length);
      if (!rec || !conv)
        return false;
      m.verify_rec = rec;
      m.verify_conv = conv;
      m.verify_bytes = need;
      owned.add(need);
    }
    rec = m.verify_rec;
    conv = m.verify_conv;
    return capture && features && scores && rec && conv;
  }

  void tap(id<MTLComputeCommandEncoder> enc, size_t layer, id<MTLBuffer> x,
           size_t n) {
    if (!features || layer < 5 || (layer - 5) % 14)
      return;
    uint32_t index = (layer - 5) / 14;
    [enc setComputePipelineState:capture];
    [enc setBuffer:x offset:0 atIndex:0];
    [enc setBuffer:features offset:0 atIndex:1];
    [enc setBytes:&index length:4 atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake(40, n, 1)
        threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
    [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
  }

  bool applyUpdates(QuantGpuSession &s, uint32_t keep) {
    @autoreleasepool {
      auto cb = [queue commandBuffer];
      auto enc = [cb computeCommandEncoder];
      if (!cb || !enc)
        return false;
      uint32_t shape[] = {heads, keep};
      [enc setComputePipelineState:commit];
      [enc setBuffer:s.rec_mem offset:0 atIndex:0];
      [enc setBuffer:rec offset:0 atIndex:1];
      [enc setBytes:shape length:sizeof(shape) atIndex:2];
      [enc dispatchThreadgroups:MTLSizeMake(heads * 16, 1, 1)
          threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
      [enc endEncoding];
      [cb commit];
      [cb waitUntilCompleted];
      return cb.status == MTLCommandBufferStatusCompleted;
    }
  }

  // Both children have a physical cache row. Copy only the selected
  // alternate into the logical path, including scales for paged Q8 KV.
  void selectLeaf(KvAppend &txn, size_t leaf, size_t depth) {
    size_t from = txn.s.committed_pos + leaf, to = txn.s.committed_pos + depth;
    auto src = txn.pool.data(txn.table[from / 32]);
    auto dst = txn.pool.data(txn.table[to / 32]);
    size_t planes = 2 * txn.m.full_layers,
           stride = txn.pool.block_bytes / planes;
    bool quant = txn.s.kv_format == KvFormat::Q8;
    size_t row = quant ? txn.m.kv_heads * txn.m.head_dim : stride / 32;
    for (size_t i = 0; i < planes; ++i, src += stride, dst += stride) {
      memcpy(dst + (to % 32) * row, src + (from % 32) * row, row);
      if (quant)
        memcpy(dst + 32 * row + (to % 32) * (row / 32),
               src + 32 * row + (from % 32) * (row / 32), row / 32);
    }
    auto copy = [&](id<MTLBuffer> buf, size_t bytes) {
      auto data = (char *)buf.contents;
      memcpy(data + depth * bytes, data + leaf * bytes, bytes);
    };
    copy(rec, heads * 260 * sizeof(float));
    copy(features, 25600 * sizeof(float));
  }

  // Most vocabulary blocks cannot improve the running maximum. Resolve
  // only contenders in index order to preserve the first ID on a tie.
  static size_t bestToken(const float *row) {
    constexpr size_t vocab = 248077, block = 256;
    size_t best = 0, i = 0;
    for (; i + block <= vocab; i += block) {
      auto peak = vdupq_n_f32(row[best]);
      for (size_t j = 0; j < block; j += 4)
        peak = vmaxq_f32(peak, vld1q_f32(row + i + j));
      if (vmaxvq_f32(peak) <= row[best]) continue;
      for (size_t j = i; j < i + block; ++j)
        if (row[j] > row[best]) best = j;
    }
    for (; i < vocab; ++i)
      if (row[i] > row[best]) best = i;
    return best;
  }

  static unsigned siblingsAt(uint32_t tree, size_t depth) {
    // Lookup can extend the primary path beyond the eight draft depths.
    return depth < 8 ? __builtin_popcount((tree >> (4 * depth)) & 15u) : 0;
  }

  bool finish(QuantGpuSession &s, KvAppend &txn, Slice input, Slice out,
              size_t n, size_t branch) {
    if (!features)
      return true;
    size_t keep = n;
    if (verify) {
      size_t physical = 0;
      keep = n - __builtin_popcount(branch);
      size_t leaf = keep;
      for (size_t i = 0; i < keep; ++i) {
        const auto row = (const float *)scores.contents + physical * 248320;
        size_t id = bestToken(row);
        out.data[i + 1] = float(id);
        if (i + 1 == keep)
          break;
        physical = i + 1;
        if (id == 248044 || id == 248046 || (id >= 248063 && id <= 248065)) {
          keep = i + 1;
          physical = i;
          break;
        }
        unsigned siblings = siblingsAt(branch, physical);
        for (unsigned j = 0; j < siblings; ++j) {
          size_t alt;
          memcpy(&alt, input.data + leaf * 2, sizeof(alt));
          if (alt == id) {
            selectLeaf(txn, leaf, physical);
            physical = leaf;
            keep = i + 2;
            break;
          }
          ++leaf;
        }
        if (physical != i + 1) continue;
        size_t proposed;
        memcpy(&proposed, input.data + (i + 1) * 2, sizeof(proposed));
        if (proposed != id) {
          keep = i + 1;
          physical = i;
          break;
        }
      }
      out.data[0] = float(keep);
      if (!applyUpdates(s, keep))
        return false;
      if (keep < n) {
        memcpy(s.conv_hist.contents,
               (char *)conv.contents + physical * s.conv_hist.length,
               s.conv_hist.length);
      }
      txn.end = s.committed_pos + keep;
      while (txn.first + txn.count > (txn.end + 31) / 32 && txn.count) {
        auto block = txn.fresh[--txn.count];
        --txn.pool.meta(block).reservation_refs;
        txn.pool.release(block);
      }
    }
    memcpy(out.data + 248320, features.contents, keep * 25600 * 4);
    return true;
  }
};
