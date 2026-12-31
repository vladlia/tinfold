// Products with packed right-hand panels, and the loads that widen them.
static inline float32x4_t widen_bf16(const uint8_t *src) {
  uint16x4_t words;
  memcpy(&words, src, sizeof words);
  return vreinterpretq_f32_u32(vshll_n_u16(words, 16));
}

static inline float32x4_t unpack8(uint16x4_t b) {
  uint16x4_t mag = vand_u16(b, vdup_n_u16(127));
  uint16x4_t code = vbsl_u16(vceq_u16(mag, vdup_n_u16(127)), vdup_n_u16(0x7e00),
                             vshl_n_u16(mag, 7));
  auto bits = vorr_u16(code, vshl_n_u16(vand_u16(b, vdup_n_u16(128)), 8));
  return vmulq_n_f32(vcvt_f32_f16(vreinterpret_f16_u16(bits)), 256);
}
static inline float32x4_t unpack(const uint8_t *p, size_t width) {
  if (width == 16) {
    float32x4_t x;
    memcpy(&x, p, 16);
    return x;
  }
  if (width == 8) {
    float16x4_t h;
    memcpy(&h, p, 8);
    return vcvt_f32_f16(h);
  }
  if (width == 4) {
    uint32_t word;
    memcpy(&word, p, 4);
    return unpack8(
        vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(word)))));
  }
  uint16_t word;
  memcpy(&word, p, 2);
  int16x4_t shift = {0, -4, -8, -12};
  auto b = vshl_u16(vdup_n_u16(word), shift);
  auto bits = vorr_u16(vshl_n_u16(vand_u16(b, vdup_n_u16(8)), 12),
                       vshl_n_u16(vand_u16(b, vdup_n_u16(7)), 9));
  return vmulq_n_f32(vcvt_f32_f16(vreinterpret_f16_u16(bits)), 16384);
}

static inline float32x4_t load_group(const uint8_t *src, size_t width, bool bf16) {
  return bf16 ? widen_bf16(src) : unpack(src, width);
}

// Loads consecutive groups of FP32, or of 16-bit values when `Width` is 8.
template <size_t Width, class V>
TF_WIDE_INLINE void load_groups(V &out, const uint8_t *src, bool bf16) {
#if TF_LANES == 4
  out = load_group(src, Width, Width == 8 && bf16);
#else
  if constexpr (Width == 16) {
    memcpy(&out, src, sizeof out);
  } else {
    typedef uint16_t Words __attribute__((ext_vector_type(lanes_of<V>)));
    typedef uint32_t Bits __attribute__((ext_vector_type(lanes_of<V>)));
    typedef _Float16 Halves __attribute__((ext_vector_type(lanes_of<V>)));
    if (bf16) {
      Words words;
      memcpy(&words, src, sizeof words);
      Bits bits = __builtin_convertvector(words, Bits) << Bits(16u);
      memcpy(&out, &bits, sizeof out);
    } else {
      Halves halves;
      memcpy(&halves, src, sizeof halves);
      out = __builtin_convertvector(halves, V);
    }
  }
#endif
}

static void scalar_stream(Product p, Panel b) {
  for (size_t i = 0; i < p.m; i++) {
    auto out = p.c + i * p.sc;
    memset(out, 0, p.n * sizeof(float));
    for (size_t k = 0; k < p.k; k++)
      for (size_t g = 0; g < b.groups(); g++) {
        auto y = load_group(b.block(k, g), b.width, b.bf16);
#pragma clang loop vectorize(disable)
        for (size_t h = 0; h < 4 && g * 4 + h < p.n; h++) {
          auto j = g * 4 + h;
          out[j] = fmaf(p.a[i * p.sa + k], y[h], out[j]);
        }
      }
    for (size_t j = 0; j < p.n; j++)
      out[j] = finish_cell(p, out[j], j);
  }
}

// Decode each right-hand group once for up to four output rows. One pass covers
// sixteen columns, and columns past the last group stay zero.
static void panel_vectors(Product p, Panel b) {
  constexpr size_t vectors = 16 / TF_LANES;
  for (size_t i = 0; i < p.m; i += 4)
    for (size_t g = 0; g < b.groups(); g += 4) {
      Wide acc[4][vectors] = {};
      size_t groups = std::min(b.groups() - g, size_t(4));
      size_t live = (4 * groups + TF_LANES - 1) / TF_LANES;
      for (size_t k = 0; k < p.k; k++) {
        float32x4_t row[4] = {};
        for (size_t h = 0; h < groups; h++)
          row[h] = load_group(b.block(k, g + h), b.width, b.bf16);
        for (size_t h = 0; h < live; h++) {
          Wide y;
          memcpy(&y, reinterpret_cast<const float *>(row) + h * TF_LANES, sizeof y);
          for (size_t r = 0; r < 4 && i + r < p.m; r++)
            add_scaled(acc[r][h], y, p.a[(i + r) * p.sa + k]);
        }
      }
      for (size_t r = 0; r < 4 && i + r < p.m; r++) {
        float out[16];
        memcpy(out, acc[r], sizeof out);
        for (size_t l = 0; l < 4 * groups && 4 * g + l < p.n; l++)
          p.c[(i + r) * p.sc + 4 * g + l] = finish_cell(p, out[l], 4 * g + l);
      }
    }
}

// Stream a single FP8 RHS row at a time, keeping the output in L1.
static void panel_row8(Product p, Panel b) {
  memset(p.c, 0, p.n * sizeof(float));
  for (size_t k = 0; k < p.k; k++) {
    const uint8_t *src = b.block(k, 0);
    size_t j = 0;
    for (; j + 16 <= p.n; j += 16) {
      auto bytes = vld1q_u8(src + j);
      auto lo = vmovl_u8(vget_low_u8(bytes)), hi = vmovl_high_u8(bytes);
      float32x4_t y[] = {unpack8(vget_low_u16(lo)), unpack8(vget_high_u16(lo)),
                         unpack8(vget_low_u16(hi)), unpack8(vget_high_u16(hi))};
      for (int h = 0; h < 4; h++) {
        float *out = p.c + j + h * 4;
        vst1q_f32(out, vfmaq_n_f32(vld1q_f32(out), y[h], p.a[k]));
      }
    }
    for (; j < p.n; j += 4) {
      auto v = unpack(src + j, 4);
      for (int h = 0; h < 4 && j + h < p.n; h++)
        p.c[j + h] = fmaf(p.a[k], v[h], p.c[j + h]);
    }
  }
  if (p.bias || p.relu)
    for (size_t j = 0; j < p.n; j++)
      p.c[j] = finish_cell(p, p.c[j], j);
}

// Keep independent scalar accumulators busy without striding down columns.
static void panel_scalar(Product p) {
  for (size_t i = 0; i < p.m; i++) {
    float *out = p.c + i * p.sc;
    memset(out, 0, p.n * sizeof(float));
    for (size_t k = 0; k < p.k; k++) {
      float x = p.a[i * p.sa + k];
#pragma clang loop vectorize(disable)
      for (size_t j = 0; j < p.n; j++)
        out[j] = fmaf(x, p.b[k * p.sb + j], out[j]);
    }
    if (p.bias || p.relu)
      for (size_t j = 0; j < p.n; j++)
        out[j] = finish_cell(p, out[j], j);
  }
}
