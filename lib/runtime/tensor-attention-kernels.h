// Attention for one group of query heads: scores, normalization, values.
static float attention_power(int k) {
  uint32_t bits = uint32_t(k + 127) << 23;
  float power;
  memcpy(&power, &bits, sizeof power);
  return power;
}

// Exact counterpart of std/tensor/normalize.exp on the shifted domain.
static float shifted_exp(float x) {
  if (isnan(x) || x <= -104.f)
    return isnan(x) ? x : 0.f;
  if (x >= 89.f)
    return INFINITY;
  int k = int(fmaf(x, 1.4426950408889634f, x < 0 ? -.5f : .5f));
  float hi = fmaf(float(k), -.6931471824645996f, x);
  float r = fmaf(float(k), 1.904654323148236e-9f, hi);
  float v = fmaf(r, .0001984126984126984f, .001388888888888889f);
  v = fmaf(r, v, .008333333333333333f);
  v = fmaf(r, v, .041666666666666664f);
  v = fmaf(r, v, .16666666666666666f);
  v = fmaf(r, v, .5f);
  v = fmaf(r, v, 1.f);
  v = fmaf(r, v, 1.f);
  return (v * attention_power(k / 2)) * attention_power(k - k / 2);
}

// Shifted scores and negative magnitudes are non-positive. Clamp the
// underflow lanes before conversion, then restore zero and NaN results.
static float32x4_t shifted_exp4(float32x4_t x) {
  auto active = vcgtq_f32(x, vdupq_n_f32(-104.f));
  auto z = vbslq_f32(active, x, vdupq_n_f32(0.f));
  auto k = vcvtq_s32_f32(vfmaq_n_f32(vdupq_n_f32(-.5f), z, 1.4426950408889634f));
  auto f = vcvtq_f32_s32(k);
  auto hi = vfmaq_n_f32(z, f, -.6931471824645996f);
  auto r = vfmaq_n_f32(hi, f, 1.904654323148236e-9f);
  auto v = vfmaq_n_f32(vdupq_n_f32(.001388888888888889f), r, .0001984126984126984f);
  v = vfmaq_f32(vdupq_n_f32(.008333333333333333f), r, v);
  v = vfmaq_f32(vdupq_n_f32(.041666666666666664f), r, v);
  v = vfmaq_f32(vdupq_n_f32(.16666666666666666f), r, v);
  v = vfmaq_f32(vdupq_n_f32(.5f), r, v);
  v = vfmaq_f32(vdupq_n_f32(1.f), r, v);
  v = vfmaq_f32(vdupq_n_f32(1.f), r, v);
  auto power = [](int32x4_t n) {
    return vreinterpretq_f32_s32(vshlq_n_s32(vaddq_s32(n, vdupq_n_s32(127)), 23));
  };
  auto half = vrshrq_n_s32(k, 1);
  auto exp = (v * power(half)) * power(k - half);
  auto tiny = vbslq_f32(vceqq_f32(x, x), vdupq_n_f32(0.f), x);
  return vbslq_f32(active, exp, tiny);
}

static float scale_scores(float *scores, size_t n, float scale, bool &vector) {
  size_t j = 0;
  float hi = -INFINITY;
  if (vector && n >= 4) {
    auto top = vdupq_n_f32(hi);
    for (; j + 4 <= n; j += 4) {
      auto v = vmulq_n_f32(vld1q_f32(scores + j), scale);
      vst1q_f32(scores + j, v);
      top = vmaxq_f32(top, v);
    }
    hi = vmaxvq_f32(top);
    // Preserve the ordered comparison and scalar exponential for NaNs.
    if (isnan(hi)) {
      vector = false;
      hi = scores[0];
      for (size_t i = 1; i < j; ++i)
        hi = hi > scores[i] ? hi : scores[i];
    }
  }
  for (; j < n; ++j) {
    float v = scores[j] *= scale;
    if (isnan(v))
      vector = false;
    hi = hi > v ? hi : v;
  }
  return hi;
}

