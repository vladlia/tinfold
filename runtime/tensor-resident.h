#include <mutex>
#ifdef TF_NO_RESIDENT
static std::mutex resident_lock;
#else
#include <unordered_map>

// Never pass native addresses through user-visible integers. Handles are
// process-local and not reused. Drop and synchronous dispatch are serialized.
struct Resident {
  size_t rows, cols;
  // The first successful retain freezes the allocation even when only one
  // owner remains. The resident lock protects both fields and all writes.
  size_t owners = 1;
  bool immutable = false;
  // A stack under construction is invisible to readers until the last
  // contiguous slice is initialized. Drop can still reclaim it on error.
  size_t pending_rows = 0;
  DeviceBuffer metal = nullptr;
  float *data = nullptr;
  // These continuation buffers passed their producing shader's finite
  // checks. A different consumer still needs the ordinary product guard.
  enum Range { Safe, Unsafe, Unknown, DeltaState, DeltaHistory, HybridKey, HybridValue } range = Safe;
  // For packed BF16, cols is the physical stride in 32-bit words.
  size_t bf_cols = 0;
  // True for [output panel][depth][16] projections only.
  // Expert stacks store all experts in each panel, in row order.
  bool panels16 = false;
  uint32_t min_input_bits = 71u << 23; // Conservative BF16 product guard.
  bool mapped = false, bf_cache = false;
  // These weights have Matrix handles for MoE. Ordinary FP32 matrix
  // operations must never see the underlying half-sized storage.
  bool routed_bf16 = false;
  bool bind() {
    if (mapped && !metal && ensure_device() && shared_memory()) {
      size_t offset = 0;
      metal = bind_pages(data, rows * cols, offset);
    }
    return metal != nullptr;
  }
  ~Resident() {
    owned.used -= rows * cols * sizeof(float);
    if (mapped)
      tf_tensor_pages_release(data);
    else if (!metal)
      free(data);
  }
  bool eligible(size_t *validation = nullptr) {
    if (!metal)
      return false;
    if (range != Safe && range != Unsafe) {
      if (validation)
        *validation += rows * cols * sizeof(float);
      range = stage(nullptr, data, cols, rows, cols) ? Safe : Unsafe;
    }
    return range == Safe;
  }
};
static std::mutex resident_lock;
static std::unordered_map<size_t, Resident> residents;
static size_t last_handle;
static Resident *find_resident(size_t key, bool cache = false, bool routed = false) {
  auto it = residents.find(key);
  if (it == residents.end()) return nullptr;
  auto &r = it->second;
  if (r.pending_rows || r.bf_cache != cache || (r.routed_bf16 && !routed))
    return nullptr;
  return &r;
}

static size_t retain_resident(size_t key) {
  auto r = find_resident(key, false, true);
  if (!r || r->owners == SIZE_MAX)
    return 0;
  ++r->owners;
  r->immutable = true;
  return key;
}

static size_t release_resident(size_t key) {
  // Unfinished uploads and compact caches must also be droppable.
  auto it = residents.find(key);
  if (it == residents.end())
    return 1;
  if (--it->second.owners == 0)
    residents.erase(it);
  return 0;
}

// Initialize or mark pending before releasing resident_lock.
static size_t allocate_resident(size_t rows, size_t cols) {
  if (!fits_matrix(rows, cols) || last_handle == SIZE_MAX)
    return 0;
  size_t count = rows * cols;
  if (count > (owned.limit - owned.used) / sizeof(float))
    return 0;
  size_t key = ++last_handle;
  Resident &r = residents[key];
  owned.add(count * sizeof(float));
  r.rows = rows;
  r.cols = cols;
  if (!count)
    return key;
  ensure_detected();
  bool use_metal = available & GPU;
  if (forced && forced != GPU)
    use_metal = false;
  // Reserve page-backed storage below the likely GPU crossover. With
  // matrix instructions even a 1024-square product stays on CPU. Actual
  // selection still uses all three dimensions and binds on demand.
  bool cpu_matrix = !forced && (available & Matrix) && count <= (1u << 20);
  if (use_metal && (count < (1u << 18) || cpu_matrix)) {
    r.data = (float *)tf_tensor_pages_alloc(count * sizeof(float));
    r.mapped = r.data != nullptr;
  } else if (use_metal && count <= 1 << 26 && ensure_device())
    r.metal = new_buffer(count * sizeof(float));
  if (!r.mapped)
    r.data = r.metal ? (float *)buffer_bytes(r.metal)
                     : (float *)malloc(count * sizeof(float));
  if (!r.data) {
    residents.erase(key);
    return 0;
  }
  return key;
}

