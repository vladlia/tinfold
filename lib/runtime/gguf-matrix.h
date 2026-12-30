#pragma once
#include "gguf-blocks.h"
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#if TF_METAL
#include "gguf-metal.h"
#else
static bool gg_pipeline(unsigned) { return false; }
static DeviceBuffer gg_map(int, size_t, size_t, size_t &, std::shared_ptr<void> *) {
  return nullptr;
}
#endif

// Read directly into the final shared allocation. Inputs are dimensions,
// GGML type, open regular file, absolute payload offset and exact byte count.
static size_t gg_load(const size_t d[10]) {
  const size_t rows = d[0], cols = d[1], type = d[2], off = d[4], bytes = d[5];
  if (!rows || rows > 1048576 || !cols || cols > 65536 || type > 255 ||
      d[3] > INT_MAX)
    return 0;
  size_t stride = gg_stride(type), width = gg_width(type);
  if (!stride || cols % width || bytes != rows * (cols / width) * stride ||
      bytes > UINT32_MAX)
    return 0;
  int fd = int(d[3]);
  struct stat st;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || off > size_t(st.st_size) ||
      bytes > size_t(st.st_size) - off)
    return 0;

  std::lock_guard<std::mutex> guard(resident_lock);
  if (!owned_can_add(bytes) || last_handle == SIZE_MAX)
    return 0;
  QuantSegment seg;
  seg.rows = rows;
  seg.bytes = bytes;
  seg.src_dev = uint64_t(st.st_dev);
  seg.src_ino = uint64_t(st.st_ino);
  seg.src_size = uint64_t(st.st_size);
  seg.src_mtime = long(st.st_mtime);
#if defined(__APPLE__)
  seg.src_mtime_nsec = long(st.st_mtimespec.tv_nsec);
#else
  seg.src_mtime_nsec = long(st.st_mtim.tv_nsec);
#endif
  seg.src_off = off;
  bool mapped = false;
  if (rows >= 200000 && bytes >= 1048576 && (cols == 2048 || !gg_pipeline(type))) {
    size_t page = getpagesize();
    size_t base = off & ~(page - 1);
    size_t delta = off - base;
    size_t extent = (bytes + delta + page - 1) & ~(page - 1);
    void *raw = mmap(nullptr, extent, PROT_READ, MAP_PRIVATE, fd, off_t(base));
    if (raw != MAP_FAILED) {
      seg.file_delta = delta;
      seg.mapped = std::shared_ptr<void>(raw, [extent](void *p) { munmap(p, extent); });
      mapped = true;
    }
  }
  if (!mapped) {
    pthread_mutex_lock(&gpu_lock);
    if (gg_pipeline(type) && bytes <= max_buffer_bytes()) {
      if (bytes >= 1048576)
        seg.metal = gg_map(fd, off, bytes, seg.file_delta, &seg.mapped);
      mapped = seg.metal != nullptr;
      if (!mapped)
        seg.metal = new_buffer(bytes);
    }
    pthread_mutex_unlock(&gpu_lock);
  }
  if (!seg.metal && !mapped) {
    void *p = nullptr;
    if (posix_memalign(&p, 64, bytes))
      return 0;
    seg.host = static_cast<uint8_t *>(p);
  }
  size_t pos = mapped ? bytes : 0;
  while (pos < bytes) {
    ssize_t n = pread(fd, seg.ptr() + pos,
                      std::min<size_t>(bytes - pos, 4 << 20), off + pos);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0) {
      free(seg.host);
      return 0;
    }
    pos += size_t(n);
  }
  size_t key = ++last_handle;
  QuantMatrix &q = quant_matrices[key];
  q.gg_type = type;
  q.out_rows = rows;
  q.in_cols = cols;
  q.scale_dtype = 2;
  q.w_row_bytes = bytes / rows;
  q.total_alloc_bytes = bytes;
  q.segs.push_back(seg);
  q.ready = true;
  owned.add(bytes);
  return key;
}

