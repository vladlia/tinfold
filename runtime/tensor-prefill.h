static bool block_shape(size_t m, size_t w, size_t h, size_t heads, size_t kv,
                        size_t capacity) {
  constexpr size_t limit = 1u << 26;
  return m && w && h && heads && kv && heads % kv == 0 && w % heads == 0 &&
         (w / heads) % 2 == 0 && m <= capacity && w <= limit / w &&
         h <= limit / w && m <= limit / h && m <= limit / w &&
         capacity <= limit / (w / heads * kv) && capacity <= limit / heads / m;
}

// Only credit future single-token rows when they could stay resident.
// Bound serial dispatch overhead per layer and across the submission.
static bool dense_step_work(size_t weights, size_t layers) {
  size_t bytes = weights * sizeof(uint16_t);
  return bytes >= (1u << 20) && layers >= ((128u << 20) + bytes - 1) / bytes;
}

// Compact prefill and single-row projections share the same depth
// alignment and attention widths. Only prefill needs full row tiles.
static bool block_vector_shape(size_t dim, size_t h) {
  return h % 32 == 0 && (dim == 32 || dim == 64 || dim == 128);
}

static bool plan_blocks(size_t m, size_t w, size_t h, size_t heads, size_t kv,
                        size_t capacity, size_t layers = 1, size_t prompt = 0,
                        bool prepared = false) {
  ensure_detected();
  if (!block_shape(m, w, h, heads, kv, capacity))
    return false;
  if (forced)
    return forced == GPU;
  if (!auto_batch || !(available & GPU))
    return false;
  size_t weights = w * (2 * w + 2 * (w / heads * kv) + 3 * h);
  double projections = double(m) * weights;
  // Retain the standalone product crossover for large individual blocks.
  size_t rows = prompt ? prompt : capacity;
  if (gpu_work(projections, available & ~Matrix) &&
      gpu_work(projections * (rows / m), available))
    return true;
  // Multiple layers share one submission. For a stack large enough to
  // sustain resident decode, use reserved continuation rows to amortize
  // cold preparation. An already resident stack pays no upload cost.
  if (layers <= 1 || !block_vector_shape(w / heads, h) ||
      !dense_step_work(weights, layers))
    return false;
  return prepared || gpu_work(double(weights) * layers * capacity, available);
}

// Estimate a fast stack before allocating snapshots. block_shape(1,...)
// bounds every individual product, including the two capacity-sized caches.
static size_t prefill_layer_bytes(size_t w, size_t h, size_t k, size_t capacity, bool compact) {
  auto padded = [](size_t n) { return (n + 3) & ~size_t(3); };
  size_t weights = w * (2 * padded(w) + 2 * padded(k) + 2 * padded(h)) +
                   h * padded(w);
  return weights * sizeof(uint16_t) + 2 * w * sizeof(float) +
         2 * capacity * k * (compact ? 2 : 4);
}

// Keep temporary storage bounded even with an unlimited staging pool.
// A smaller configured budget takes precedence. Retained staging buffers
// are reusable, while existing resident allocations remain live.
static size_t prefill_limit(size_t w, size_t h, size_t heads, size_t kv,
                            size_t capacity, size_t layers, size_t prompt,
                            bool compact, bool shared) {
  size_t dim = w / heads, k = dim * kv;
  // Shared projections and gains are already charged to owned.used.
  size_t layer = shared ? 2 * capacity * k * (compact ? 2 : 4) : prefill_layer_bytes(w, h, k, capacity, compact);
  size_t room = owned.limit - owned.used;
  if (layers > room / layer)
    return 0;
  // X plus the two half-width rotary tables.
  size_t resident_rows = (room - layers * layer) / (sizeof(float) * (w + dim));
  size_t words = 2 * std::max(w, h) + std::max(h, k) + 2 * w;
  if (compact)
    words = w + (words - w) / 2;
  // Short first chunks and unsupported widths need ordered scores.
  if (dim != 32 && dim != 64 && dim != 128)
    words += heads * capacity;
  else if (prompt < 32)
    words += heads * prompt;
  size_t bytes = std::min<size_t>(staging.limit, 32u << 20);
  if (bytes <= sizeof(float))
    return 0;
  size_t stage_rows = (bytes / sizeof(float) - 1) / words;
  return std::min({resident_rows, stage_rows, (1ul << 26) / heads / capacity,
                   (1ul << 26) / std::max(w, h)});
}

// Bound the working set in power-of-two steps, then distribute the full
// projection tiles evenly. Avoid a separate tail for short prompts.
static size_t prefill_chunk(size_t prompt, size_t limit) {
  if (prompt <= limit && prompt <= 256)
    return prompt;
  constexpr size_t tile = 32;
  if (limit < tile)
    return 0;
  size_t cap = tile;
  while (cap <= limit / 2)
    cap *= 2;
  size_t tiles = prompt / tile;
  size_t chunks = (tiles + cap / tile - 1) / (cap / tile);
  return tiles / chunks * tile;
}

static size_t prefill_rows(const size_t *d) {
  size_t prompt = d[0], w = d[1], h = d[2], heads = d[3], kv = d[4];
  size_t capacity = d[5], layers = d[7];
  if (!prompt || !layers || prompt > capacity ||
      !block_shape(1, w, h, heads, kv, capacity))
    return 0;
  std::lock_guard<std::mutex> lock(resident_lock);
  bool compact = d[8] != 0;
  if (compact && !block_vector_shape(w / heads, h))
    return 0;
  bool shared = d[6] == 317;
  size_t limit = prefill_limit(w, h, heads, kv, capacity, layers, prompt, compact, shared);
  size_t rows = prefill_chunk(prompt, limit);
  if (compact && rows < 32)
    return 0;
  return plan_blocks(rows, w, h, heads, kv, capacity, layers, prompt, shared)
             ? rows : 0;
}
