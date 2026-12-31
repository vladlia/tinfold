// Row-segmented affine 4-bit and 8-bit QuantMatrix runtime (CPU + Metal).
// Opcodes 350..355:
//   350: quant_create (out_rows, in_cols, bits, group_size, scale_dtype, max_seg_bytes) -> handle
//   351: quant_write_rows (handle, kind:0=w/1=s/2=b, row_start, row_count; s[0]=raw bytes) -> 0/err
//   352: quant_lifecycle (handle, op:0=retain/1=release) -> handle or 0/err
//   353: quant_embed (handle, count; s[0]=ids as u64 words; dst=f32[count*in_cols]) -> 0/err
//   354: quant_project (handle, m, force_mode:0=auto/1=cpu/2=metal; s[0]=f32[m*in_cols]; dst=f32[m*out_rows]) -> 0/err
//   355: quant_device_limits (dst=u64[3] as f32[6]: maxBufferLength, recommendedWorkingSet, unified) -> 0
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "tensor-disk.h"
#include "tensor-environment.h"

// Rows are read in no particular order. Linux treats this as a hint.
static bool disable_readahead(int fd) {
#if defined(__APPLE__)
  return fcntl(fd, F_RDAHEAD, 0) >= 0;
#else
  (void)posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
  return true;
#endif
}

// The catalog owns this descriptor until all resident reads finish. Disk
// matrices duplicate only the descriptors they need beyond catalog lifetime.
static size_t open_shard(const size_t d[10], const Slice s[3]) {
  if (!d[0] || d[0] > s[0].len * 4 || !d[1] || d[1] > s[1].len * 4) return 0;
  std::string dir((const char *)s[0].data, d[0]), name((const char *)s[1].data, d[1]);
  if (dir.find('\0') != dir.npos || name.find('\0') != name.npos ||
      name.find_first_of("/\\") != name.npos || name == "." || name == "..") return 0;
  int root = open(dir.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY);
  if (root < 0) return 0;
  int fd = openat(root, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  close(root);
  if (fd < 0) return 0;
  struct stat st;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 8 ||
      !disable_readahead(fd)) {
    close(fd);
    return 0;
  }
  return size_t(fd) + 1;
}

enum class WeightLayout : uint8_t {
  Raw = 0,
  RearrangedK = 1,
  SoaQ8_32 = 2,
};

static inline bool accel_mpp_enabled() {
  const char *v = getenv("TINFOLD_ACCEL_MPP");
  if (!v || !*v) return true;
  return v[0] != '0';
}

struct QuantSegment {
  size_t file_delta = 0;
  std::shared_ptr<void> mapped;
  bool rearranged = false;
  bool cache_failed = false;
  WeightLayout layout = WeightLayout::Raw;
  uint64_t src_dev = 0, src_ino = 0, src_size = 0;
  long src_mtime = 0;
  long src_mtime_nsec = 0;
  size_t src_off = 0;
  size_t row_start = 0;
  size_t rows = 0;
  size_t bytes = 0;
  size_t scales_off = 0;
  size_t biases_off = 0;
  DeviceBuffer metal = nullptr;
  uint8_t *host = nullptr;

  uint8_t *ptr() const { if (mapped) return (uint8_t *)mapped.get() + file_delta; return metal ? (uint8_t *)buffer_bytes(metal) + file_delta : host; }
};

struct QuantMatrix {
  std::shared_ptr<DiskRowTable> disk;
  uint32_t gg_type = 0; // 0 denotes affine planes.
  size_t out_rows = 0;
  size_t in_cols = 0;
  size_t bits = 4;
  size_t group_size = 64;
  size_t scale_dtype = 0; // 0 = BF16, 1 = F16, 2 = F32
  size_t w_row_bytes = 0;
  size_t m_row_bytes = 0;
  size_t total_alloc_bytes = 0;
  size_t written_w = 0, written_s = 0, written_b = 0;
  size_t owners = 1;
  bool ready = false;
  std::vector<QuantSegment> segs;