static size_t create_resident(size_t rows, size_t cols, Slice src, bool upload) {
  if (!fits_matrix(rows, cols) || (upload && src.len != rows * cols))
    return 0;
  size_t key = allocate_resident(rows, cols);
  if (!key || !rows || !cols)
    return key;
  Resident &r = *find_resident(key);
  if (upload) {
    r.range = stage(r.data, src.data, cols, rows, cols) ? Resident::Safe
                                                        : Resident::Unsafe;
  } else
    memset(r.data, 0, rows * cols * sizeof(float));
  return key;
}

static size_t run_resident(const size_t *d) {
  Resident *a = find_resident(d[0]), *b = find_resident(d[1]),
           *c = find_resident(d[2]);
  bool fused = d[6] == 14;
  Resident *bias = fused ? find_resident(d[3]) : nullptr;
  if (!a || !b || !c || a->cols != b->rows || c->rows != a->rows ||
      c->cols != b->cols ||
      (fused && (!bias || bias->rows != 1 || bias->cols != c->cols)))
    return 1;
  if (c->immutable || c == a || c == b || c == bias)
    return 2;
  if (!c->rows || !c->cols)
    return 0;
  Product p = {a->data, b->data, bias ? bias->data : nullptr,
               c->data, c->rows, c->cols,
               a->cols, a->cols, b->cols,
               c->cols, fused};
  DeviceBuffer bound[4] = {};
  ensure_detected();
  if (select_backend(p, false) == GPU && c->bind() && a->bind() && b->bind() &&
      a->eligible() && b->eligible() &&
      (!bias || (bias->bind() && bias->eligible()))) {
    bound[0] = a->metal;
    bound[1] = b->metal;
    bound[2] = bias ? bias->metal : a->metal;
    bound[3] = c->metal;
  }
  if (!execute(p, false, 0, bound))
    return 4;
  c->range = Resident::Unknown;
  return 0;
}

static size_t resident_request(const size_t *d, Slice src, Slice dst) {
  TF_POOL {
    std::lock_guard<std::mutex> lock(resident_lock);
    switch (d[6]) {
    case 9:
    case 10:
    case 295:
    case 312:
      try {
        if (d[6] == 312) {
          // A pending projection stack reserves only its final format.
          if (!d[0] || !d[1] || d[1] % 4 || d[2] > 2) return 0;
          size_t key = allocate_resident(d[0], d[2] ? d[1] / 2 : d[1]);
          if (key) {
            auto r = find_resident(key);
            r->pending_rows = d[0];
            if (d[2]) {
              r->bf_cols = d[1];
              r->routed_bf16 = true;
              r->panels16 = d[2] == 2 && d[1] % 16 == 0;
              r->immutable = true;
            }
          }
          return key;
        }
        if (d[6] == 295) {
          if (!d[1] || d[1] % 2)
            return 0;
          size_t key = create_resident(d[0], d[1] / 2, src, false);
          if (key)
            find_resident(key)->bf_cache = true;
          return key;
        }
        return create_resident(d[0], d[1], src, d[6] == 9);
      } catch (const std::bad_alloc &) {
        return 0;
      }
    case 291: {
      auto r = find_resident(d[0]);
      if (!r)
        r = find_resident(d[0], true);
      if (!r || r->bf_cols || !r->cols || d[1] > r->rows)
        return 1;
      size_t cols = r->cols * (r->bf_cache ? 2 : 1);
      if (d[2] > dst.len || d[3] > dst.len - d[2] || d[3] % cols ||
          d[3] / cols > r->rows - d[1])
        return 1;
      if (r->bf_cache && d[3]) {
        auto src = (const uint16_t *)r->data + d[1] * cols;
        for (size_t i = 0; i < d[3]; ++i) {
          uint32_t bits = uint32_t(src[i]) << 16;
          memcpy(dst.data + d[2] + i, &bits, sizeof bits);
        }
      } else if (d[3])
        memcpy(dst.data + d[2], r->data + d[1] * r->cols, d[3] * sizeof(float));
      return 0;
    }
    case 11: {
      Resident *r = find_resident(d[0]);
      if (!r || dst.len != r->rows * r->cols)
        return 1;
      if (dst.len)
        memcpy(dst.data, r->data, dst.len * sizeof(float));
      return 0;
    }
    case write_rows_op: {
      auto r=find_resident(d[0]);
      if (!r || !r->cols || d[1]>r->rows || src.len%r->cols ||
          src.len/r->cols > r->rows-d[1]) return 1;
      if (r->immutable) return 2;
      if (src.len) {
        bool safe=stage(r->data+d[1]*r->cols,src.data,r->cols,src.len/r->cols,r->cols);
        if (!safe) r->range=Resident::Unsafe;
        else if (r->range!=Resident::Safe) r->range=Resident::Unknown;
      }
      return 0;
    }
    case 12:
      return release_resident(d[0]);
    case 316:
      return retain_resident(d[0]);
    default:
      return run_resident(d);
    }
  }
}
#endif
