#include "tensor-decode.h"
#if TF_METAL
#include "tensor-metal-panels.h"
#else
static bool panels_ready() { return false; }
static bool metal_panels(Product, Panel, Panel) { return false; }
#endif
#ifndef TF_NO_PANELS
#include "tensor-sme-panels.h"
#include "tensor-window.h"
#include "tensor-projection.h"

static bool panel_fits(Slice s, size_t width, size_t extent, size_t k) {
  if (width != 2 && width != 4 && width != 8 && width != 16)
    return false;
  size_t groups = extent / 4 + (extent % 4 != 0);
  return groups && k <= SIZE_MAX / groups && groups * k == s.len &&
         s.len <= SIZE_MAX / width;
}
static bool panel_alias(Slice dst, size_t count, Panel a) {
  uintptr_t x = (uintptr_t)dst.data, y = (uintptr_t)a.base;
  return x <= y ? y - x < count * 4 : x - y < a.bytes;
}
static void decode_side(Product &p, Panel &side, int index) {
  if (!side.width)
    return;
  auto x = decoded[index].get(side, !index);
  if (index) {
    p.b = x;
    p.sb = p.n;
  } else {
    p.a = x;
    p.sa = p.k;
  }
  side.width = 0;
}
struct MatrixRows {
  Product product;
  size_t count;
};
static void matrix_rows(void *context, size_t index) {
  auto &job = *static_cast<const MatrixRows *>(context);
  auto p = job.product;
  size_t start = p.m * index / job.count;
  p.m = p.m * (index + 1) / job.count - start;
  p.a += start * p.sa;
  p.c += start * p.sc;
  matrix_product(p);
}

static void matrix_projection(Product p) {
  const size_t cores = cpu_cores();
  size_t limit = projection_workers ? std::min(cores, projection_workers) : cores;
  // Keep several rows together and amortize scheduling over at least
  // four million MACs per worker. Bound the count before conversion.
  double grains = double(p.m) * p.n * p.k / (4 * 1024 * 1024);
  size_t jobs = size_t(std::min(grains, double(std::min(limit, p.m / 32))));
  if (jobs < 2)
    return matrix_product(p);
  MatrixRows work{p, jobs};
  parallel_for(jobs, &work, matrix_rows);
}

static bool run_panels(Product p, Panel a, Panel b, bool scalar, bool grouped) {
  ensure_detected();
  Backend backend = select_backend(p, scalar);
  // Short routed buckets stream different panels on consecutive calls.
  // Keep large projections on their existing column-parallel schedule.
  if (grouped && !forced && !scalar && (available & Matrix) && !a.width &&
      b.width == 16 && p.m < 16 && p.n >= 256 && p.k >= 256 &&
      p.n * p.k <= (1u << 20) && (p.m > 1 || p.n * p.k >= (1u << 18)))
    backend = Matrix;
  // The FP32 selector needs four rows. The packed vector kernel needs one.
  if (!forced && !scalar && backend == Scalar && (available & Vector) &&
      p.n >= 4 && b.width)
    backend = Vector;
  if (!backend)
    return false;
  if (backend == GPU && (available & Vector) &&
      double(p.m) * p.n * p.k < 1073741824.0 && !forced && !panels_ready())
    backend = choose(p, available & ~GPU);
  if (backend == GPU) {
    bool ok;
    TF_POOL {
      pthread_mutex_lock(&gpu_lock);
      ok = metal_panels(p, a, b);
      pthread_mutex_unlock(&gpu_lock);
    }
    if (ok) {
      report_kernel(GPU, "packed-metal");
      return true;
    }
    if (forced)
      return false;
    backend = choose(p, available & ~GPU);
  }
  // BF16 shares the physical half width. Never put it in the FP16
  // snapshot cache or route it through an IEEE half conversion.
  if (b.bf16 && backend == Scalar) {
    scalar_stream(p, b);
    report_kernel(Scalar, "bf16");
    return true;
  }
  // FP32 right panels are already depth-major with four-column padding.
  // Borrow them for this product. Expanding via Decoded would copy both
  // the source bytes and an identical FP32 matrix for each new expert.
  if (backend == Matrix && !a.width && b.width == 16 && wide_matrix(p)) {
    p.b = reinterpret_cast<const float *>(b.base);
    p.sb = b.groups() * 4;
    matrix_projection(p);
    report_kernel(Matrix, "fp32-sme2-wide");
    return true;
  }
  // Bound persistent decoded storage. Larger panels can still run directly.
  const bool cacheable = fits_cache(a, b);
  if (!b.bf16 && !cacheable && !a.width && b.width && window_product(p, b, backend)) {
    report_kernel(backend, "window");
    return true;
  }
  if (!cacheable && !a.width && b.width && backend == Scalar) {
    scalar_stream(p, b);
    report_kernel(Scalar, "stream-scalar");
    return true;
  }
  // Reuse wide FP32 tiles when the cost of expansion is amortized
  // across many rows. Small products stream straight from packed storage.
  bool expand = !b.bf16 && cacheable && p.m >= 128 && p.n >= 64 && p.k >= 64;
  if (backend == Matrix && b.bf16 && wide_matrix(p)) {
    p.b = (const float *)b.base;
    p.sb = (p.n + 3) / 4 * 4;
    matrix_product_bf16(p);
    report_kernel(Matrix, "bf16-sme2-wide");
    return true;
  }
  if (backend == Matrix && !expand) {
    if ((a.width == 2 || b.width == 2) && !cacheable)
      return false;
    if (a.width == 2 || b.width == 2)
      make_room(a, b);
    if (a.width == 2)
      decode_side(p, a, 0);
    if (b.width == 2)
      decode_side(p, b, 1);
    if (a.width || b.width) {
      panel_matrix(p, a, b);
      report_kernel(Matrix, "packed-sme2");
      return true;
    }
    // Decoding clears the panel widths. Keep these entries live through
    // execution instead of reclassifying them as unneeded ordinary views.
    matrix_product(p);
    report_kernel(Matrix, "decoded");
    return true;
  }
  if (backend == Vector && b.width && (b.bf16 || p.m < 16 || !cacheable) && !a.width) {
    if (short_projection(p, b)) {
      project_short(p, b);
      report_kernel(Vector, "projection");
      return true;
    }
    if (p.m == 1 && b.width == 4 && p.n <= 4096)
      panel_row8(p, b);
    else
      panel_vectors(p, b);
    report_kernel(Vector, "packed-vector");
    return true;
  }
  if (!cacheable)
    return false;
  make_room(a, b);
  decode_side(p, a, 0);
  decode_side(p, b, 1);
  if (backend == Matrix)
    matrix_product(p);
  else if (backend == Vector)
    vector_product(p);
  else
    panel_scalar(p);
  report_kernel(backend, "decoded");
  return true;
}