static void normalize_scores(float *scores, size_t n, float scale,
                             bool vector = false) {
  float hi = scale_scores(scores, n, scale, vector);
  float sum = 0;
  size_t p = 0;
  if (vector && isfinite(hi)) {
    for (; p + 4 <= n; p += 4) {
      auto v = shifted_exp4(vld1q_f32(scores + p) - vdupq_n_f32(hi));
      vst1q_f32(scores + p, v);
      for (size_t j = 0; j < 4; ++j)
        sum += v[j];
    }
  }
  for (; p < n; ++p) {
    scores[p] = shifted_exp(scores[p] - hi);
    sum += scores[p];
  }
  for (size_t p = 0; p < n; ++p)
    scores[p] /= sum;
}

// Compute several independent positions per pass. No horizontal FP32 sums.
template <size_t Count>
static void score_tile(const float *q, const float *keys, size_t stride,
                       size_t width, float *scores) {
  float acc[Count] = {};
  for (size_t d = 0; d < width; ++d) {
#pragma unroll
    for (size_t j = 0; j < Count; ++j)
      acc[j] = fmaf(q[d], keys[j * stride + d], acc[j]);
  }
  memcpy(scores, acc, sizeof acc);
}

static void attention_scores(const AttentionJob &job, size_t g) {
  const auto &a = job.a;
  auto keys = a.keys + g * a.width;
  // Keep a small range of keys hot across all heads and both rows.
  for (size_t base = 0; base < a.visible(job.first + job.count - 1); base += 32)
    for (size_t r = 0; r < job.count; ++r) {
      size_t end = std::min(base + 32, a.visible(job.first + r));
      for (size_t h = g * a.group(); h < (g + 1) * a.group(); ++h) {
        auto q = a.q + (job.first + r) * a.query_stride + h * a.width;
        auto scores = a.scores + (r * a.heads + h) * a.positions();
        size_t p = base;
        if (job.path != Scalar)
          for (; p + 8 <= end; p += 8)
            score_tile<8>(q, keys + p * a.key_stride, a.key_stride, a.width,
                          scores + p);
        for (; p < end; ++p)
          score_tile<1>(q, keys + p * a.key_stride, a.key_stride, a.width,
                        scores + p);
      }
    }
}

// For wide groups transpose a bounded panel of queries, never the cache.
// Product tiles span independent positions and heads. Transpose only the
// small score tile back to position-contiguous rows for normalization.
static void wide_scores(const AttentionJob &job, size_t g) {
  const auto &a = job.a;
  float query[256 * 8], tile[64 * 8];
  for (size_t r = 0; r < job.count; ++r) {
    size_t n = a.visible(job.first + r);
    for (size_t h = g * a.group(); h < (g + 1) * a.group(); h += 8) {
      auto q = a.q + (job.first + r) * a.query_stride + h * a.width;
      for (size_t i = 0; i < 8; ++i)
        for (size_t j = 0; j < a.width; ++j)
          query[j * 8 + i] = q[i * a.width + j];
      for (size_t p = 0; p < n; p += 64) {
        size_t m = std::min(n - p, size_t(64));
        Product scores{a.keys + p * a.key_stride + g * a.width,
                       query,
                       nullptr,
                       tile,
                       m,
                       8,
                       a.width,
                       a.key_stride,
                       8,
                       8,
                       false};
        if (job.path == Matrix)
          matrix_product(scores);
        else
          vector_product(scores);
        for (size_t i = 0; i < 8; ++i)
          for (size_t j = 0; j < m; ++j)
            a.scores[(r * a.heads + h + i) * a.positions() + p + j] =
                tile[j * 8 + i];
      }
    }
  }
}