  ~QuantMatrix() {
    owned.used -= total_alloc_bytes;
    for (auto &s : segs) {
      if (!s.metal && s.host)
        free(s.host);
    }
  }
};

static std::unordered_map<size_t, QuantMatrix> quant_matrices;
static inline bool owned_can_add(size_t n) {
  return owned.limit == 0 || (owned.used <= owned.limit && n <= owned.limit - owned.used);
}

static inline size_t q_align64(size_t n) { return (n + 63u) & ~size_t(63u); }

#include "gguf-matrix.h"
static size_t quant_create(const size_t d[10], const Slice input[3]) {
  size_t out_rows = d[0], in_cols = d[1], bits = d[2], gs = d[3], dtype = d[4], cap_arg = d[5];
  if (out_rows == 0 || in_cols == 0) return 0;
  if (bits != 4 && bits != 8) return 0;
  if (gs != 32 && gs != 64 && gs != 128) return 0;
  if (dtype > 2) return 0;
  size_t pack = 32 / bits;
  if (in_cols % gs != 0 || in_cols % pack != 0) return 0;
  size_t w_words = in_cols / pack;
  size_t groups = in_cols / gs;
  size_t m_elem = (dtype == 2) ? 4 : 2;
  if (w_words > SIZE_MAX / 4 || groups > SIZE_MAX / m_elem) return 0;
  size_t w_row_b = w_words * 4;
  size_t m_row_b = groups * m_elem;
  size_t per_row_est = w_row_b + 2 * m_row_b;
  if (per_row_est == 0) return 0;

  if (out_rows > SIZE_MAX / per_row_est || in_cols > SIZE_MAX / (256 * sizeof(float))) return 0;
  if (d[6] == 373) {
    size_t parts[12];
    if (input[0].len < 24) return 0;
    memcpy(parts, input[0].data, sizeof parts);
    auto table = std::make_shared<DiskRowTable>();
    table->out_rows = out_rows;
    table->in_cols = in_cols;
    table->bits = bits;
    table->group_size = gs;
    table->scale_dtype = dtype;
    if (!table->w.bind(*table->pool, parts, out_rows, w_row_b) ||
        !table->s.bind(*table->pool, parts + 4, out_rows, m_row_b) ||
        !table->b.bind(*table->pool, parts + 8, out_rows, m_row_b)) return 0;
    std::lock_guard<std::mutex> lock(resident_lock);
    if (last_handle == SIZE_MAX) return 0;
    auto &qm = quant_matrices[++last_handle];
    qm.disk = table;
    qm.out_rows = out_rows;
    qm.in_cols = in_cols;
    qm.ready = true;
    return last_handle;
  }

  bool use_metal = false;
  size_t dev_max_buf = 256ull * 1024 * 1024;
  pthread_mutex_lock(&gpu_lock);
  if (ensure_device()) {
    use_metal = true;
    dev_max_buf = max_buffer_bytes();
  }
  pthread_mutex_unlock(&gpu_lock);

  size_t seg_cap = dev_max_buf;
  if (cap_arg > 0 && cap_arg < seg_cap) seg_cap = cap_arg;
  if (seg_cap < q_align64(w_row_b) + 2 * q_align64(m_row_b)) return 0;

  size_t max_rows_per_seg = (seg_cap - 128) / per_row_est;
  if (max_rows_per_seg == 0) max_rows_per_seg = 1;
  if (max_rows_per_seg > out_rows) max_rows_per_seg = out_rows;

  // Plan segments and compute total allocation bytes.
  std::vector<QuantSegment> segs;
  size_t total_bytes = 0;
  for (size_t r0 = 0; r0 < out_rows;) {
    size_t nr = std::min(max_rows_per_seg, out_rows - r0);
    size_t wb = nr * w_row_b;
    size_t mb = nr * m_row_b;
    size_t soff = q_align64(wb);
    size_t boff = q_align64(soff + mb);
    size_t sb = q_align64(boff + mb);
    while (sb > seg_cap && nr > 1) {
      nr /= 2;
      wb = nr * w_row_b;
      mb = nr * m_row_b;
      soff = q_align64(wb);
      boff = q_align64(soff + mb);
      sb = q_align64(boff + mb);
    }
    if (sb > seg_cap || sb > SIZE_MAX - total_bytes) return 0;
    QuantSegment seg;
    seg.row_start = r0;
    seg.rows = nr;
    seg.bytes = sb;
    seg.scales_off = soff;
    seg.biases_off = boff;
    if (d[6] != 374) segs.push_back(seg);
    total_bytes += sb;
    r0 += nr;
  }

  if (d[6] == 374) return total_bytes;
  std::lock_guard<std::mutex> lock(resident_lock);
  if (last_handle == SIZE_MAX) return 0;
  if (!owned_can_add(total_bytes)) return 0;

  for (auto &seg : segs) {
    if (use_metal) {
      seg.metal = new_buffer(seg.bytes);
      if (!seg.metal) {
        return 0;
      }
    } else {
      void *p = nullptr;
      if (posix_memalign(&p, 64, seg.bytes) != 0 || !p) {
        for (auto &prev : segs) {
          if (!prev.metal && prev.host) { free(prev.host); prev.host = nullptr; }
        }
        return 0;
      }
      seg.host = (uint8_t *)p;
    }
  }

  size_t key = ++last_handle;
  QuantMatrix &qm = quant_matrices[key];
  qm.out_rows = out_rows;
  qm.in_cols = in_cols;
  qm.bits = bits;
  qm.group_size = gs;
  qm.scale_dtype = dtype;
  qm.w_row_bytes = w_row_b;
  qm.m_row_bytes = m_row_b;
  qm.total_alloc_bytes = total_bytes;
  qm.segs = std::move(segs);
  owned.add(total_bytes);
  return key;
}

