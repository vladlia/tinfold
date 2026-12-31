#if TF_METAL
// The second dispatch is speculative. Its result stays private until the
// intermediate has passed the same range check as an uploaded operand.
static bool submit_pair(Product first, Product second, Resident *a, Resident *b,
                        Resident *c, Resident *tmp, Resident *out) {
  static id<MTLComputePipelineState> check;
  if (!check)
    check = load_pipeline(@"check_intermediate");
  if (!rejected)
    rejected = [device newBufferWithLength:4
                                   options:MTLResourceStorageModeShared];
  if (!check || !rejected)
    return false;
  *(uint32_t *)rejected.contents = 0;
  id<MTLCommandBuffer> cmd = [queue commandBuffer];
  id<MTLBuffer> lhs[] = {a->metal, b->metal, a->metal, tmp->metal};
  id<MTLBuffer> rhs[] = {tmp->metal, c->metal, tmp->metal, out->metal};
  if (!encode_product(cmd, first, lhs))
    return false;
  id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
  if (!enc)
    return false;
  [enc setComputePipelineState:check];
  [enc setBuffer:tmp->metal offset:0 atIndex:0];
  [enc setBuffer:rejected offset:0 atIndex:1];
  [enc dispatchThreads:MTLSizeMake(first.m * first.n, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
  [enc endEncoding];
  if (!encode_product(cmd, second, rhs, nullptr, rejected))
    return false;
  [cmd commit];
  [cmd waitUntilCompleted];
  return cmd.status == MTLCommandBufferStatusCompleted &&
         !*(uint32_t *)rejected.contents;
}

#else
static bool submit_pair(Product, Product, Resident *, Resident *, Resident *,
                        Resident *, Resident *) {
  return false;
}
#endif

static size_t resident_pair(const size_t *d) {
  TF_POOL {
    std::lock_guard<std::mutex> lock(resident_lock);
    auto a = find_resident(d[0]), b = find_resident(d[1]),
         c = find_resident(d[2]);
    auto tmp = find_resident(d[3]), out = find_resident(d[4]);
    if (!a || !b || !c || !tmp || !out || a->cols != b->rows ||
        b->cols != c->rows || tmp->rows != a->rows || tmp->cols != b->cols ||
        out->rows != a->rows || out->cols != c->cols)
      return 1;
    // An implicit sequence must commit its first product even if the
    // second destination was frozen through another owner.
    if (d[6] == 272 && out->immutable) {
      size_t one[10] = {d[0], d[1], d[3], 0, 0, 0, 13};
      size_t status = run_resident(one);
      return status ? status : 2;
    }
    if (tmp->immutable || out->immutable)
      return 2;
    if (tmp == out || tmp == a || tmp == b || tmp == c || out == a ||
        out == b || out == c)
      return 2;
    Product first = {a->data, b->data, nullptr, tmp->data, a->rows, b->cols,
                     a->cols, a->cols, b->cols, b->cols,   false};
    Product second = {tmp->data, c->data, nullptr, out->data, a->rows, c->cols,
                      b->cols,   b->cols, c->cols, c->cols,   false};
    ensure_detected();
    if ((auto_batch || d[6] == 257) && gpu_fits(first) && gpu_fits(second) &&
        select_backend(first, false) == GPU &&
        select_backend(second, false) == GPU && tmp->bind() && out->bind() &&
        a->bind() && b->bind() && c->bind() && a->eligible() && b->eligible() &&
        c->eligible()) {
      pthread_mutex_lock(&gpu_lock);
      bool done = submit_pair(first, second, a, b, c, tmp, out);
      pthread_mutex_unlock(&gpu_lock);
      tmp->range = out->range = Resident::Unknown;
      if (done) {
        tmp->range = Resident::Safe;
        report_kernel(GPU, d[6] == 257 ? "resident-batch" : "automatic-batch");
        return 0;
      }
    }
    size_t one[10] = {d[0], d[1], d[3], 0, 0, 0, 13};
    size_t two[10] = {d[3], d[2], d[4], 0, 0, 0, 13};
    size_t status = run_resident(one);
    return status ? status : run_resident(two);
  }
}
