// Resident gated delta rule. One synchronous command keeps the convolution,
// normalized Q/K, scan and gated output on Metal. The three destinations
// are published together only after every dispatch succeeds.
namespace delta {
enum Index {
  QKV,
  Z,
  A,
  B,
  Conv,
  Gain,
  LogRate,
  Bias,
  State,
  History,
  Output,
  Input,
  Down,
  Count
};

struct Shape {
  size_t rows, keys, values, in = 0, out = 0;
  bool projected() const { return in != 0; }
  size_t dispatches() const { return projected() ? (rows == 1 ? 4 : 8) : 3; }
  size_t published() const { return projected() ? rows * out : output(); }
  size_t projections() const { return filtered() + output(); }
  // One write and read per intermediate. The fused singleton keeps
  // raw QKV and both unactivated gates in registers.
  size_t intermediate_words() const {
    if (!projected())
      return projections();
    if (rows == 1)
      return filtered() + 3 * output();
    return 2 * projections() + output();
  }
  // After convolution the scan can overwrite the raw QKV prefix.
  // Finish still reads the last three rows to publish history. Leave
  // space before QKV when the result would extend into those rows.
  size_t raw_offset() const {
    size_t dead = rows > 3 ? (rows - 3) * channels() : 0;
    return result_offset() + (output() > dead ? output() - dead : 0);
  }
  size_t status() const {
    if (!projected())
      return result_offset() + output();
    // A singleton fuses projection and filtering. Only Z survives.
    return rows == 1 ? offset(Z) + output() : raw_offset() + projections();
  }
  size_t offset(Index i) const {
    if (rows == 1 && i == Z)
      return result_offset() + output();
    size_t base = raw_offset();
    if (i == QKV)
      return base;
    base += rows * channels();
    if (i == Z)
      return base;
    return base + output() + (i == B ? rows * values : 0);
  }
  size_t channels() const { return (2 * keys + values) * 128; }
  size_t width() const { return values * 128; }
  size_t state() const { return width() * 128; }
  size_t history() const { return 3 * channels(); }
  size_t output() const { return rows * width(); }
  size_t filtered() const { return rows * (channels() + 2 * values); }
  // A gate pair occupies two words. Pad an odd number of pairs before
  // the float4 read in the final dispatch.
  size_t result_offset() const { return (filtered() + 3) & ~size_t(3); }
  size_t scratch() const {
    return status() + published() + state() + history() + 1;
  }

  bool supported() const {
    // Intermediate and result share one allocation and use uint indexing.
    return keys && values && keys <= values && values % keys == 0 && rows &&
           rows <= UINT32_MAX && values <= UINT32_MAX / (128 * 128) &&
           status() < UINT32_MAX &&
           (!projected() ||
            (in <= UINT32_MAX / rows && out <= UINT32_MAX / rows &&
             in <= UINT32_MAX / channels() && out <= UINT32_MAX / width()));
  }

  // Each BF16 row ends at a four-element boundary.
  size_t resident_words() const {
    size_t common =
        4 * channels() + 128 + 2 * values + state() + history() + published();
    if (!projected())
      return common + projections();
    size_t weights =
        in * (channels() + width() + 2 * ((values + 3) & ~size_t(3))) +
        width() * ((out + 3) & ~size_t(3));
    return common + rows * in + weights / 2;
  }

