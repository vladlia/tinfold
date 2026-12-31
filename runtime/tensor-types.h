// Arguments of the kernels, shared by every instruction set.
#include <algorithm>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum Backend { Unavailable = 0, Scalar = 1, Vector = 2, Matrix = 4, GPU = 8 };

struct Product {
  const float *a, *b, *bias;
  float *c;
  size_t m, n, k, sa, sb, sc;
  bool relu;
  size_t block = 0;
};

// Serialized groups of four are independent of the hardware vector length.
struct Panel {
  const uint8_t *base;
  size_t bytes, width, extent, depth;
  bool bf16 = false;
  size_t groups() const { return (extent + 3) / 4; }
  const uint8_t *block(size_t k, size_t g) const {
    return base + (k * groups() + g) * width;
  }
};

struct Projection {
  Product p;
  Panel b;
  size_t jobs;
};

struct Attention {
  const float *q, *keys, *values;
  float *out, *scores;
  size_t rows, heads, kv, width, start;
  float scale;
  size_t key_stride = kv * width, value_stride = kv * width;
  bool shared() const { return keys == values && key_stride == value_stride; }
  size_t query_stride = heads * width;
  const float *prefix = nullptr;
  size_t slots = 1;
  size_t positions() const { return prefix ? start : start + rows; }
  size_t visible(size_t row) const {
    if (!prefix)
      return start + row + 1;
    uint32_t words[2];
    memcpy(words, prefix + row * 2, sizeof words);
    return size_t(words[0]) | (size_t(words[1]) << 32);
  }
  size_t stride() const { return kv * width; }
  size_t group() const { return heads / kv; }
  size_t active() const { return prefix ? 1 : std::min(rows, size_t(2)); }
};

struct AttentionJob {
  Attention a;
  Backend path;
  size_t first, count;
};

// Each row is one query head. Adjacent queries for a KV group share a
// common visible prefix. The second query can see one additional position.
struct AttentionTile {
  const float *query[16];
  float *scores[16], *out[16];
  const float *keys, *values;
  size_t key_stride, value_stride, width, count, common;
};

enum RowOp : size_t { RMS = 276, Softmax, SwiGLU, Rope };

struct Rows {
  const float *x, *b, *c;
  float *out;
  size_t m, n, sx, sb, sc, so, op, position, offset, half;
  float epsilon;
};
