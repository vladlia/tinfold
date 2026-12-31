// FP32 attention arithmetic followed by two selected SwiGLU experts.
// Bound products, cache indices and Metal offsets before multiplying.
static bool moe_shape(size_t w, size_t h, size_t heads, size_t kv,
                      size_t capacity, size_t experts) {
  if (!block_shape(1, w, h, heads, kv, capacity) ||
      experts < 4 || experts > 32 || experts % 4 || h % 16 ||
      w * h > (1u << 26) / experts)
    return false;
  size_t dim = w / heads;
  return dim == 32 || dim == 48 || dim == 64 || dim == 128;
}

static bool moe_allowed(size_t w, size_t h, size_t k, size_t layers) {
  ensure_detected();
  if (forced) return forced == GPU;
  // Count active weights, not all experts. Amortize a synchronous
  // submission over the stack, and require enough work per layer.
  // Use FP32-equivalent work for both formats, including unpacking.
  size_t bytes = 4 * w * (2 * w + 2 * k + 6 * h);
  return auto_batch && (available & GPU) && bytes >= (1u << 20) &&
         layers >= ((64u << 20) + bytes - 1) / bytes;
}

// K and V expire at RoPE. Pack them side by side in the future
// attention output / hidden slot if it already has room for both.
// Otherwise reserve a separate V slot shared with route descriptors.
static size_t moe_separate_v(size_t w, size_t h, size_t k) {
  return 2*k <= std::max(w, 2*h) ? 0 : k;
}

static size_t moe_plan(const size_t *d) {
  size_t prompt = d[0], w = d[1], h = d[2], heads = d[3], kv = d[4];
  size_t capacity = d[5], layers = d[7], experts = d[8];
  if (!prompt || prompt > capacity || !layers ||
      !moe_shape(w, h, heads, kv, capacity, experts))
    return 0;
  size_t dim = w / heads, k = kv * dim;
  if (!moe_allowed(w,h,k,layers))
    return 0;
  std::lock_guard<std::mutex> lock(resident_lock);
  size_t room = (owned.limit - owned.used) / 4;
  size_t fixed = 2 * capacity * k;
  if (d[6] != 318) {
    // Pool accounting uses FP32 words. Expert widths are 16-aligned.
    size_t expert_rows = 3 * h * experts;
    size_t attention_rows = 2 * (w + k);
    if (d[6] == 332 || d[6] == 333) expert_rows /= 2;
    if (d[6] == 333 || d[6] == 334) attention_rows /= 2;
    fixed += w * (attention_rows + expert_rows + experts + 2);
  }
  if (layers > room / fixed)
    return 0;
  // The optional vocabulary head has an independent host fallback.
  size_t rows = std::min(prompt, (room - layers*fixed) / (w + dim));
  size_t stage = std::min<size_t>(staging.limit, 32u << 20) / 4;
  if (stage <= experts + 1) return 0;
  // Q + norm + residual, or two expert pairs + residual when tiled.
  size_t per = 3*w + std::max(w, 2*h) + std::max(moe_separate_v(w,h,k), 4+experts);
  // Ordered attention may need a short score matrix before the online
  // kernel is eligible. Reserve space for any such tail in the chunk.
  per += heads * std::min<size_t>(31, capacity);
  rows = std::min(rows, (stage - experts - 1) / per);
  return std::min({rows, size_t(4096), (1ul<<26) / heads / capacity});
}
