// A continuation consumes one embedding and one angle row per step.
// Input x is only a shape witness for the token-only operation.
static bool bind_inputs(const BlockRun &s) {
  if (s.steps == 1 && !s.prompt_ids.len && !bind_prefix(s.x, s.m)) return false;
  if (s.embedding && !s.embedding->bind()) return false;
  return bind_prefix(s.cosine, s.span()) && bind_prefix(s.sine, s.span());
}

template<class Encoder, class Layer>
static bool encode_draw(Encoder &enc, const std::vector<Layer> &layers,
                        const BlockHead &head) {
  if (enc.split.scan) ++enc.split_steps;
  enc.local_group = enc.gemv && !enc.split.scan ? local_pair(enc.s) : nil;
  if (enc.local_group) ++enc.local_group_steps;
  BlockView input = enc.s.x->metal;
  if (enc.s.steps > 1) {
    if (!enc.gather()) return false;
    input = enc.state;
  } else if (enc.s.prompt_ids.len) {
    if (!enc.gather_prompt()) return false;
    input = enc.state;
  }
  for (auto &l : layers) {
    if (!enc.encode(l, input)) return false;
    input = enc.state;
  }
  return enc.output_head(head);
}

// The last step has the largest prefix. Reserve once, then apply the
// ordinary per-position policy, including at a split-attention crossover.
using SplitPolicy = SplitAttention (*)(const BlockRun &);
static SplitAttention window_split(BlockRun last, SplitPolicy policy) {
  last.start += last.steps - 1;
  return policy(last);
}

// Start GPU work as soon as the first draw is encoded. The second
// command buffer consumes its ID on the same tracked Metal queue. Keep
// all bindings locked until both commands drain, even on encode failure.
template<class Encoder, class Layer>
static bool submit_window(BlockRun &s, Encoder &enc, const std::vector<Layer> &layers,
                          const BlockHead &head, SplitPolicy policy) {
  bool can_split = enc.split.scan != nil;
  if (can_split && s.steps > 1) enc.split = policy(s);
  auto status = static_cast<uint32_t *>(buffers[3].contents) + enc.bad.offset;
  *status = 0;
  if (s.steps > 1) {
    auto ids = static_cast<float *>(buffers[3].contents) + s.token_offset();
    ids[0] = s.seed;
  }
  bool ok = encode_draw(enc, layers, head);
  [enc.serial endEncoding];
  if (!ok) return false;
  auto first = enc.cmd;
  if (s.steps == 1) {
    ok = row_submit(first);
  } else {
    [first commit];
    enc.cmd = [queue commandBuffer];
    enc.serial = [enc.cmd computeCommandEncoder];
    ok = enc.serial != nil;
    for (size_t i = 1; ok && i < s.steps; ++i) {
      ++s.start;
      enc.iteration = i;
      if (can_split && !enc.split.scan) enc.split = policy(s);
      ok = encode_draw(enc, layers, head);
    }
    [enc.serial endEncoding];
    if (ok) ok = row_submit(enc.cmd);
    if (first.status != MTLCommandBufferStatusCompleted) [first waitUntilCompleted];
    ok = ok && first.status == MTLCommandBufferStatusCompleted;
    enc.submissions = 2;
  }
  if (trace & 2) {
    enc.gpu_ms = 1000 * (first.GPUEndTime - first.GPUStartTime);
    if (ok && s.steps > 1)
      enc.gpu_ms += 1000 * (enc.cmd.GPUEndTime - enc.cmd.GPUStartTime);
  }
  return ok && !*status;
}