static void gg_row(const QuantMatrix &q, size_t row, float *out) {
  const auto &seg = q.segs.front();
  const unsigned type = q.gg_type;
  if (type == 8 && seg.layout == WeightLayout::SoaQ8_32) {
    const uint8_t *base = seg.ptr();
    size_t tileRow = row >> 5, r = row & 31, blocks = q.in_cols >> 8;
    for (size_t blk = 0; blk < blocks; ++blk) {
      const uint8_t *tile = base + (tileRow * blocks + blk) * 8704ull;
      const uint16_t *tileS = reinterpret_cast<const uint16_t *>(tile + 8192);
      for (size_t j = 0; j < 8; ++j) {
        float s = gg_half(reinterpret_cast<const unsigned char *>(&tileS[j * 32 + r]));
        const int8_t *lo = reinterpret_cast<const int8_t *>(tile + ((j * 2) * 32 + r) * 16);
        const int8_t *hi = reinterpret_cast<const int8_t *>(tile + ((j * 2 + 1) * 32 + r) * 16);
        float *dst = out + blk * 256 + j * 32;
        for (unsigned k = 0; k < 16; ++k) {
          dst[k] = s * float(lo[k]);
          dst[16 + k] = s * float(hi[k]);
        }
      }
    }
    return;
  }
  auto *b = seg.ptr() + row * q.w_row_bytes;
  if (type == 8) {
    for (size_t j = 0; j < q.in_cols; j += 32, b += 34) {
      float s = gg_half(b);
      const int8_t *qs = reinterpret_cast<const int8_t *>(b + 2);
      for (unsigned i = 0; i < 32; ++i)
        out[j + i] = s * float(qs[i]);
    }
    return;
  }
  if (type == 14) {
    for (size_t j = 0; j < q.in_cols; j += 256, b += 210) {
      float d = gg_half(b + 208);
      for (unsigned half = 0; half < 2; ++half) {
        const unsigned char *ql = b + half * 64;
        const unsigned char *qh = b + 128 + half * 32;
        const int8_t *sc = reinterpret_cast<const int8_t *>(b + 192 + half * 8);
        float *dst = out + j + half * 128;
        for (unsigned l = 0; l < 32; ++l) {
          unsigned is = l >> 4;
          int q1 = int((ql[l] & 0xF) | (((qh[l] >> 0) & 3) << 4)) - 32;
          int q2 = int((ql[l + 32] & 0xF) | (((qh[l] >> 2) & 3) << 4)) - 32;
          int q3 = int((ql[l] >> 4) | (((qh[l] >> 4) & 3) << 4)) - 32;
          int q4 = int((ql[l + 32] >> 4) | (((qh[l] >> 6) & 3) << 4)) - 32;
          dst[l] = d * float(sc[is]) * float(q1);
          dst[l + 32] = d * float(sc[is + 2]) * float(q2);
          dst[l + 64] = d * float(sc[is + 4]) * float(q3);
          dst[l + 96] = d * float(sc[is + 6]) * float(q4);
        }
      }
    }
    return;
  }
  unsigned width = gg_width(type);
  unsigned stride = gg_stride(type);
  for (size_t j = 0; j < q.in_cols; j += width, b += stride)
    for (unsigned i = 0; i < width; ++i)
      out[j + i] = gg_value(b, type, i);
}

static void gg_project_cpu(const QuantMatrix &q, size_t m, const float *x,
                           float *y) {
  std::vector<float> row(q.in_cols);
  for (size_t r = 0; r < q.out_rows; ++r) {
    gg_row(q, r, row.data());
    for (size_t n = 0; n < m; ++n) {
      float sum = 0;
      for (size_t i = 0; i < q.in_cols; ++i)
        sum += row[i] * x[n * q.in_cols + i];
      y[n * q.out_rows + r] = sum;
    }
  }
}

// Load small F32 parameters, converting GGML's negative decay to A_log.
static size_t gg_vector(const size_t d[10], Slice dst) {
  if (d[0] > INT_MAX || d[1] > INT64_MAX || !dst.len || dst.len > 1048576)
    return 1;
  if (d[2] == 2) {
    if (dst.len > 32768)
      return 1;
    std::vector<_Float16> data(dst.len);
    size_t n = dst.len * 2;
    if (pread(int(d[0]), data.data(), n, d[1]) != ssize_t(n))
      return 1;
    for (size_t i = 0; i < dst.len; ++i)
      dst.data[i] = float(data[i]);
    return 0;
  }
  size_t bytes = dst.len * sizeof(float);
  if (pread(int(d[0]), dst.data, bytes, d[1]) != ssize_t(bytes))
    return 1;
  for (size_t i = 0; i < dst.len; i++) {
    float v = dst.data[i];
    if (!std::isfinite(v) || (d[2] && !(v < 0)))
      return 1;
    if (d[2])
      dst.data[i] = std::log(-v);
  }
  return 0;
}

