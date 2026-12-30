// Greedy continuation keeps the existing cache read-only while encoding.
// The command owns a compact KV append log and private recurrent state.
struct Window {
  const Shape &s;
  size_t steps, vocab;
  size_t stride() const { return s.kv * 128; }
  size_t suffix() const { return steps * stride(); }
  size_t stateBytes() const { return s.fixed() * s.scans * 4; }
  size_t weights() const { return s.width * (vocab + 1); }
  size_t workspace() const {
    Shape last = s;
    last.start += steps - 1;
    size_t head = s.width + std::max(s.width, 2 * ((vocab + 127) / 128));
    // The following KV suffix and rotation tables use float4 loads.
    return 4 * s.width + ((std::max(head, last.work()) + 3) & ~size_t(3));
  }
  size_t words() const {
    return workspace() + s.width + 2 * s.full * suffix() + 2 * s.pairs * steps +
           steps + 2;
  }
  bool valid() const {
    return steps && steps <= 8 && s.valid() && steps <= s.capacity - s.start &&
           vocab && vocab % 4 == 0 && vocab <= (1u << 24) &&
           s.width <= UINT32_MAX / vocab && words() <= UINT32_MAX;
  }
  bool allowed(bool warm) const {
    if (forced)
      return forced == GPU;
    // Prefer an existing resident stack. Amortize the two vocabulary
    // uploads over several predictions before retaining a new copy.
    return auto_batch && s.start && (warm || steps >= 4) &&
           (s.scans * s.scan().state() + s.width * vocab >= 1u << 18);
  }
  bool fits(bool warm) const {
    return (warm || weights() <= (owned.limit - owned.used) / 4) &&
           words() * 4 + stateBytes() <= staging.limit;
  }
};

struct Step : Encoder {
  size_t extra = 0;
  using Encoder::Encoder;
  bool feed(const Layer &l) {
    static auto p = load_pipeline(@"hybrid_ff");
    if (!delta::suitable(p) || p.maxTotalThreadsPerThreadgroup < 128 ||
        s.width > 32 || l.gate->panels16 || l.up->panels16 ||
        l.down->panels16) {
      extra += 3;
      return ff(l);
    }
    [enc setComputePipelineState:p];
    norm.bind(enc, 0);
    [enc setBuffer:l.gate->metal offset:0 atIndex:1];
    [enc setBuffer:l.up->metal offset:0 atIndex:2];
    [enc setBuffer:l.down->metal offset:0 atIndex:3];
    update.bind(enc, 4);
    uint32_t d[] = {uint32_t(s.width), uint32_t(s.hidden)};
    [enc setBytes:d length:sizeof d atIndex:5];
    bad.bind(enc, 6);
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
    return true;
  }
};

struct Rollout {
  const Window &w;
  const Head &head;
  Pass x, kv, co, si, ids, bad;
  size_t dispatches = 0;
  Rollout(const Window &layout, const Head &v)
      : w(layout), head(v), x(buffers[0], w.workspace()), kv(x.at(w.s.width)),
        co(kv.at(2 * w.s.full * w.suffix())), si(co.at(w.steps * w.s.pairs)),
        ids(si.at(w.steps * w.s.pairs)), bad(ids.at(w.steps + 1)) {}

  bool encode(id<MTLComputeCommandEncoder> enc, const Stack &stack, size_t n) {
    Shape shape = w.s;
    Step step(enc, shape);
    step.bad = bad;
    for (size_t i = 0; i < n; ++i) {
      shape.start = w.s.start + i;
      size_t offset = 0;
      auto mixer = [&](const Layer &l) {
        if (!l.full)
          return step.scan(l, i != 0);
        Pass keys = kv.at(offset);
        offset += 2 * w.suffix();
        return shape.attention().decode(
            enc, step.norm, l.mix, co.at(i * shape.pairs),
            si.at(i * shape.pairs), keys, keys.at(w.suffix()), step.work,
            step.update, bad, l.first->metal, l.second->metal, w.s.start);
      };
      if (!head.gather(enc, ids.at(i), x, bad) ||
          !step.blocks(stack, x, x, mixer,
                       [&](const Layer &l) { return step.feed(l); }) ||
          !head.greedy(enc, x, step.work, ids.at(i + 1), bad))
        return false;
    }
    dispatches += n * (5 + 7 * stack.layers.size()) + step.extra;
    return true;
  }

