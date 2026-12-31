// Exact-size candidates allow publication by exchanging allocations.
// Preserve the prefix and untouched suffix of each KV cache on the GPU.
struct Transaction {
  const Shape &s;
  id<MTLBuffer> result;
  size_t pending = 0;

  RecurrentStaging spare;
  size_t reused = 0;
  ~Transaction() { staging.used -= pending; }

  // Move the idle buffers out of staging before reservation. Candidate
  // bytes cover them until commit, even if reserve_sizes trims staging.
  void checkout() {
    staging.used -= recurrent_staging.bytes;
    if (recurrent_staging.scans == s.scans && recurrent_staging.hk == s.hk &&
        recurrent_staging.hv == s.hv)
      spare = std::move(recurrent_staging);
    recurrent_staging = {};
    reused = spare.bytes;
    if (!spare.slots) {
      spare.slots.reset(new (std::nothrow) RecurrentStaging::Pair[s.scans]());
      spare.scans = s.scans;
      spare.hk = s.hk;
      spare.hv = s.hv;
    }
    spare.bytes = 0;
  }

  bool candidates(Stack &stack, bool prefill) {
    size_t i = 0;
    for (auto &l : stack.layers) {
      if (l.full && !prefill)
        continue;
      if (!l.full && spare.slots) {
        auto &pair = spare.slots[i++];
        l.next[0] = pair.state;
        l.next[1] = pair.history;
      }
      if (!l.next[0])
        l.next[0] = allocate(l.first);
      if (!l.next[1])
        l.next[1] = allocate(l.second);
      if (!l.next[0] || !l.next[1])
        return false;
    }
    return true;
  }

  // A mapped allocation belongs to its page owner, never to staging.
  // Save only the displaced buffers after the whole command succeeds.
  static id<MTLBuffer> reusable(Resident *r) {
    if (r->mapped || r->metal.length != r->rows * r->cols * sizeof(float))
      return nil;
    return r->metal;
  }
  void retain_previous(Stack &stack) {
    if (!spare.slots)
      return;
    size_t i = 0;
    for (auto &l : stack.layers) {
      if (l.full)
        continue;
      auto &pair = spare.slots[i++];
      pair.state = reusable(l.first);
      pair.history = reusable(l.second);
      spare.bytes += pair.state.length + pair.history.length;
    }
    pending -= spare.bytes;
    recurrent_staging = std::move(spare);
    retention.recurrent.observe(retention.active != 0);
  }

  id<MTLBuffer> allocate(Resident *r) {
    return [device newBufferWithLength:r->rows * r->cols * 4
                               options:MTLResourceStorageModeShared];
  }
  bool reserve(size_t words, size_t bytes) {
    if (bytes > staging.limit || words > (staging.limit - bytes) / 4)
      return false;
    checkout();
    size_t sizes[] = {words, 0, 0, 0};
    if (!reserve_sizes(sizes))
      return false;
    if (bytes > staging.limit - staging.used) {
      clear_staging();
      if (!reserve_sizes(sizes))
        return false;
    }
    pending = bytes;
    staging.add(bytes);
    return true;
  }
  bool prepare(Stack &stack) {
    if (!reserve(s.scratch(), s.candidates() * 4))
      return false;
    result = allocate(stack.x);
    return result && candidates(stack, true);
  }
  bool preserve(id<MTLCommandBuffer> cmd, Stack &stack) {
    size_t prefix = s.start * s.kv * 128 * 4;
    size_t end = (s.start + s.rows) * s.kv * 128 * 4;
    size_t tail = s.cache() * 4 - end;
    if (!prefix && !tail)
      return true;
    auto blit = [cmd blitCommandEncoder];
    if (!blit)
      return false;
    for (auto &l : stack.layers)
      if (l.full) {
        for (int i = 0; i < 2; ++i) {
          auto old = (i ? l.second : l.first)->metal;
          if (prefix)
            [blit copyFromBuffer:old
                     sourceOffset:0
                         toBuffer:l.next[i]
                destinationOffset:0
                             size:prefix];
          if (tail)
            [blit copyFromBuffer:old
                     sourceOffset:end
                         toBuffer:l.next[i]
                destinationOffset:end
                             size:tail];
        }
      }
    [blit endEncoding];
    return true;
  }

  static void publish(Resident *r, id<MTLBuffer> candidate) {
    if (r->mapped)
      tf_tensor_pages_release(r->data);
    r->mapped = false;
    r->metal = candidate;
    r->data = static_cast<float *>(candidate.contents);
    r->range = Resident::Unknown;
  }
  void commit(Stack &stack) {
    retain_previous(stack);
    publish(stack.x, result);
    for (auto &l : stack.layers) {
      publish(l.first, l.next[0]);
      publish(l.second, l.next[1]);
      l.first->range = l.full ? Resident::HybridKey : Resident::DeltaState;
      l.second->range = l.full ? Resident::HybridValue : Resident::DeltaHistory;
    }
  }
};

