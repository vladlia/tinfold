#pragma once
// One selected slice of a rank-three GGML tensor per route. The packed
// weights are staged eight experts at a time. Gate, up and down need not use
// the same block type.
static void gg_expert_cpu(const QuantMatrix &q, const size_t *ids,
                          unsigned rows, const float *x, bool separate,
                          float *out) {
  std::vector<float> w(q.in_cols);
  for (unsigned e = 0; e < 8; e++) {
    auto *in = x + (separate ? e * q.in_cols : 0);
    for (unsigned r = 0; r < rows; r++) {
      gg_row(q, ids[e] * rows + r, w.data());
      float acc = 0;
      for (size_t i = 0; i < q.in_cols; i++)
        acc += w[i] * in[i];
      out[e * rows + r] = acc;
    }
  }
}

#if TF_METAL
static bool gg_expert_metal(const QuantMatrix &q, const size_t *ids,
                            unsigned rows, const float *x, bool separate,
                            float *out) {
  size_t xb = q.in_cols * sizeof(float) * (separate ? 8 : 1);
  size_t yb = 8 * rows * sizeof(float);
  if (!ensure_quant_scratch(xb, yb))
    return false;
  memcpy([q_scratch_x contents], x, xb);
  @autoreleasepool {
    auto cb = [queue commandBuffer];
    auto enc = [cb computeCommandEncoder];
    if (!cb || !enc)
      return false;
    for (unsigned e = 0; e < 8; e++)
      gg_encode(enc, q, 1, q_scratch_x, separate ? e * q.in_cols * 4 : 0,
                q_scratch_y, e * rows * 4, ids[e] * rows, rows);
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
      return false;
    memcpy(out, [q_scratch_y contents], yb);
    return true;
  }
}

#else
static bool gg_expert_metal(const QuantMatrix &, const size_t *, unsigned,
                            const float *, bool, float *) {
  return false;
}
#endif

static size_t gg_experts(const size_t d[10], const Slice s[3], Slice dst) {
  std::lock_guard<std::mutex> lock(resident_lock);
  if (d[0] > INT_MAX || d[2] > INT64_MAX - (1ull << 30) || d[3] > 255 ||
      s[1].len != 8)
    return 1;
  QuantMatrix q;
  q.gg_type = d[3];
  if (!gg_stride(q.gg_type))
    return 1;
  bool separate = d[1] != 0;
  unsigned rows = separate ? 2048 : 512;
  q.in_cols = separate ? 512 : 2048;
  q.out_rows = 8 * rows;
  q.w_row_bytes = q.in_cols / gg_width(q.gg_type) * gg_stride(q.gg_type);
  size_t slice = rows * q.w_row_bytes;
  if (s[0].len < q.in_cols * (separate ? 8 : 1) || dst.len < 8 * rows)
    return 1;
  q.segs.emplace_back();
  auto &seg = q.segs.back();
  seg.bytes = 8 * slice;
  seg.rows = q.out_rows;
  pthread_mutex_lock(&gpu_lock);
  if (gg_pipeline(q.gg_type))
    seg.metal = new_buffer(seg.bytes);
  pthread_mutex_unlock(&gpu_lock);
  if (!seg.metal) {
    seg.host = static_cast<uint8_t *>(malloc(seg.bytes));
    if (!seg.host)
      return 1;
  }
  size_t ids[8];
  for (unsigned i = 0; i < 8; i++) {
    float v = s[1].data[i];
    if (!(v >= 0 && v < 256))
      return 1;
    if (pread(int(d[0]), seg.ptr() + i * slice, slice,
              d[2] + size_t(v) * slice) != ssize_t(slice))
      return 1;
    ids[i] = i;
  }
  if (qm_has_metal(q)) {
    pthread_mutex_lock(&gpu_lock);
    bool ok = gg_expert_metal(q, ids, rows, s[0].data, separate, dst.data);
    pthread_mutex_unlock(&gpu_lock);
    if (ok)
      return 0;
  }
  gg_expert_cpu(q, ids, rows, s[0].data, separate, dst.data);
  return 0;
}