static size_t quant_write_rows(const size_t d[10], const Slice s[3]) {
  size_t key = d[0], kind = d[1], row_start = d[2], row_count = d[3];
  if (kind > 2 || row_count == 0) return 1;
  std::lock_guard<std::mutex> lock(resident_lock);
  auto it = quant_matrices.find(key);
  if (it == quant_matrices.end()) return 1;
  QuantMatrix &qm = it->second;
  if (qm.ready || row_start > qm.out_rows || row_count > qm.out_rows - row_start) return 1;
  size_t row_b = (kind == 0) ? qm.w_row_bytes : qm.m_row_bytes;
  size_t expect_bytes = row_count * row_b;
  if (s[0].len * sizeof(float) < expect_bytes) return 1;
  const uint8_t *src = (const uint8_t *)s[0].data;

  size_t rem = row_count, cur = row_start, src_off = 0;
  for (auto &seg : qm.segs) {
    if (cur >= seg.row_start + seg.rows) continue;
    if (cur + rem <= seg.row_start) break;
    size_t local_r = cur - seg.row_start;
    size_t take = std::min(rem, seg.rows - local_r);
    size_t dst_off = (kind == 0 ? 0 : (kind == 1 ? seg.scales_off : seg.biases_off)) + local_r * row_b;
    memcpy(seg.ptr() + dst_off, src + src_off, take * row_b);
    cur += take;
    rem -= take;
    src_off += take * row_b;
    if (rem == 0) break;
  }
  if (kind == 0) qm.written_w += row_count;
  else if (kind == 1) qm.written_s += row_count;
  else qm.written_b += row_count;
  if (qm.written_w >= qm.out_rows && qm.written_s >= qm.out_rows && qm.written_b >= qm.out_rows)
    qm.ready = true;
  return 0;
}

static size_t quant_lifecycle(const size_t d[10]) {
  size_t key = d[0], op = d[1];
  std::lock_guard<std::mutex> lock(resident_lock);
  auto it = quant_matrices.find(key);
  if (it == quant_matrices.end()) return op == 0 ? 0 : 1;
  if (op == 0) {
    if (!it->second.ready || it->second.owners == SIZE_MAX) return 0;
    ++it->second.owners;
    return key;
  }
  if (--it->second.owners == 0) quant_matrices.erase(it);
  return 0;
}