static void stream_values(const AttentionJob &job, size_t g) {
  const auto &a = job.a;
  size_t first = g * a.group(), last = first + a.group();
  for (size_t r = 0; r < job.count; ++r)
    memset(a.out + ((job.first + r) * a.heads + first) * a.width, 0,
           a.group() * a.width * sizeof(float));
  for (size_t p = 0; p < a.visible(job.first + job.count - 1); ++p) {
    auto v = a.values + p * a.value_stride + g * a.width;
    for (size_t r = 0; r < job.count; ++r) {
      if (p >= a.visible(job.first + r))
        continue;
      for (size_t h = first; h < last; ++h) {
        float weight = a.scores[(r * a.heads + h) * a.positions() + p];
        auto dst = a.out + ((job.first + r) * a.heads + h) * a.width;
        size_t d = 0;
        if (job.path == Vector)
          for (; d + 4 <= a.width; d += 4)
            vst1q_f32(dst + d, vfmaq_n_f32(vld1q_f32(dst + d), vld1q_f32(v + d),
                                           weight));
#pragma clang loop vectorize(disable)
        for (; d < a.width; ++d)
          dst[d] = fmaf(weight, v[d], dst[d]);
      }
    }
  }
}

// Transpose four key rows at a time into independent SIMD lanes and
// consume them immediately for every query in the tile.
template <size_t Count>
static void attention_vector_scores(const AttentionTile &t) {
  size_t j = 0;
  for (; j + 4 <= t.common; j += 4) {
    float32x4_t dot[Count] = {};
    for (size_t k = 0; k < t.width; k += 4) {
      auto src = t.keys + j * t.key_stride + k;
      auto a = vtrnq_f32(vld1q_f32(src), vld1q_f32(src + t.key_stride));
      auto b = vtrnq_f32(vld1q_f32(src + 2 * t.key_stride),
                         vld1q_f32(src + 3 * t.key_stride));
      auto x = vcombine_f32(vget_low_f32(a.val[0]), vget_low_f32(b.val[0]));
      auto y = vcombine_f32(vget_low_f32(a.val[1]), vget_low_f32(b.val[1]));
      auto z = vcombine_f32(vget_high_f32(a.val[0]), vget_high_f32(b.val[0]));
      auto w = vcombine_f32(vget_high_f32(a.val[1]), vget_high_f32(b.val[1]));
      for (size_t i = 0; i < Count; ++i) {
        auto q = vld1q_f32(t.query[i] + k);
        auto d = vfmaq_laneq_f32(dot[i], x, q, 0);
        d = vfmaq_laneq_f32(d, y, q, 1);
        d = vfmaq_laneq_f32(d, z, q, 2);
        dot[i] = vfmaq_laneq_f32(d, w, q, 3);
      }
    }
    for (size_t i = 0; i < t.count; ++i)
      vst1q_f32(t.scores[i] + j, dot[i]);
  }
  for (; j < t.common; ++j)
    for (size_t i = 0; i < t.count; ++i)
      score_tile<1>(t.query[i], t.keys + j * t.key_stride, t.key_stride,
                    t.width, t.scores[i] + j);
}
template <size_t Count, class V>
TF_WIDE_INLINE void attention_value_columns(const AttentionTile &t, size_t d) {
  constexpr size_t w = lanes_of<V>;
  V acc[Count][2] = {};
  for (size_t p = 0; p < t.common; ++p) {
    auto v = t.values + p * t.value_stride + d;
    V x, y;
    load_wide(x, v);
    load_wide(y, v + w);
    for (size_t i = 0; i < Count; ++i) {
      float weight = t.scores[i][p];
      add_scaled(acc[i][0], x, weight);
      add_scaled(acc[i][1], y, weight);
    }
  }
  for (size_t i = 0; i < t.count; ++i) {
    store_wide(t.out[i] + d, acc[i][0]);
    store_wide(t.out[i] + d + w, acc[i][1]);
  }
}
template <size_t Count>
static void attention_vector_values(const AttentionTile &t) {
  size_t d = 0;
#if TF_LANES > 4
  for (; d + 2 * TF_LANES <= t.width; d += 2 * TF_LANES)
    attention_value_columns<Count, Wide>(t, d);
#endif
  for (; d < t.width; d += 8)
    attention_value_columns<Count, float32x4_t>(t, d);
}