// A sparse embedding lookup reads only requested rows. The table is kept
// on disk, separate from the resident matrices used by the decoder.
// Direct-mapped raw row cache keyed by exact file identity + mtime + size +
// table offset + row ID so rewritten/truncated files never serve stale data.
// Disk I/O runs outside the mutex so concurrent callers never stall on hits.
static size_t gg_gather(const size_t d[10], const Slice s[3], Slice dst,
                        size_t stride = 2048) {
  if (d[0] > INT_MAX || !d[2] || d[2] > 268435456 ||
      d[1] > INT64_MAX - d[2] * 72 || !s[0].len || (s[0].len % 32) != 0)
    return 1;
  const size_t nrows = s[0].len / 32;
  if (nrows > 16 || stride < 2048 || dst.len / stride < nrows)
    return 1;
  const size_t total = nrows * 16;
  struct GatherKey {
    uint64_t dev, ino, fsize, mtimeSec, mtimeNsec, offset, id;
    bool operator==(const GatherKey &o) const {
      return dev == o.dev && ino == o.ino && fsize == o.fsize &&
             mtimeSec == o.mtimeSec && mtimeNsec == o.mtimeNsec &&
             offset == o.offset && id == o.id;
    }
  };
  struct GatherEntry {
    GatherKey key{};
    unsigned char row[72];
    bool valid = false;
  };
  static constexpr size_t kGatherSlots = 262144;
  static std::mutex gather_lock;
  static std::vector<GatherEntry> cache;
  int fd = int(d[0]);
  struct stat st;
  if (fstat(fd, &st) != 0)
    return 1;
  uint64_t baseHash = (uint64_t(st.st_ino) * 0x9e3779b97f4a7c15ull) ^
                      (uint64_t(st.st_dev) << 32) ^
                      (uint64_t(d[1]) * 0xbf58476d1ce4e5b9ull);
#if defined(__APPLE__)
  const timespec modified = st.st_mtimespec;
#else
  const timespec modified = st.st_mtim;
#endif
  GatherKey baseKey{uint64_t(st.st_dev),
                    uint64_t(st.st_ino),
                    uint64_t(st.st_size),
                    uint64_t(modified.tv_sec),
                    uint64_t(modified.tv_nsec),
                    uint64_t(d[1]),
                    0};
  uint64_t ids[256];
  size_t slots[256];
  for (size_t h = 0; h < total; h++) {
    memcpy(&ids[h], s[0].data + h * 2, sizeof(uint64_t));
    if (ids[h] >= d[2])
      return 1;
    slots[h] = ((ids[h] * 0x94d049bb133111ebull) ^ baseHash) & (kGatherSlots - 1);
  }
  unsigned char rows[256][72];
  bool hit[256] = {};
  {
    std::lock_guard<std::mutex> guard(gather_lock);
    if (cache.empty())
      cache.resize(kGatherSlots);
    for (size_t h = 0; h < total; h++) {
      GatherKey k = baseKey;
      k.id = ids[h];
      const auto &e = cache[slots[h]];
      if (e.valid && e.key == k) {
        memcpy(rows[h], e.row, 72);
        hit[h] = true;
      }
    }
  }
  bool anyMiss = false;
  unsigned missList[256];
  unsigned nMiss = 0;
  for (size_t h = 0; h < total; h++) {
    if (!hit[h]) missList[nMiss++] = unsigned(h);
  }
  if (nMiss > 0) {
    anyMiss = true;
    int err = 0;
#if defined(__APPLE__)
    if (nMiss >= 2) {
      int *errp = &err;
      unsigned *missp = missList;
      unsigned char (*rowsp)[72] = rows;
      uint64_t *idsp = ids;
      uint64_t baseOff = d[1];
      dispatch_apply(nMiss, DISPATCH_APPLY_AUTO, ^(size_t m) {
        unsigned h = missp[m];
        size_t got = 0;
        while (got < 72) {
          ssize_t r = pread(fd, rowsp[h] + got, 72 - got,
                            off_t(baseOff + idsp[h] * 72 + got));
          if (r < 0 && errno == EINTR) continue;
          if (r <= 0) { __atomic_store_n(errp, 1, __ATOMIC_RELAXED); return; }
          got += size_t(r);
        }
      });
    } else
#endif
    {
      for (unsigned m = 0; m < nMiss; m++) {
        unsigned h = missList[m];
        size_t got = 0;
        while (got < 72) {
          ssize_t r = pread(fd, rows[h] + got, 72 - got,
                            off_t(d[1] + ids[h] * 72 + got));
          if (r < 0 && errno == EINTR) continue;
          if (r <= 0) { err = 1; break; }
          got += size_t(r);
        }
        if (err) break;
      }
    }
    if (err) return 1;
  }
  if (anyMiss) {
    std::lock_guard<std::mutex> guard(gather_lock);
    for (size_t h = 0; h < total; h++) {
      if (hit[h])
        continue;
      auto &e = cache[slots[h]];
      e.key = baseKey;
      e.key.id = ids[h];
      memcpy(e.row, rows[h], 72);
      e.valid = true;
    }
  }
  for (size_t h = 0; h < total; h++) {
    for (unsigned b = 0; b < 4; b++) {
      const unsigned char *blk = rows[h] + b * 18;
      float scale = gg_half(blk);
      float *out = dst.data + (h / 16) * stride + (h % 16) * 128 + b * 32;
      for (unsigned j = 0; j < 16; j++) {
        unsigned char v = blk[2 + j];
        out[j] = scale * gg_levels[v & 15];
        out[16 + j] = scale * gg_levels[v >> 4];
      }
    }
  }
  return 0;
}