static void quant_dequant_row_cpu(const QuantMatrix &qm, size_t row, float *out) {
  if (qm.gg_type) return gg_row(qm,row,out);
  const QuantSegment *seg = nullptr;
  for (const auto &s : qm.segs) {
    if (row >= s.row_start && row < s.row_start + s.rows) { seg = &s; break; }
  }
  if (!seg) return;
  size_t lr = row - seg->row_start;
  const uint8_t *base = seg->ptr();
  unpack_row(qm, base + lr * qm.w_row_bytes, base + seg->scales_off + lr * qm.m_row_bytes,
             base + seg->biases_off + lr * qm.m_row_bytes, out);
}

static size_t quant_embed(const size_t d[10], const Slice s[3], Slice dst) {
  size_t key = d[0], count = d[1];
  if (count == 0) return 0;
  std::unique_lock<std::mutex> lock(resident_lock);
  auto it = quant_matrices.find(key);
  if (it == quant_matrices.end() || !it->second.ready) return 1;
  const QuantMatrix &qm = it->second;
  if (count > s[0].len / 2 || count > dst.len / qm.in_cols) return 1;
  if (auto table = qm.disk) {
    lock.unlock();
    return stage_rows(*table, s[0].data, count, dst.data);
  }
  size_t ids[16];
  int dupOf[16];
  size_t uniqIdx[16];
  size_t nUniq = 0;
  if (count <= 16) {
    for (size_t i = 0; i < count; ++i) {
      size_t id = 0;
      memcpy(&id, s[0].data + i * 2, sizeof(size_t));
      if (id >= qm.out_rows) return 1;
      ids[i] = id;
      dupOf[i] = -1;
      for (size_t j = 0; j < i; ++j) {
        if (ids[j] == id) {
          dupOf[i] = int(j);
          break;
        }
      }
      if (dupOf[i] < 0) uniqIdx[nUniq++] = i;
    }
    size_t cols = qm.in_cols;
#if defined(__APPLE__)
    if (nUniq >= 2) {
      const QuantMatrix *qmp = &qm;
      size_t *idsp = ids;
      size_t *uip = uniqIdx;
      float *dstp = dst.data;
      dispatch_apply(nUniq, DISPATCH_APPLY_AUTO, ^(size_t u) {
        size_t i = uip[u];
        quant_dequant_row_cpu(*qmp, idsp[i], dstp + i * cols);
      });
    } else
#endif
    {
      for (size_t u = 0; u < nUniq; ++u) {
        size_t i = uniqIdx[u];
        quant_dequant_row_cpu(qm, ids[i], dst.data + i * cols);
      }
    }
    for (size_t i = 0; i < count; ++i) {
      if (dupOf[i] >= 0)
        memcpy(dst.data + i * cols, dst.data + size_t(dupOf[i]) * cols, cols * sizeof(float));
    }
    return 0;
  }
  for (size_t i = 0; i < count; ++i) {
    size_t id = 0;
    memcpy(&id, s[0].data + i * 2, sizeof(size_t));
    if (id >= qm.out_rows) return 1;
    quant_dequant_row_cpu(qm, id, dst.data + i * qm.in_cols);
  }
  return 0;
}