  bool worthwhile() const {
    // Amortize synchronization over a batch and enough recurrent work.
    return rows >= 32 && rows * state() >= (1u << 21);
  }
};

struct Matrices {
  Resident *r[Count] = {};
  size_t input = 0;
  size_t resolve(const Shape &s, Slice ids) {
    size_t count = s.projected() ? Count : Input;
    if (ids.len != count * 2)
      return 1;
    size_t m = s.rows, h = s.values, w = s.width(), c = s.channels();
    size_t k = s.projected() ? s.in : m;
    const size_t shapes[Count][2] = {{k, c},
                                     {k, w},
                                     {k, h},
                                     {k, h},
                                     {c, 4},
                                     {1, 128},
                                     {1, h},
                                     {1, h},
                                     {w, 128},
                                     {c, 3},
                                     {m, s.projected() ? s.out : w},
                                     {m, k},
                                     {w, s.out}};
    const Index order[] = {Input, QKV,     Z,    A,     B,       Down,  Conv,
                           Gain,  LogRate, Bias, State, History, Output};
    for (size_t j = 0; j < count; ++j) {
      int i = s.projected() ? int(order[j]) : int(j);
      size_t handle;
      memcpy(&handle, ids.data + 2 * j, sizeof handle);
      auto p = r[i] = find_resident(handle);
      bool weight = s.projected() && (i <= B || i == Down);
      if (!p || p->rows != shapes[i][0] || weight != bool(p->bf_cols) ||
          (weight ? p->bf_cols : p->cols) != shapes[i][1])
        return 1;
      if (i < State || i > Output)
        input += p->rows * p->cols;
    }
    for (int i = State; i <= Output; ++i) {
      if (r[i]->immutable)
        return 2;
      for (size_t j = 0; j < count; ++j)
        if (j != size_t(i) && r[i] == r[j])
          return 2;
    }
    return 0;
  }
  id<MTLBuffer> operator[](Index i) const { return r[i]->metal; }
};

// Give the exact-size staging allocation to the resident handle. Reuse the
// old Metal allocation on the next call. Page-backed bindings instead belong
// to the page allocator and can have extra padding.
static void publish(Resident *r, int slot) {
  id<MTLBuffer> old = r->metal;
  if (r->mapped) {
    tf_tensor_pages_release(r->data);
    r->mapped = false;
    old = nil;
  }
  r->metal = buffers[slot];
  r->data = static_cast<float *>(r->metal.contents);
  r->range = Resident::Unknown;
  staging.used -= buffers[slot].length;
  buffers[slot] = old;
  staging.add(old.length);
}

static bool reserve(const Shape &s) {
  size_t sizes[] = {s.status() + 1, s.state(), s.history(), s.published()};
  for (int i = 1; i < 4; ++i) {
    if (buffers[i].length > sizes[i] * 4) {
      staging.used -= buffers[i].length;
      buffers[i] = nil;
    }
  }
  return reserve_sizes(sizes);
}

struct Pass {
  id<MTLBuffer> buf;
  size_t offset;
  Pass(id<MTLBuffer> b, size_t start = 0) : buf(b), offset(start) {}
  Pass at(size_t words) const { return Pass(buf, offset + words); }
  void bind(id<MTLComputeCommandEncoder> enc, size_t index) const {
    [enc setBuffer:buf offset:offset * sizeof(float) atIndex:index];
  }
};

static void launch(id<MTLComputeCommandEncoder> enc,
                   id<MTLComputePipelineState> p, size_t x, size_t y,
                   const Shape &s, Pass bad, std::initializer_list<Pass> args,
                   bool in_place = false) {
  [enc setComputePipelineState:p];
  int i = 0;
  for (auto &v : args)
    v.bind(enc, i++);
  uint32_t dims[] = {uint32_t(in_place ? 0 : s.rows), uint32_t(s.keys),
                     uint32_t(s.values)};
  [enc setBytes:dims length:sizeof dims atIndex:i];
  bad.bind(enc, i + 1);
  [enc dispatchThreadgroups:MTLSizeMake(x, y, 1)
      threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
}

static bool suitable(id<MTLComputePipelineState> p) {
  return p.threadExecutionWidth == 32 &&
         p.maxTotalThreadsPerThreadgroup >= 32 &&
         p.staticThreadgroupMemoryLength <= device.maxThreadgroupMemoryLength;
}

// Use the ordinary ordered BF16 product for the four input matrices.
// A narrow final projection can split the depth across a SIMD group.
// Only defer the operand guard if the consuming kernel checks the result.
static bool project(id<MTLComputeCommandEncoder> enc, size_t rows, Pass x,
                    Resident *w, Pass out, Pass bad, bool narrow = false,
                    bool check = true) {
  static auto ordered = load_pipeline(@"resident_bf16_product");
  static auto reduce = load_pipeline(@"delta_project_out");
  size_t n = w->bf_cols;
  bool parallel =
      narrow && suitable(reduce) && n <= reduce.threadExecutionWidth;
  auto p = parallel ? reduce : ordered;
  if (!suitable(p))
    return false;
  [enc setComputePipelineState:p];
  x.bind(enc, 0);
  [enc setBuffer:w->metal offset:0 atIndex:1];
  out.bind(enc, 2);
  uint32_t d[] = {uint32_t(rows), uint32_t(n), uint32_t(w->rows),
                  uint32_t(check), uint32_t(w->panels16)};
  [enc setBytes:d length:sizeof d atIndex:3];
  bad.bind(enc, 4);
  if (parallel)
    [enc dispatchThreadgroups:MTLSizeMake((n + 3) / 4, rows, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
  else
    [enc dispatchThreads:MTLSizeMake((n + 3) / 4, (rows + 3) / 4, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
  return true;
}

static bool bind_operands(const Matrices &m, size_t &validation) {
  for (int i = 0; i < Count; ++i) {
    auto r = m.r[i];
    if (!r)
      continue;
    if (!r->bind())
      return false;
    if (i == Output)
      continue;
    if (!r->eligible(&validation)) {
      if (trace & 2)
        fprintf(stderr, "tensor path=delta-rejected operand=%d\n", i);
      return false;
    }
  }
  return true;
}

// Continuation owns private state and history. The first step reads
// committed buffers; later steps read and write their own candidates.
static bool step(id<MTLComputeCommandEncoder> enc, const Shape &s,
                 const Matrices &m, Pass scratch, Pass x, Pass state,
                 Pass history, Pass next_state, Pass next_history, Pass output,
                 Pass bad) {
  static auto input = load_pipeline(@"delta_step_input");
  static auto scan = load_pipeline(@"delta_step_scan");
  static auto finish = load_pipeline(@"delta_step_finish");
  if (!suitable(input) || !suitable(scan) || !suitable(finish))
    return false;
  bool inplace_history =
      history.buf == next_history.buf && history.offset == next_history.offset;
  bool inplace_state =
      state.buf == next_state.buf && state.offset == next_state.offset;
  Pass result = scratch.at(s.result_offset()), gate = scratch.at(s.offset(Z));
  [enc setComputePipelineState:input];
  size_t i = 0;
  for (auto v : std::initializer_list<Pass>{
           x, m[QKV], m[Z], m[A], m[B], m[Conv], m[LogRate], m[Bias],
           inplace_history ? x : history, next_history, scratch, gate})
    v.bind(enc, i++);
  uint32_t dims[] = {uint32_t(s.in),
                     uint32_t(s.keys),
                     uint32_t(s.values),
                     uint32_t(m.r[QKV]->panels16),
                     uint32_t(m.r[Z]->panels16),
                     uint32_t(m.r[A]->panels16),
                     uint32_t(m.r[B]->panels16),
                     uint32_t(inplace_history)};
  [enc setBytes:dims length:sizeof dims atIndex:i];
  bad.bind(enc, i + 1);
  size_t groups = 2 * s.keys + 2 * s.values + (s.values + 31) / 32;
  [enc dispatchThreadgroups:MTLSizeMake(groups, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
  launch(enc, scan, 128, s.values, s, bad,
         {scratch, inplace_state ? x : state, next_state, result},
         inplace_state);
  launch(enc, finish, s.values, 1, s, bad, {result, gate, m[Gain], scratch});
  return project(enc, 1, scratch, m.r[Down], output, bad, true);
}

// Encode one layer into the caller's transaction. Scratch holds s.status()
// words aligned for float4. The owner validates and binds the matrices,
// clears the shared rejection flag once, then publishes after completion.
static bool encode(id<MTLComputeCommandEncoder> enc, const Shape &s,
                   const Matrices &m, Pass scratch, Pass x, Pass state,
                   Pass history, Pass next_state, Pass next_history,
                   Pass output, Pass bad) {
  if (s.projected() && s.rows == 1)
    return step(enc, s, m, scratch, x, state, history, next_state, next_history,
                output, bad);
  static auto conv = load_pipeline(@"delta_conv");
  static auto scan = load_pipeline(@"delta_scan");
  static auto finish = load_pipeline(@"delta_finish");
  if (!suitable(conv) || !suitable(scan) || !suitable(finish))
    return false;
  if (s.projected()) {
    for (auto i : {QKV, Z, A, B})
      if (!project(enc, s.rows, x, m.r[i], scratch.at(s.offset(i)), bad))
        return false;
  }
  auto operand = [&](Index i) -> Pass {
    return s.projected() ? scratch.at(s.offset(i)) : Pass(m[i]);
  };
  auto result = scratch.at(s.result_offset());
  launch(enc, conv, 2 * s.keys + s.values, s.rows, s, bad,
         {operand(QKV), history, m[Conv], scratch, operand(A), operand(B),
          m[LogRate], m[Bias]});
  launch(enc, scan, 128, s.values, s, bad,
         {scratch, state, next_state, result});
  // The filtered prefix is dead. Reuse it for gated values.
  launch(enc, finish, s.values, s.rows, s, bad,
         {result, operand(Z), m[Gain], s.projected() ? scratch : output,
          operand(QKV), history, next_history});
  return !s.projected() ||
         project(enc, s.rows, scratch, m.r[Down], output, bad, true);
}

static bool submit(const Shape &s, const Matrices &m) {
  if (!reserve(s))
    return false;
  size_t validation = 0;
  if (!bind_operands(m, validation))
    return false;
  auto cmd = [queue commandBuffer];
  auto enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  auto bad = static_cast<uint32_t *>(buffers[0].contents) + s.status();
  *bad = 0;
  Pass x(s.projected() ? m[Input] : nil);
  bool complete =
      encode(enc, s, m, buffers[0], x, m[State], m[History], buffers[1],
             buffers[2], buffers[3], Pass(buffers[0], s.status()));
  [enc endEncoding];
  if (!complete)
    return false;
  [cmd commit];
  [cmd waitUntilCompleted];
  if (cmd.status != MTLCommandBufferStatusCompleted || *bad)
    return false;
  publish(m.r[State], 1);
  publish(m.r[History], 2);
  publish(m.r[Output], 3);
  if (trace & 2) {
    size_t bytes = 4 * (s.state() + s.history());
    fprintf(stderr,
            "tensor path=delta-stats rows=%zu dispatches=%zu input_bytes=%zu "
            "state_read_bytes=%zu state_write_bytes=%zu output_bytes=%zu "
            "intermediate_bytes=%zu scratch_bytes=%zu resident_bytes=%zu "
            "validation_bytes=%zu gpu_ms=%.3f\n",
            s.rows, s.dispatches(), m.input * 4,
            bytes, bytes, s.published() * 4, 8 * s.intermediate_words(),
            s.scratch() * 4, s.resident_words() * 4, validation,
            1000 * (cmd.GPUEndTime - cmd.GPUStartTime));
  }
  return true;
}

static size_t request(const size_t *d, Slice ids) {
  bool plan = d[6] == 340 || d[6] == 342;
  Shape s{d[0], d[1], d[2]};
  if (d[6] >= 341) {
#ifdef TF_NO_PANELS
    return plan ? 0 : 4;
#endif
    if (!d[4] || !d[5])
      return plan ? 0 : 1;
    s.in = d[4];
    s.out = d[5];
  }
  ensure_detected();
  if (d[3] != 128 || !s.supported() || !(available & GPU) ||
      (forced ? forced != GPU : !auto_batch || !s.worthwhile()))
    return plan ? 0 : 4;
  @autoreleasepool {
    std::lock_guard<std::mutex> lock(resident_lock);
    if (plan) {
      size_t free_words = (owned.limit - owned.used) / sizeof(float);
      return s.scratch() <= staging.limit / sizeof(float) &&
                     s.resident_words() <= free_words
                 ? s.rows
                 : 0;
    }
    Matrices m;
    if (auto err = m.resolve(s, ids))
      return err;
    pthread_mutex_lock(&gpu_lock);
    bool ok = submit(s, m);
    pthread_mutex_unlock(&gpu_lock);
    if (!ok)
      return 4;
    report_kernel(GPU, "resident-delta");
    return 0;
  }
}
} // namespace delta
