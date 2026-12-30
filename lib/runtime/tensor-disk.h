#pragma once
#include <memory>
#include <string>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>

#include <unordered_map>
#include <algorithm>
#include <vector>
#include <cstdint>
#include <cstring>
#include <climits>

struct ShardFilePool {
  std::unordered_map<int, int> files;
  int retain(int fd) {
    auto it = files.find(fd);
    if (it != files.end()) return it->second;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy >= 0) files.emplace(fd, copy);
    return copy;
  }
  ~ShardFilePool() { for (auto &f : files) close(f.second); }
};

struct DiskTensorSlice {
  int fd = -1;
  size_t base = 0, stride = 0;
  bool bind(ShardFilePool &pool, const size_t *p, size_t rows, size_t bytes) {
    struct stat st;
    if (p[0] > INT_MAX || fstat(int(p[0]), &st) || !S_ISREG(st.st_mode) ||
        p[1] < 8 || p[1] > size_t(st.st_size) || p[2] > p[3] ||
        p[3] > size_t(st.st_size) - p[1] || !bytes || rows > SIZE_MAX / bytes ||
        rows * bytes != p[3] - p[2]) return false;
    base = p[1] + p[2];
    stride = bytes;
    fd = pool.retain(int(p[0]));
    return fd >= 0;
  }
  bool read(size_t row, uint8_t *dst) const {
    size_t done = 0;
    while (done < stride) {
      ssize_t n = pread(fd, dst + done, stride - done, base + row * stride + done);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      done += n;
    }
    return true;
  }
};

struct DiskRowTable {
  std::shared_ptr<ShardFilePool> pool = std::make_shared<ShardFilePool>();
  size_t out_rows, in_cols, bits, group_size, scale_dtype;
  DiskTensorSlice w, s, b;
};

static inline float q_meta_f32(const uint8_t *base, size_t off, size_t idx, size_t dtype) {
  if (dtype == 0) {
    uint16_t b16 = 0;
    memcpy(&b16, base + off + idx * 2, 2);
    uint32_t b32 = uint32_t(b16) << 16;
    float f = 0.0f;
    memcpy(&f, &b32, 4);
    return f;
  }
  if (dtype == 1) {
    __fp16 h;
    memcpy(&h, base + off + idx * 2, 2);
    return float(h);
  }
  float f = 0.0f;
  memcpy(&f, base + off + idx * 4, 4);
  return f;
}

template<class Layout>
static void unpack_row(const Layout &qm, const uint8_t *base, const uint8_t *scales,
                       const uint8_t *biases, float *out) {
  const uint32_t *w_ptr = (const uint32_t *)base;
  size_t pack = 32 / qm.bits;
  size_t w_words = qm.in_cols / pack;
  uint32_t mask = (qm.bits == 4) ? 0xFu : 0xFFu;
  for (size_t wi = 0; wi < w_words; ++wi) {
    uint32_t w = w_ptr[wi];
    size_t col = wi * pack;
    size_t g = col / qm.group_size;
    float sc = q_meta_f32(scales, 0, g, qm.scale_dtype);
    float bi = q_meta_f32(biases, 0, g, qm.scale_dtype);
    for (size_t j = 0; j < pack; ++j) {
      float q = float((w >> (j * qm.bits)) & mask);
      out[col + j] = q * sc + bi;
    }
  }
}

// Row order is file-offset order in each of the three slices.
static size_t stage_rows(const DiskRowTable &t, const void *ids, size_t count, float *out) {
  if (count > 256) return 1;
  std::pair<size_t, size_t> order[256];
  for (size_t i = 0; i < count; ++i) {
    size_t id;
    memcpy(&id, (const uint8_t *)ids + i * sizeof id, sizeof id);
    if (id >= t.out_rows) return 1;
    order[i] = {id, i};
  }
  std::sort(order, order + count);
  std::vector<uint8_t> packed(t.w.stride + 2 * t.s.stride);
  auto w = packed.data(), scales = w + t.w.stride, biases = scales + t.s.stride;
  for (size_t i = 0; i < count;) {
    size_t id = order[i].first;
    if (!t.w.read(id, w) || !t.s.read(id, scales) || !t.b.read(id, biases)) return 6;
    float *row = out + order[i++].second * t.in_cols;
    unpack_row(t, w, scales, biases, row);
    while (i < count && order[i].first == id)
      memcpy(out + order[i++].second * t.in_cols, row, t.in_cols * sizeof(float));
  }
  return 0;
}