static void quant_project_cpu(const QuantMatrix &qm, size_t m, const float *x, float *y) {
  if (qm.gg_type) return gg_project_cpu(qm,m,x,y);
  size_t pack = 32 / qm.bits;
  size_t w_words = qm.in_cols / pack;
  size_t groups = qm.in_cols / qm.group_size;
  uint32_t mask = (qm.bits == 4) ? 0xFu : 0xFFu;
  for (const auto &seg : qm.segs) {
    const uint8_t *base = seg.ptr();
    const uint32_t *w_ptr = (const uint32_t *)base;
    for (size_t lr = 0; lr < seg.rows; ++lr) {
      size_t out_r = seg.row_start + lr;
      for (size_t mi = 0; mi < m; ++mi) {
        const float *xr = x + mi * qm.in_cols;
        float acc = 0.0f;
        for (size_t wi = 0; wi < w_words; ++wi) {
          uint32_t w = w_ptr[lr * w_words + wi];
          size_t col = wi * pack;
          size_t g = col / qm.group_size;
          float sc = q_meta_f32(base, seg.scales_off, lr * groups + g, qm.scale_dtype);
          float bi = q_meta_f32(base, seg.biases_off, lr * groups + g, qm.scale_dtype);
          float qx = 0.0f, xsum = 0.0f;
          for (size_t j = 0; j < pack; ++j) {
            float xv = xr[col + j];
            qx += float((w >> (j * qm.bits)) & mask) * xv;
            xsum += xv;
          }
          acc += qx * sc + xsum * bi;
        }
        y[mi * qm.out_rows + out_r] = acc;
      }
    }
  }
}

static bool qm_has_metal(const QuantMatrix &qm) {
  if (qm.disk) return false;
  for (const auto &seg : qm.segs) {
    if (!seg.metal) return false;
  }
  return true;
}

#if TF_METAL
#include "tensor-quant-metal.h"
#else
#include "tensor-quant-host.h"
#endif

static size_t quant_project_multi(const size_t d[10], const Slice s[3], Slice dst) {
  size_t m = d[4], count = d[5];
  if (m == 0) return 0;
  if (count < 2 || count > 4) return 1;
  std::lock_guard<std::mutex> lock(resident_lock);
  const QuantMatrix *qms[4] = {nullptr, nullptr, nullptr, nullptr};
  size_t in_cols = 0, total_out = 0;
  bool all_metal = true;
  for (size_t i = 0; i < count; ++i) {
    auto it = quant_matrices.find(d[i]);
    if (it == quant_matrices.end() || it->second.disk || !it->second.ready) return 1;
    qms[i] = &it->second;
    if (i == 0) in_cols = qms[i]->in_cols;
    else if (qms[i]->in_cols != in_cols) return 1;
    total_out += qms[i]->out_rows;
    if (!qm_has_metal(*qms[i])) all_metal = false;
  }
  if (s[0].len < m * in_cols || dst.len < m * total_out) return 1;
  if (all_metal && m * total_out * in_cols >= 65536) {
    if (quant_multi_metal(qms, count, m, in_cols, total_out, s[0].data, dst.data))
      return 0;
  }
  size_t off = 0;
  for (size_t i = 0; i < count; ++i) {
    quant_project_cpu(*qms[i], m, s[0].data, dst.data + off);
    off += m * qms[i]->out_rows;
  }
  return 0;
}

static size_t quant_ffn_swiglu(const size_t d[10], const Slice s[3], Slice dst) {
  size_t m = d[3];
  if (m == 0) return 0;
  std::lock_guard<std::mutex> lock(resident_lock);
  auto ig = quant_matrices.find(d[0]);
  auto iu = quant_matrices.find(d[1]);
  auto idn = quant_matrices.find(d[2]);
  if (ig == quant_matrices.end() || iu == quant_matrices.end() || idn == quant_matrices.end()) return 1;
  const QuantMatrix &qg = ig->second, &qu = iu->second, &qd = idn->second;
  if (qg.disk || qu.disk || qd.disk || !qg.ready || !qu.ready || !qd.ready) return 1;
  size_t width = qg.in_cols, ffn = qg.out_rows;
  if (qu.in_cols != width || qu.out_rows != ffn || qd.in_cols != ffn || qd.out_rows != width) return 1;
  if (s[0].len < m * width || dst.len < m * width) return 1;
  if (qm_has_metal(qg) && qm_has_metal(qu) && qm_has_metal(qd) && m * ffn * width >= 65536) {
    if (quant_ffn_metal(qg, qu, qd, m, s[0].data, dst.data))
      return 0;
  }
  std::vector<float> g(m * ffn), u(m * ffn);
  quant_project_cpu(qg, m, s[0].data, g.data());
  quant_project_cpu(qu, m, s[0].data, u.data());
  for (size_t i = 0; i < m * ffn; ++i) {
    g[i] = (g[i] / (1.0f + expf(-g[i]))) * u[i];
  }
  quant_project_cpu(qd, m, g.data(), dst.data);
  return 0;
}