  void commit(Stack &stack, size_t n) {
    auto base = static_cast<float *>(kv.buf.contents) + kv.offset;
    for (auto &l : stack.layers) {
      if (l.full) {
        for (auto r : {l.first, l.second}) {
          memcpy(r->data + w.s.start * w.stride(), base, n * w.stride() * 4);
          base += w.suffix();
        }
        l.first->range = Resident::HybridKey;
        l.second->range = Resident::HybridValue;
      } else {
        Transaction::publish(l.first, l.next[0]);
        Transaction::publish(l.second, l.next[1]);
        l.first->range = Resident::DeltaState;
        l.second->range = Resident::DeltaHistory;
      }
    }
  }
  bool run(Stack &stack, Transaction &tx, const Slice *args, Slice dst) {
    auto data = static_cast<float *>(buffers[0].contents);
    if (!stage(data + co.offset, args[1].data, w.s.pairs, w.steps, w.s.pairs) ||
        !stage(data + si.offset, args[2].data, w.s.pairs, w.steps, w.s.pairs))
      return false;
    auto tokens = data + ids.offset;
    tokens[0] = float(word(args[0], 0));
    size_t n = w.steps;
    double ms = 0;
    for (size_t attempt = 1; attempt <= 2; ++attempt) {
      data[bad.offset] = 0;
      auto cmd = [queue commandBuffer];
      auto enc = [cmd computeCommandEncoder];
      if (!enc)
        return false;
      bool ok = encode(enc, stack, n);
      [enc endEncoding];
      if (!ok)
        return false;
      [cmd commit];
      [cmd waitUntilCompleted];
      if (cmd.status != MTLCommandBufferStatusCompleted ||
          static_cast<uint32_t *>(buffers[0].contents)[bad.offset])
        return false;
      ms += 1000 * (cmd.GPUEndTime - cmd.GPUStartTime);
      size_t used = n;
      for (size_t i = 1; i <= n; ++i) {
        float v = tokens[i];
        if (!(v >= 0 && v < w.vocab) || v != float(size_t(v)))
          return false;
        if (size_t(v) == word(args[0], 1) || size_t(v) == word(args[0], 2)) {
          used = i;
          break;
        }
      }
      // The first step always reads the original, committed buffers.
      if (used < n) {
        n = used;
        continue;
      }
      tx.retain_previous(stack);
      commit(stack, n);
      std::copy(tokens + 1, tokens + 1 + n, dst.data);
      std::fill(dst.data + n, dst.data + dst.len, tokens[n]);
      if (trace & 2)
        fprintf(
            stderr,
            "tensor path=hybrid-continuation start=%zu steps=%zu "
            "submissions=%zu dispatches=%zu input_bytes=%zu output_bytes=%zu "
            "kv_append_bytes=%zu state_bytes=%zu vocab_bytes=%zu "
            "scratch_bytes=%zu validation_bytes=%zu state_reused_bytes=%zu gpu_ms=%.3f\n",
            w.s.start, n, attempt, dispatches,
            4 * (1 + w.steps * w.s.pairs * 2), n * 4,
            8 * w.s.full * n * w.stride(), w.stateBytes(), w.weights() * 4,
            w.words() * 4, stack.validation, tx.reused, ms);
      return true;
    }
    return false;
  }
};

static bool submit_window(Stack &stack, const Head &head, const Window &w,
                          const Slice *args, Slice dst) {
  Transaction tx{stack.s};
  if (!tx.reserve(w.words(), w.stateBytes()) || !stack.bind())
    return false;
  if (!tx.candidates(stack, false))
    return false;
  Rollout rollout(w, head);
  return rollout.run(stack, tx, args, dst);
}

static size_t continuation(const size_t *d, const Slice *args, Slice dst) {
  bool plan = d[6] == 346;
  ensure_detected();
  if (!(available & GPU))
    return plan ? 0 : 4;
  @autoreleasepool {
    std::lock_guard<std::mutex> lock(resident_lock);
    Shape s{1, d[1], 0, d[3], d[4], d[5], d[7], d[8], d[9]};
    auto ids = args[0];
    if (plan) {
      if (ids.len != 8 || d[3] > UINT32_MAX || d[0] > 8)
        return 0;
      s.capacity = s.start + d[0];
      s.scans = word(ids, 0);
      s.full = word(ids, 1);
      s.hidden = word(ids, 2);
      Window w{s, d[0], d[2]};
      bool warm = word(ids, 3);
      return w.valid() && w.allowed(warm) && w.fits(warm) ? w.steps : 0;
    }
    if (ids.len < 6 || !dst.len || dst.len > 8 || s.pairs > 64 ||
        args[1].len != s.pairs * dst.len || args[2].len != args[1].len)
      return 1;
    Head head{find_resident(d[0]), find_resident(d[2]), find_resident(d[1])};
    if (!head.weight || !head.valid(head.weight->rows))
      return 1;
    s.width = head.weight->rows;
    try {
      Stack stack{s, nullptr, nullptr, nullptr};
      stack.reads = {head.embed, head.weight, head.gain};
      ids.data += 6;
      ids.len -= 6;
      if (auto err = stack.resolve_layers(ids))
        return err;
      Window w{stack.s, dst.len, head.weight->bf_cols};
      if (!w.valid() || word(args[0], 0) >= w.vocab)
        return 1;
      if (!w.allowed(true) || !w.fits(true))
        return 4;
      pthread_mutex_lock(&gpu_lock);
      bool ok = submit_window(stack, head, w, args, dst);
      pthread_mutex_unlock(&gpu_lock);
      if (!ok)
        return 4;
      report_kernel(GPU, "resident-hybrid-continuation");
      return 0;
    } catch (const std::bad_alloc &) {
      return 3;
    }
  }
}