#ifndef TF_NO_RESIDENT
// Cooperative projections mask partial row tiles beyond m.
// Column and depth dimensions still require complete tiles.
static bool cooperative_shape(size_t m, size_t n, size_t k, bool) {
  return m && n && n % 64 == 0 && k % 32 == 0;
}

// A new snapshot also serves later GEMV calls. Scattered reads of a
// linear snapshot cost more there than the smaller strict grids save
// during prefill. Retain the existing 128 square tiles of output work
// (256 half tiles) for strict uploads. Relaxed products amortize the
// layout change sooner. Existing linear snapshots can use either mode.
static bool cooperative_layout(size_t m, size_t n, size_t k, bool compact) {
  if (!cooperative_shape(m, n, k, compact))
    return false;
  ensure_detected();
  constexpr size_t strict_tiles = 256;
  size_t row_tiles = (m + 31) / 32;
  // A narrow KV projection can join a square query projection with
  // the same input. Keep its linear layout only for long grids where
  // the query would itself qualify for a strict cooperative snapshot.
  bool companion = n < k && k % 64 == 0 && m >= k &&
                   row_tiles > (strict_tiles - 1) / (k / 64);
  return compact || relaxed_products || companion ||
         row_tiles > (strict_tiles - 1) / (n / 64);
}

// Iterate the final allocation in order. A panel spans all depth
// rows, including consecutive experts. No temporary transpose.
template<class Copy>
static void snapshot_rows(Resident &r, size_t start, size_t rows, Copy copy) {
  auto dst = reinterpret_cast<uint16_t *>(r.data);
  size_t stride = r.cols * 2;
  if (!r.panels16) {
    copy(dst + start * stride, 0, rows * stride);
    return;
  }
  for (size_t col = 0; col < stride; col += 16) {
    auto panel = dst + col * r.rows + start * 16;
    for (size_t i = 0; i < rows; ++i)
      copy(panel + i * 16, i * stride + col, 16);
  }
}

// Round ties to even while validating the original FP32 source.
// Routed matrices never participate in the dense SwiGLU input guard.
static bool narrow_snapshot(Resident &r, Slice y, size_t start) {
  unsigned invalid = 0;
  snapshot_rows(r, start, y.len * 4 / r.bf_cols,
                [&](uint16_t *dst, size_t src, size_t count) {
    for (size_t i = 0; i < count; ++i) {
      uint32_t bits;
      memcpy(&bits, y.data + src + i, sizeof bits);
      unsigned mag = bits & 0x7fffffff;
      invalid |= (mag && mag < (87u << 23)) || mag > (172u << 23);
      dst[i] = (bits + 0x7fffu + ((bits >> 16) & 1u)) >> 16;
    }
  });
  return !invalid;
}