static size_t quant_project(const size_t d[10], const Slice s[3], Slice dst) {
  size_t key = d[0], m = d[1], force_mode = d[2];
  if (m == 0) return 0;
  std::lock_guard<std::mutex> lock(resident_lock);
  auto it = quant_matrices.find(key);
  if (it == quant_matrices.end() || it->second.disk || !it->second.ready) return 1;
  const QuantMatrix &qm = it->second;
  if (s[0].len < m * qm.in_cols || dst.len < m * qm.out_rows) return 1;
  if (force_mode == 1) {
    quant_project_cpu(qm, m, s[0].data, dst.data);
    return 0;
  }
  if (force_mode == 2) {
    return quant_project_metal(qm, m, s[0].data, dst.data) ? 0 : 4;
  }
  if (m * qm.out_rows * qm.in_cols >= 65536 && quant_project_metal(qm, m, s[0].data, dst.data)) {
    return 0;
  }
  quant_project_cpu(qm, m, s[0].data, dst.data);
  return 0;
}

static size_t quant_delta_step(const size_t d[10], const Slice s[3], Slice dst) {
  size_t hk = d[0], hv = d[1], dk = d[2], dv = d[3], s_base = d[4], out_base = d[5];
  if (hk == 0 || hv == 0 || dk == 0 || dv == 0 || dk > 256 || dv > 256 || (hv % hk) != 0) return 1;
  size_t qkv_len = 2 * hk * dk + hv * dv;
  if (s[0].len < qkv_len || s[1].len < hv * dv || s[2].len < 2 * hv + dv) return 1;
  if (dst.len < s_base + hv * dv * dk || dst.len < out_base + hv * dv) return 1;
  const float *qkv = s[0].data;
  const float *z_row = s[1].data;
  const float *decs = s[2].data;
  const float *betas = s[2].data + hv;
  const float *gain = s[2].data + 2 * hv;
  float *mem_all = dst.data + s_base;
  float *out_all = dst.data + out_base;
  size_t ratio = hv / hk;
  float inv_sqrt_dk = 1.0f / sqrtf(float(dk));
  const float eps = 1e-6f;
  auto run_head = [&](size_t vh) {
    size_t kh = d[7] ? vh % hk : vh / ratio;
    const float *q_raw = qkv + kh * dk;
    const float *k_raw = qkv + hk * dk + kh * dk;
    const float *v_raw = qkv + 2 * hk * dk + vh * dv;
    float q_sum = 0.0f, k_sum = 0.0f;
    for (size_t i = 0; i < dk; ++i) {
      q_sum += q_raw[i] * q_raw[i];
      k_sum += k_raw[i] * k_raw[i];
    }
    float q_inv = inv_sqrt_dk / sqrtf(q_sum + eps);
    float k_inv = 1.0f / sqrtf(k_sum + eps);
    float qn[256], kn[256], out_h[256];
    for (size_t i = 0; i < dk; ++i) {
      qn[i] = q_raw[i] * q_inv;
      kn[i] = k_raw[i] * k_inv;
    }
    float dec = decs[vh], beta = betas[vh];
    float *mem = mem_all + vh * dv * dk;
    for (size_t vi = 0; vi < dv; ++vi) {
      float *row = mem + vi * dk;
      float pred = 0.0f;
      for (size_t ki = 0; ki < dk; ++ki) {
        float sv = row[ki] * dec;
        row[ki] = sv;
        pred += sv * kn[ki];
      }
      float dv_val = beta * (v_raw[vi] - pred);
      float ro = 0.0f;
      for (size_t ki = 0; ki < dk; ++ki) {
        float sv = row[ki] + dv_val * kn[ki];
        row[ki] = sv;
        ro += sv * qn[ki];
      }
      out_h[vi] = ro;
    }
    float sq = 0.0f;
    for (size_t vi = 0; vi < dv; ++vi) sq += out_h[vi] * out_h[vi];
    float sc = 1.0f / sqrtf(sq / float(dv) + eps);
    const float *zh = z_row + vh * dv;
    float *gh = out_all + vh * dv;
    for (size_t vi = 0; vi < dv; ++vi) {
      float zv = zh[vi];
      float sz = (d[8] ? 1.0f : zv) / (1.0f + expf(-zv));
      gh[vi] = (out_h[vi] * sc * gain[vi]) * sz;
    }
  };
  for (size_t vh = 0; vh < hv; ++vh) run_head(vh);
  return 0;
}