// Fixed register blocks keep the SIMD accumulators live across the
// reduction. Fill unused inputs with a valid row and only write live rows.
template <
    size_t Count,
    void (*Scores)(const AttentionTile &) = attention_vector_scores<Count>,
    void (*Values)(const AttentionTile &) = attention_vector_values<Count>>
static void attention_contract(AttentionTile &t, size_t group, float scale) {
  for (size_t i = t.count; i < Count; ++i) {
    t.query[i] = t.query[0];
    t.scores[i] = t.scores[0];
  }
  Scores(t);
  // The second causal query sees one extra key. Keep this term out of the
  // shared product, even when a future value is NaN or infinite.
  for (size_t i = group; i < t.count; ++i)
    score_tile<1>(t.query[i], t.keys + t.common * t.key_stride, t.key_stride,
                  t.width, t.scores[i] + t.common);
  for (size_t i = 0; i < t.count; ++i)
    normalize_scores(t.scores[i], t.common + (i >= group), scale, true);
  Values(t);
  for (size_t i = group; i < t.count; ++i) {
    auto v = t.values + t.common * t.value_stride;
    for (size_t j = 0; j < t.width; ++j)
      t.out[i][j] = fmaf(t.scores[i][t.common], v[j], t.out[i][j]);
  }
}

static bool attention_tile(const AttentionJob &job, size_t g) {
  const auto &a = job.a;
  size_t group = a.group(), first = g * group;
  AttentionTile t;
  t.count = job.count * group;
  if ((job.path != Matrix && job.path != Vector) || t.count > 16 ||
      (job.path == Vector && (t.count > 8 || a.width % 8)))
    return false;
  t.common = a.visible(job.first);
  t.width = a.width;
  t.keys = a.keys + g * a.width;
  t.values = a.values + g * a.width;
  t.key_stride = a.key_stride;
  t.value_stride = a.value_stride;
  for (size_t r = 0; r < job.count; ++r)
    for (size_t h = 0; h < group; ++h) {
      size_t i = r * group + h;
      t.query[i] =
          a.q + (job.first + r) * a.query_stride + (first + h) * a.width;
      t.scores[i] = a.scores + (r * a.heads + first + h) * a.positions();
      t.out[i] = a.out + ((job.first + r) * a.heads + first + h) * a.width;
    }
#if defined(__aarch64__)
  if (job.path == Matrix) {
    attention_contract<0, attention_matrix_scores, attention_matrix_values>(
        t, group, a.scale);
    return true;
  }
#endif
  if (t.count <= 2)
    attention_contract<2>(t, group, a.scale);
  else if (t.count <= 4)
    attention_contract<4>(t, group, a.scale);
  else
    attention_contract<8>(t, group, a.scale);
  return true;
}

static void attention_group(void *context, size_t g) {
  auto &job = *static_cast<AttentionJob *>(context);
  if (attention_tile(job, g))
    return;
  const auto &a = job.a;
  if (job.path != Scalar && a.group() % 8 == 0 && a.width <= 256)
    wide_scores(job, g);
  else
    attention_scores(job, g);
  bool dense = job.path == Matrix ||
               (job.path == Vector && a.group() % 4 == 0 && a.width % 8 == 0);
  for (size_t r = 0; r < job.count; ++r) {
    size_t n = a.visible(job.first + r);
    size_t first = g * a.group();
    auto scores = a.scores + (r * a.heads + first) * a.positions();
    for (size_t h = 0; h < a.group(); ++h)
      normalize_scores(scores + h * a.positions(), n, a.scale);
    if (dense) {
      auto out = a.out + ((job.first + r) * a.heads + first) * a.width;
      Product values{scores,
                     a.values + g * a.width,
                     nullptr,
                     out,
                     a.group(),
                     a.width,
                     n,
                     a.positions(),
                     a.value_stride,
                     a.width,
                     false};
      if (job.path == Matrix)
        matrix_product(values);
      else
        vector_product(values);
    }
  }
  if (!dense)
    stream_values(job, g);
}