// Snapshot once, including the padding. The source may immediately be
// dropped or mutated. The exact eligibility guard is the one used by stage.
static size_t upload_bf16(Slice y, size_t depth, size_t cols, size_t rows, bool compact) {
  if (!panel_fits(y, 8, cols, depth) || !depth)
    return 0;
  TF_POOL {
    std::lock_guard<std::mutex> lock(resident_lock);
    try {
      size_t key = allocate_resident(depth, (y.len / depth) * 2);
      if (!key)
        return 0;
      auto r = find_resident(key);
      r->bf_cols = cols;
      r->panels16 = rows && cols % 16 == 0 && cols > 16 &&
                    !cooperative_layout(rows, cols, depth, compact);
      auto words = reinterpret_cast<const uint16_t *>(y.data);
      unsigned invalid = 0, smallest = 127u << 7;
      snapshot_rows(*r, 0, depth, [&](uint16_t *dst, size_t src, size_t count) {
        for (size_t i = 0; i < count; ++i) {
          dst[i] = words[src + i];
          unsigned bits = dst[i] & 0x7fff;
          smallest = std::min(smallest, bits ? bits : 127u << 7);
          invalid |= (bits && bits < (87u << 7)) || bits > (172u << 7);
        }
      });
      // With unbiased exponents a and b, an FP32 × BF16 product is
      // a multiple of 2^(a+b-23-7). Keep that grid at least 2^-126.
      // In biased exponents this means A+B >= 158.
      r->min_input_bits = (158u - (smallest >> 7)) << 23;
      r->range = invalid ? Resident::Unsafe : Resident::Safe;
      return key;
    } catch (const std::bad_alloc &) {
      return 0;
    }
  }
}
#endif

extern "C" size_t tf_tensor_panels(const void *inputs, const void *out,
                                   const void *plan, const void *lhs,
                                   const void *rhs, size_t widths) {
  Slice args[3], dst, x, y;
  size_t d[10];
  memcpy(args, inputs, sizeof args);
  memcpy(&dst, out, sizeof dst);
  memcpy(&x, lhs, sizeof x);
  memcpy(&y, rhs, sizeof y);
  memcpy(d, plan, sizeof d);
  size_t m = d[0], n = d[1], k = d[2], aw = widths >> 8, bw = widths & 255;
#ifndef TF_NO_RESIDENT
  if (d[6] == 311) {
    std::lock_guard<std::mutex> lock(resident_lock);
    auto it = residents.find(k);
    if (it == residents.end()) return 1;
    auto r = &it->second;
    if (aw || bw != 16 || !m || !n || n % 4 || !panel_fits(y, 16, n, m) ||
        (r->bf_cols ? r->bf_cols : r->cols) != n ||
        d[3] != r->rows - r->pending_rows || m > r->pending_rows)
      return 1;
    bool safe = r->bf_cols ? narrow_snapshot(*r, y, d[3])
                           : stage(r->data + d[3] * n, y.data, n, m, n);
    if (safe) r->pending_rows -= m;
    return safe ? 0 : 4;
  }
  if (d[6] == 286)
    return !aw && bw == 8 ? upload_bf16(y, m, n, k, d[3]) : 0;
#endif
  // Word 9 matches std/tensor/packed.
  constexpr size_t bf16_flag = 1, group_flag = 2, row_shift = 2;
  size_t row = d[9] >> row_shift;
  if (row) {
    if (!d[5] || row > dst.len / d[5])
      return 1;
    dst.data += row * d[5];
    dst.len -= row * d[5];
  }
  if (!m || !n || !k || d[6] > 3 || !fits_matrix(m, k) || !fits_matrix(k, n) ||
      !fits_matrix(m, n) || !fits(dst, m, n, d[5]) ||
      (d[6] & 1 && args[2].len < n) ||
      (aw ? !panel_fits(x, aw, m, k) : !fits(x, m, k, d[3])) ||
      (bw ? !panel_fits(y, bw, n, k) : !fits(y, k, n, d[4])))
    return 1;
  Panel a = {(const uint8_t *)x.data, aw ? x.len * aw : 0, aw, m, k};
  Panel b = {(const uint8_t *)y.data, bw ? y.len * bw : 0, bw, n, k};
  if (d[9] & bf16_flag) {
    if (bw != 8 || aw)
      return 3;
    b.bf16 = true;
  }
  size_t span = (m - 1) * d[5] + n;
  if ((aw ? panel_alias(dst, span, a)
          : overlap(dst, span, x, (m - 1) * d[3] + k)) ||
      (bw ? panel_alias(dst, span, b)
          : overlap(dst, span, y, (k - 1) * d[4] + n)) ||
      (d[6] & 1 && overlap(dst, span, args[2], n)))
    return 2;
  Product p = {x.data,
               y.data,
               d[6] & 1 ? args[2].data : nullptr,
               dst.data,
               m,
               n,
               k,
               d[3],
               d[4],
               d[5],
               bool(d[6] & 2),
               d[8]};
  try {
    if (run_panels(p, a, b, d[7] == 1, d[9] & group_flag))
      return 0;
  } catch (const std::bad_alloc &) {
  }
  if (forced) {
    unavailable();
    return 4;
  }
  return 3;
}
#endif
