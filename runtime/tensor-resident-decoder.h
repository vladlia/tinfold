// Lock order matches resident_pair and memory_request. A successful return
// fences all GPU work, including reads of the last pending cache row.
struct DecoderBuffers {
  Resident *x, *b, *c, *out, *work;
};

static bool bind_prefix(Resident *r, size_t rows) {
  return r->bind() && (r->range == Resident::Safe ||
                       stage(nullptr, r->data, r->cols, rows, r->cols));
}

#if TF_METAL
static bool resident_normalize(id<MTLCommandBuffer> cmd,
                               id<MTLComputePipelineState> pipe,
                               id<MTLBuffer> scores, const Attention &a,
                               size_t row, size_t count) {
  auto enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  [enc setComputePipelineState:pipe];
  [enc setBuffer:scores offset:0 atIndex:0];
  [enc setBuffer:buffers[3] offset:a.rows * a.heads * a.width * 4 atIndex:1];
  uint32_t dims[] = {uint32_t(a.positions()), uint32_t(a.visible(row)),
                     uint32_t(a.heads), 0};
  memcpy(dims + 3, &a.scale, 4);
  [enc setBytes:dims length:sizeof dims atIndex:2];
  [enc dispatchThreadgroups:MTLSizeMake(count * a.heads, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
  [enc endEncoding];
  return true;
}

static bool resident_attention_gpu(const Attention &a, DecoderBuffers b) {
  size_t count = a.rows * a.heads * a.width;
  if (std::max({count, a.positions() * a.stride(),
                a.active() * a.heads * a.positions()}) > (1u << 26) ||
      !bind_prefix(b.x, a.rows) || !bind_prefix(b.b, a.positions()) ||
      (b.b != b.c && !bind_prefix(b.c, a.positions())) || !b.work->bind() ||
      !b.out->bind())
    return false;
  static id<MTLComputePipelineState> scores, softmax, values;
  if (!scores)
    scores = load_pipeline(@"attention_scores");
  if (!softmax)
    softmax = load_pipeline(@"attention_normalize");
  if (!values)
    values = load_pipeline(@"resident_values");
  size_t sizes[] = {0, 0, 0, count + 1};
  if (!scores || !softmax || !values || !reserve_sizes(sizes))
    return false;
  auto bad = (uint32_t *)buffers[3].contents + count;
  *bad = 0;
  auto cmd = [queue commandBuffer];
  for (size_t row = 0; row < a.rows; row += a.active()) {
    size_t n = std::min(a.active(), a.rows - row);
    if (!encode_attention(cmd, scores, a, row, n, true, b.x->metal, b.b->metal,
                          b.work->metal, 0) ||
        !resident_normalize(cmd, softmax, b.work->metal, a, row, n) ||
        !encode_attention(cmd, values, a, row, n, false, b.work->metal,
                          b.c->metal, buffers[3], 0, true))
      return false;
  }
  return publish_rows(cmd, b.out->metal, count) && row_submit(cmd) && !*bad;
}

#else
static bool resident_attention_gpu(const Attention &, DecoderBuffers) {
  return false;
}
#endif

static bool same_shape(Resident *x, Resident *y) {
  return x && y && x->rows == y->rows && x->cols == y->cols;
}

static size_t resident_attention(const size_t *d, DecoderBuffers b) {
  size_t heads = d[7], kv = d[8], width = d[9], start = d[5], rows = b.x->rows;
  if (!b.work || !rows || !heads || !kv || heads % kv || !width ||
      b.x->cols % heads || b.x->cols / heads != width ||
      !same_shape(b.b, b.c) || b.b->cols != kv * width || start > b.b->rows ||
      rows > b.b->rows - start)
    return 1;
  if (b.work->immutable || b.work == b.x || b.work == b.b ||
      b.work == b.c || b.work == b.out)
    return 2;
  Attention a{b.x->data,
              b.b->data,
              b.c->data,
              b.out->data,
              b.work->data,
              rows,
              heads,
              kv,
              width,
              start,
              1.f / sqrtf(float(width))};
  if (b.work->rows * b.work->cols / a.active() / heads < a.positions())
    return 1;
  Backend path = attention_backend(a);
  b.work->range = Resident::Unknown;
  if (path == GPU) {
    pthread_mutex_lock(&gpu_lock);
    bool ok = resident_attention_gpu(a, b);
    pthread_mutex_unlock(&gpu_lock);
    if (!ok)
      return 4;
  } else
    attention_cpu(a, path);
  report_kernel(path, "resident-attention");
  return 0;
}

static bool bind_table(Resident *table, const Rows &r) {
  if (!r.half)
    return true;
  if (table->rows * table->cols > (1u << 26) || !table->bind())
    return false;
  return table->range == Resident::Safe ||
         stage(nullptr, table->data + r.position * r.half, r.half, r.m, r.half);
}

static bool resident_row_gpu(const Rows &r, DecoderBuffers b) {
  if (!row_range(r) || !b.x->bind() || !b.x->eligible() || !b.out->bind())
    return false;
  if (r.op == Rope) {
    if (!bind_table(b.b, r) || !bind_table(b.c, r))
      return false;
  } else if (b.b && (!b.b->bind() || !b.b->eligible()))
    return false;
  DeviceBuffer bound[] = {b.x->metal, b.b ? b.b->metal : nullptr,
                          b.c ? b.c->metal : nullptr, b.out->metal};
  return metal_rows(r, bound);
}

static Slice resident_slice(Resident *r) {
  if (!r)
    return {};
  return {r->data, r->rows * r->cols};
}

static size_t resident_rows(const size_t *d, DecoderBuffers b) {
  size_t op = d[6] - resident_row_offset;
  if (op == RMS && (!b.b || b.b->rows != 1 || b.b->cols != b.x->cols))
    return 1;
  if (op == SwiGLU && !same_shape(b.x, b.b))
    return 1;
  if (op == Rope && (!same_shape(b.b, b.c) || d[7] > b.b->rows ||
                     b.x->rows > b.b->rows - d[7]))
    return 1;
  size_t n = b.x->cols, side = b.b ? b.b->cols : 0;
  size_t desc[] = {b.x->rows, n,  n,    side, side,
                   n,         op, d[7], d[8], op == Rope ? side : 0};
  Slice inputs[] = {resident_slice(b.x), resident_slice(b.b),
                    resident_slice(b.c)};
  Rows r{};
  auto status = decode_rows(inputs, resident_slice(b.out), desc, r);
  if (status || !r.m || !r.n)
    return status;
  ensure_detected();
  if (forced == GPU) {
    pthread_mutex_lock(&gpu_lock);
    bool ok = resident_row_gpu(r, b);
    pthread_mutex_unlock(&gpu_lock);
    if (!ok)
      return 4;
    report_kernel(GPU, "resident-rows");
  } else
    cpu_rows(r);
  return 0;
}

static size_t resident_decoder(const size_t *d) {
  TF_POOL {
    std::lock_guard<std::mutex> lock(resident_lock);
    DecoderBuffers b{find_resident(d[0]), find_resident(d[1]),
                     find_resident(d[2]), find_resident(d[3]),
                     find_resident(d[4])};
    if (!same_shape(b.x, b.out))
      return 1;
    if (b.out->immutable || b.out == b.x || b.out == b.b || b.out == b.c)
      return 2;
    size_t status =
        d[6] == resident_attention_op ? resident_attention(d, b) : resident_rows(d, b);
    if (!status)
      b.out->range = Resident::Unknown;
    return status;
  }
}