static size_t quant_out_ffn(const size_t d[10], const Slice s[3], Slice dst) {
  size_t m = d[4];
  if (m == 0) return 0;
  std::lock_guard<std::mutex> lock(resident_lock);
  auto io = quant_matrices.find(d[0]);
  auto ig = quant_matrices.find(d[1]);
  auto iu = quant_matrices.find(d[2]);
  auto idn = quant_matrices.find(d[3]);
  if (io == quant_matrices.end() || ig == quant_matrices.end() ||
      iu == quant_matrices.end() || idn == quant_matrices.end()) return 1;
  const QuantMatrix &qo = io->second, &qg = ig->second, &qu = iu->second, &qd = idn->second;
  if (qo.disk || qg.disk || qu.disk || qd.disk || !qo.ready || !qg.ready || !qu.ready || !qd.ready) return 1;
  size_t o_in = qo.in_cols, width = qo.out_rows, ffn = qg.out_rows;
  if (qg.in_cols != width || qu.in_cols != width || qu.out_rows != ffn ||
      qd.in_cols != ffn || qd.out_rows != width) return 1;
  if (s[0].len < m * o_in || s[1].len < width || dst.len < m * width) return 1;
  if (qm_has_metal(qo) && qm_has_metal(qg) && qm_has_metal(qu) && qm_has_metal(qd) &&
      m * ffn * width >= 65536) {
    if (quant_out_ffn_metal(qo, qg, qu, qd, m, s, dst.data))
      return 0;
  }
  std::vector<float> upd(m * width), nrm(m * width), g(m * ffn), u(m * ffn);
  quant_project_cpu(qo, m, s[0].data, upd.data());
  for (size_t r = 0; r < m; ++r) {
    float sq = 0.0f;
    for (size_t i = 0; i < width; ++i) {
      float v = dst.data[r * width + i] + upd[r * width + i];
      dst.data[r * width + i] = v;
      sq += v * v;
    }
    float inv = 1.0f / sqrtf(sq / float(width) + 1e-6f);
    for (size_t i = 0; i < width; ++i) nrm[r * width + i] = dst.data[r * width + i] * inv * s[1].data[i];
  }
  quant_project_cpu(qg, m, nrm.data(), g.data());
  quant_project_cpu(qu, m, nrm.data(), u.data());
  for (size_t i = 0; i < m * ffn; ++i) g[i] = (g[i] / (1.0f + expf(-g[i]))) * u[i];
  quant_project_cpu(qd, m, g.data(), upd.data());
  for (size_t i = 0; i < m * width; ++i) dst.data[i] += upd[i];
  return 0;
}

static size_t quant_device_limits(Slice dst) {
  if (dst.len < 6) return 1;
  uint64_t out[3] = {0, 0, 0};
  pthread_mutex_lock(&gpu_lock);
  if (ensure_device()) {
    out[0] = max_buffer_bytes();
    out[1] = working_set_bytes();
    out[2] = shared_memory() ? 1u : 0u;
  }
  pthread_mutex_unlock(&gpu_lock);
  memcpy(dst.data, out, sizeof(out));
  return 0;
}

#if TF_METAL
#include "tensor-quant-decode.h"
#endif
