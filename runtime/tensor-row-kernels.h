// Row operations. Each reduction runs in index order.
static void rotate_row(const Rows &r, size_t i, const float *x, float *out) {
#pragma clang fp contract(off)
  if (out != x)
    memcpy(out, x, r.n * sizeof(float));
  for (size_t j = 0; j < r.half; j++) {
    float a = x[r.offset + j], b = x[r.offset + r.half + j];
    float co = r.b[(r.position + i) * r.sb + j],
          si = r.c[(r.position + i) * r.sc + j];
    out[r.offset + j] = a * co - b * si;
    out[r.offset + r.half + j] = b * co + a * si;
  }
}

static void swiglu_row(const float *x, const float *up, float *out,
                       size_t n, bool vector) {
  size_t j = 0;
  if (vector) {
    for (; j + 4 <= n; j += 4) {
      auto v = vld1q_f32(x + j);
      auto e = shifted_exp4(vnegq_f32(vabsq_f32(v)));
      auto num = vbslq_f32(vcltzq_f32(v), v * e, v);
      auto gate = num / (vdupq_n_f32(1.f) + e);
      vst1q_f32(out + j, gate * vld1q_f32(up + j));
    }
  }
  for (; j < n; ++j) {
    float v = x[j], e = shifted_exp(-fabsf(v));
    float gate = (v < 0 ? v * e : v) / (1.f + e);
    out[j] = gate * up[j];
  }
}

static void compute_row(const Rows &r, size_t i, bool vector) {
  const float *x = r.x + i * r.sx;
  float *out = r.out + i * r.so;
  switch (r.op) {
  case RMS: {
    float sum = 0;
    for (size_t j = 0; j < r.n; j++)
      sum = fmaf(x[j], x[j], sum);
    float scale = 1.f / sqrtf(sum / float(r.n) + r.epsilon);
    for (size_t j = 0; j < r.n; j++)
      out[j] = (x[j] * scale) * r.b[j];
    break;
  }
  case Softmax:
    if (x != out)
      memcpy(out, x, r.n * sizeof(float));
    normalize_scores(out, r.n, 1.f);
    break;
  case SwiGLU:
    swiglu_row(x, r.b + i * r.sb, out, r.n, vector);
    break;
  case Rope:
    rotate_row(r, i, x, out);
    break;
  }
}

// The pointwise region rounds after multiplication. Both backends disable
// contraction for this operation and preserve the second operand on ties.
static void cpu_chain(float *dst, const float *x, const float *bias,
                      float scale, size_t n, bool scalar) {
#pragma clang fp contract(off)
  size_t i = 0;
  if (!scalar) {
    auto zero = vdupq_n_f32(0);
    for (; i + 4 <= n; i += 4) {
      auto a = vmulq_n_f32(vld1q_f32(x + i), scale);
      auto z = vaddq_f32(a, vld1q_f32(bias + i));
      vst1q_f32(dst + i, vbslq_f32(vcltq_f32(z, zero), zero, z));
    }
  }
  for (; i < n; i++) {
    float z = x[i] * scale + bias[i];
    dst[i] = z < 0 ? 0 : z;
  }
}