struct Encoder {
  id<MTLComputeCommandEncoder> enc;
  const Shape &s;
  Pass residual, mid, norm, update, work, bad;
  Encoder(id<MTLComputeCommandEncoder> e, const Shape &shape)
      : enc(e), s(shape), residual(buffers[0]), mid(residual.at(s.count())),
        norm(mid.at(s.count())), update(norm.at(s.count())),
        work(update.at(s.count())), bad(buffers[0], s.scratch() - 1) {}

  bool dispatch(id<MTLComputePipelineState> p, size_t n,
                std::initializer_list<Pass> args, bool rms = false,
                bool add = false) {
    if (!delta::suitable(p))
      return false;
    [enc setComputePipelineState:p];
    size_t i = 0;
    for (auto &a : args)
      a.bind(enc, i++);
    uint32_t dims[] = {uint32_t(n), uint32_t(s.width), uint32_t(add)};
    [enc setBytes:dims length:sizeof dims atIndex:i];
    bad.bind(enc, i + 1);
    [enc dispatchThreads:MTLSizeMake(rms ? n : (n + 3) / 4, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    return true;
  }

  bool mix(const Stack &stack, const Layer &l) {
    if (l.full)
      return s.attention().encode(enc, norm, l.mix, stack.co->metal,
                                  stack.si->metal, l.next[0], l.next[1], work,
                                  update, bad);
    return scan(l, false);
  }
  bool scan(const Layer &l, bool resume) {
    delta::Matrices m;
    for (int i = 0; i < 4; ++i) {
      m.r[i] = l.mix[i];
      m.r[delta::Conv + i] = l.mix[i + 5];
    }
    m.r[delta::Down] = l.mix[4];
    return delta::encode(enc, s.scan(), m, work, norm,
                         resume ? l.next[0] : l.first->metal,
                         resume ? l.next[1] : l.second->metal, l.next[0],
                         l.next[1], update, bad);
  }
  bool ff(const Layer &l) {
    static auto silu = load_pipeline(@"hybrid_swiglu");
    size_t n = s.rows * s.hidden;
    Pass up = work.at(n);
    return delta::project(enc, s.rows, norm, l.gate, work, bad, false, false) &&
           delta::project(enc, s.rows, norm, l.up, up, bad, false, false) &&
           dispatch(silu, n, {work, up}) &&
           delta::project(enc, s.rows, work, l.down, update, bad, true);
  }
  template <class Mixer, class Feed>
  bool blocks(const Stack &stack, Pass input, Pass result, Mixer mixer,
              Feed feed) {
    static auto rms = load_pipeline(@"hybrid_norm");
    static auto add = load_pipeline(@"hybrid_add");

    bool carry = false;
    for (auto &l : stack.layers) {
      if (!dispatch(rms, s.rows,
                    {input, update, l.input->metal, residual, norm}, true,
                    carry) ||
          !mixer(l) ||
          !dispatch(rms, s.rows, {residual, update, l.post->metal, mid, norm},
                    true, true) ||
          !feed(l))
        return false;
      // Fold this FFN residual addition into the next input RMSNorm.
      input = mid;
      carry = true;
    }
    return dispatch(add, s.count(), {mid, update, result});
  }
  bool run(const Stack &stack, Pass result) {
    return blocks(
        stack, stack.x->metal, result,
        [&](const Layer &l) { return mix(stack, l); },
        [&](const Layer &l) { return ff(l); });
  }
};

static bool submit(Stack &stack) {
  auto &s = stack.s;
  Transaction tx{s};
  if (!tx.prepare(stack) || !stack.bind())
    return false;
  auto cmd = [queue commandBuffer];
  if (!tx.preserve(cmd, stack))
    return false;
  auto enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  auto flag = static_cast<uint32_t *>(buffers[0].contents) + s.scratch() - 1;
  *flag = 0;
  Encoder encoder(enc, s);
  bool ok = encoder.run(stack, tx.result);
  [enc endEncoding];
  if (!ok)
    return false;
  [cmd commit];
  [cmd waitUntilCompleted];
  if (cmd.status != MTLCommandBufferStatusCompleted || *flag) {
    if (trace & 2)
      fprintf(stderr, "tensor path=hybrid-rejected flag=%u\n", *flag);
    return false;
  }
  tx.commit(stack);
  if (trace & 2)
    fprintf(stderr,
            "tensor path=hybrid-stats rows=%zu start=%zu submissions=1 "
            "dispatches=%zu weights_bytes=%zu input_bytes=%zu output_bytes=%zu "
            "state_bytes=%zu kv_write_bytes=%zu kv_copy_bytes=%zu "
            "validation_bytes=%zu scratch_bytes=%zu candidate_bytes=%zu "
            "state_reused_bytes=%zu gpu_ms=%.3f\n",
            s.rows, s.start, (6 + s.scan().dispatches()) * s.scans + 13 * s.full + 1,
            s.weights() * 4,
            (s.count() + 2 * s.rows * s.pairs) * 4, s.count() * 4,
            s.fixed() * s.scans * 4, 2 * s.full * s.rows * s.kv * 128 * 4,
            (s.states() - s.active()) * 4, stack.validation, s.scratch() * 4,
            s.candidates() * 4, tx.reused, 1000 * (cmd.GPUEndTime - cmd.GPUStartTime));
  return true;
}
