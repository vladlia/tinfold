// Metal pipelines, file mappings and encoding for GGUF block types.
#pragma once
static id<MTLComputePipelineState> gg_pipes[31];

// Called with gpu_lock held. Expert-only types may be absent from resident
// matrices, so those projections also initialize their own pipeline.
static bool gg_pipeline(unsigned type) {
  if (!gg_stride(type) || type >= 31 || !ensure_device() || !library)
    return false;
  if (!gg_pipes[type])
    gg_pipes[type] =
        load_pipeline([NSString stringWithFormat:@"gg_project_%u", type]);
  return gg_pipes[type] != nil;
}

// Preserve the byte displacement within a page. Metal owns the mapping
// until the last command referencing this immutable checkpoint completes.
static id<MTLBuffer> gg_map(int fd, size_t off, size_t bytes, size_t &delta,
                            std::shared_ptr<void> *owner = nullptr) {
  const size_t page = getpagesize();
  const size_t skip = off % page;
  const size_t extent = (skip + bytes + page - 1) & ~(page - 1);
  if (extent > device.maxBufferLength || off % 4)
    return nil;
  void *p = mmap(nullptr, extent, PROT_READ, MAP_PRIVATE, fd, off - skip);
  if (p == MAP_FAILED)
    return nil;
  auto mapping =
      std::shared_ptr<void>(p, [extent](void *a) { munmap(a, extent); });
  id<MTLBuffer> buf =
      [device newBufferWithBytesNoCopy:p
                                length:extent
                               options:MTLResourceStorageModeShared
                           deallocator:^(void *, NSUInteger) {
                             (void)mapping;
                           }];
  if (buf) {
    delta = skip;
    if (owner)
      *owner = mapping;
  }
  return buf;
}

static bool gg_ensure_metal(QuantMatrix &q) {
  if (q.segs.empty()) return false;
  auto &seg = q.segs.front();
  if (seg.metal) return true;
  if (!seg.mapped) return false;
  size_t page = getpagesize();
  size_t extent = (seg.bytes + seg.file_delta + page - 1) & ~(page - 1);
  auto keep = seg.mapped;
  seg.metal = [device newBufferWithBytesNoCopy:keep.get()
                                        length:extent
                                       options:MTLResourceStorageModeShared
                                   deallocator:^(void *, NSUInteger) {
                                     (void)keep;
                                   }];
  return seg.metal != nil;
}

static void gg_encode(id<MTLComputeCommandEncoder> enc, const QuantMatrix &q,
                      size_t m, id<MTLBuffer> x, size_t xo, id<MTLBuffer> y,
                      size_t yo, size_t first = 0, size_t rows = 0) {
  if (!rows)
    rows = q.out_rows;
  uint32_t count = m;
  uint32_t cols = q.in_cols, nrows = rows;
  [enc setComputePipelineState:gg_pipes[q.gg_type]];
  const auto &seg = q.segs.front();
  if (seg.layout == WeightLayout::SoaQ8_32) {
    static auto soaPipe = load_pipeline(@"gg_project_soa8");
    if (!soaPipe || (first % 32) != 0) return;
    size_t blocks = q.in_cols >> 8;
    size_t soaOff = seg.file_delta + (first >> 5) * blocks * 8704ull;
    [enc setComputePipelineState:soaPipe];
    [enc setBuffer:seg.metal offset:soaOff atIndex:0];
    [enc setBuffer:x offset:xo atIndex:1];
    [enc setBuffer:y offset:yo atIndex:2];
    [enc setBytes:&cols length:sizeof(cols) atIndex:3];
    [enc setBytes:&nrows length:sizeof(nrows) atIndex:4];
    [enc setBytes:&count length:sizeof(count) atIndex:5];
    [enc dispatchThreadgroups:MTLSizeMake((rows + 3) / 4, m, 1)
        threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
    return;
  }
  auto source = seg.metal;
  if (seg.rearranged) {
    // Ordinary FP32 projection still addresses the original mapped rows.
    auto map = seg.mapped;
    size_t page = getpagesize(),
           extent = (seg.bytes + seg.file_delta + page - 1) & ~(page - 1);
    source = [device newBufferWithBytesNoCopy:map.get()
                                       length:extent
                                      options:MTLResourceStorageModeShared
                                  deallocator:^(void *, NSUInteger) {
                                    (void)map;
                                  }];
  }
  [enc setBuffer:source
          offset:q.segs.front().file_delta + first * q.w_row_bytes
         atIndex:0];
  [enc setBuffer:x offset:xo atIndex:1];
  [enc setBuffer:y offset:yo atIndex:2];
  [enc setBytes:&cols length:sizeof(cols) atIndex:3];
  [enc setBytes:&nrows length:sizeof(nrows) atIndex:4];
  [enc setBytes:&count length:sizeof(count) atIndex:5];
  size_t tile = cols % 256 ? 4 : 8;
  [enc dispatchThreadgroups:MTLSizeMake(cols % 256 ? (rows + 3) / 4
                                                   : (rows + 7) / 8,
                                        (m + tile - 1) / tile, 1)
      threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
}

// The MPP fragment layout is hardware-specific. Other families keep the
// float vector kernels, as do embeddings and single-row prefill logits.
static bool gg_mpp_available() {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
  if (@available(macOS 26.0, *)) {
    static bool supported = [device supportsFamily:MTLGPUFamilyApple10];
    return supported;
  }
#endif
  return false;
}

#include "gguf-soa-cache.h"

// Replace the device view of a file mapping with an equal-sized tile.
// Mapped bytes remain accessible on the CPU without a second resident copy.
static bool gg_rearrange(QuantMatrix &q, const QuantGpuModel &model) {
  auto &seg = q.segs.front();
  if (seg.rearranged)
    return true;
  if (!seg.mapped || (q.gg_type != 12 && q.gg_type != 13 && q.gg_type != 14 &&
                      q.gg_type != 20 && q.gg_type != 23))
    return false;
  // Additional dense tiles are file-backed only. Keep the raw kernel
  // when the cache is disabled or cannot store an aligned tile.
  if (q.gg_type == 12 || q.gg_type == 14 || q.gg_type == 20 ||
      (q.gg_type == 23 && q.out_rows != 17408)) {
    // A full cache volume must not trigger a new GPU repack on every pass.
    if (seg.cache_failed) return false;
    size_t delta = 0;
    auto cached = gg_map_soa_matrix(q, delta, &model);
    if (!cached || delta) {
      seg.cache_failed = true;
      return false;
    }
    madvise(seg.mapped.get(), seg.metal.length, MADV_DONTNEED);
    seg.metal = cached;
    seg.rearranged = true;
    seg.layout = WeightLayout::RearrangedK;
    return true;
  }
  static auto pipe = load_pipeline(@"gg_rearrange");
  if (!pipe)
    return false;
  @autoreleasepool {
    auto dst = [device newBufferWithLength:seg.bytes
                                   options:MTLResourceStorageModeShared];
    if (!dst)
      return false;
    auto cb = [queue commandBuffer];
    auto enc = [cb computeCommandEncoder];
    uint32_t blocks = q.in_cols / 256;
    uint32_t dims[] = {q.gg_type, blocks};
    [enc setComputePipelineState:pipe];
    [enc setBuffer:seg.metal offset:seg.file_delta atIndex:0];
    [enc setBuffer:dst offset:0 atIndex:1];
    [enc setBytes:dims length:sizeof(dims) atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake(q.out_rows * blocks, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
      return false;
    size_t page = getpagesize();
    size_t extent = (seg.bytes + seg.file_delta + page - 1) & ~(page - 1);
    madvise(seg.mapped.get(), extent, MADV_DONTNEED);
    seg.metal = dst;
    seg.rearranged = true;
    seg.layout = WeightLayout::RearrangedK;
    return true;
  }
}

// Single-residency in-place conversion of Q8_0 weights to 32-row SoA tiles.
// Prefers file-backed mmap cache (0 anonymous RAM) and releases the raw mmap.
static bool gg_rearrange_q8_soa32(QuantMatrix &q) {
  auto &seg = q.segs.front();
  if (seg.layout == WeightLayout::SoaQ8_32)
    return true;
  if (q.gg_type != 8 || !q.out_rows || (q.in_cols % 256) != 0 ||
      (!seg.metal && !seg.mapped))
    return false;
  size_t cachedDelta = 0;
  if (auto cached = gg_map_soa_matrix(q, cachedDelta)) {
    if (seg.mapped) {
      size_t page = getpagesize();
      size_t extent = (seg.bytes + seg.file_delta + page - 1) & ~(page - 1);
      madvise(seg.mapped.get(), extent, MADV_DONTNEED);
    }
    seg.metal = cached;
    seg.file_delta = cachedDelta;
    seg.rearranged = true;
    seg.layout = WeightLayout::SoaQ8_32;
    seg.mapped.reset();
    return true;
  }
  if (!seg.metal)
    return false;
  static auto pipe = load_pipeline(@"gg_rearrange_q8_soa32");
  if (!pipe)
    return false;
  @autoreleasepool {
    uint32_t blocks = uint32_t(q.in_cols / 256);
    size_t tileRows = (q.out_rows + 31) / 32;
    size_t soaBytes = tileRows * size_t(blocks) * 8704ull;
    auto dst = [device newBufferWithLength:soaBytes
                                   options:MTLResourceStorageModeShared];
    if (!dst)
      return false;
    auto cb = [queue commandBuffer];
    auto enc = [cb computeCommandEncoder];
    uint32_t dims[] = {blocks, uint32_t(q.out_rows)};
    [enc setComputePipelineState:pipe];
    [enc setBuffer:seg.metal offset:seg.file_delta atIndex:0];
    [enc setBuffer:dst offset:0 atIndex:1];
    [enc setBytes:dims length:sizeof(dims) atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake(tileRows * blocks, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
      return false;
    if (seg.mapped) {
      size_t page = getpagesize();
      size_t extent = (seg.bytes + seg.file_delta + page - 1) & ~(page - 1);
      madvise(seg.mapped.get(), extent, MADV_DONTNEED);
    }
    seg.metal = dst;
    seg.file_delta = 0;
    seg.rearranged = true;
    seg.layout = WeightLayout::SoaQ8_32;
    seg.mapped.reset();
    return true;
  }
}
// Short prefill tails share one weight tile across 32 or 64 tokens. Keep the
// four-way K split of the 16-token verifier and leave the head alone.
static bool gg_mpp_tail(const QuantMatrix &q, size_t n) {
  return n > 16 && n <= 32 && q.out_rows <= 32768 &&
         q.segs.front().layout != WeightLayout::SoaQ8_32;
}

static bool gg_mpp_wide(const QuantMatrix &q, size_t n) {
  return (n >= 64 && (n % 64) == 0) ||
         (n > 32 && n < 64 && q.out_rows <= 32768 &&
          q.segs.front().layout != WeightLayout::SoaQ8_32);
}

static id<MTLComputePipelineState> gg_mpp_pipeline(const QuantGpuModel &model,
                                                   QuantMatrix &q, size_t n,
                                                   id<MTLBuffer> x) {
  unsigned t = q.gg_type;
  if ((t != 8 && t != 11 && t != 12 && t != 13 && t != 14 && t != 20 &&
       t != 21 && t != 23) ||
      q.in_cols % 256 || q.out_rows % 32 || !n || n > 256 || q.segs.empty())
    return nil;
  bool m64 = gg_mpp_wide(q, n);
  bool m32 = gg_mpp_tail(q, n);
  bool m8 = !m64 && !m32 && t == 12 && n <= 8 && (q.out_rows < 65536 || q.out_rows == 202048);
  size_t mask = m64 ? 63 : (m32 ? 31 : (m8 ? 7 : 15));
  if (x.length < ((n + mask) & ~mask) * 2 * q.in_cols)
    return nil;
  if (q.segs.front().layout == WeightLayout::SoaQ8_32) {
    static auto soa16 = load_pipeline(@"gg_mpp_soa8");
    static auto soa64 = load_pipeline(@"gg_mpp_m64_soa8");
    return m64 ? soa64 : soa16;
  }
  bool head = !m64 && (t == 8 || t == 12 || t == 14) && q.out_rows > 32768;
  static id<MTLComputePipelineState> cache[4][31] = {};
  auto &pipes = cache[m32 ? 3 : m64 ? 2 : (head ? 1 : 0)];
  if (!pipes[t]) {
    const char *prefix =
        m32 ? "m32_" : m64 ? "m64_" : (head && t == 12 ? "h" : (!head && (t == 8 || t == 14) ? "s" : ""));
    pipes[t] = load_pipeline([NSString stringWithFormat:@"gg_mpp_%s%u", prefix, t]);
  }
  if (!pipes[t])
    return nil;
  auto pipe = pipes[t];
  // Avoid rearranging the Qwen 248320 vocabulary head, which uses a partial shortlist.
  bool dense = q.in_cols >= 5120 || q.out_rows >= 5120;
  bool denseK = (t == 12 || t == 14) && dense;
  bool denseIQ4 = (t == 23 || t == 20) && (dense || q.out_rows == 17408);
  if ((q.out_rows < 65536 || (t == 12 && q.out_rows == 202048)) &&
      q.segs.front().mapped && (t == 13 || denseK || denseIQ4)) {
    static id<MTLComputePipelineState> packed[6][31] = {};
    int pslot = m32 ? 2 : m64 ? 1 : (m8 ? (head ? 5 : 4) : (head && t == 12 ? 3 : 0));
    auto &pp = packed[pslot];
    if (!pp[t])
      pp[t] = load_pipeline([NSString
          stringWithFormat:@"gg_mpp_%s%u",
                           m32 ? "m32_p" : m64 ? "m64_p" : (m8 ? (head ? "m8_ph" : "m8_p") : (head && t == 12 ? "ph" : "p")),
                           t]);
    if (pp[t] && gg_rearrange(q, model))
      pipe = pp[t];
    else if (q.segs.front().rearranged)
      return nil;
  }
  return pipe;
}

static void gg_mpp_encode(id<MTLComputeCommandEncoder> enc, id<MTLComputePipelineState> pipe,
                          const QuantMatrix &q, size_t n, id<MTLBuffer> x,
                          id<MTLBuffer> y, size_t offset) {
  bool m64 = gg_mpp_wide(q, n);
  bool m32 = gg_mpp_tail(q, n);
  bool head = !m64 && (q.gg_type == 8 || q.gg_type == 12 || q.gg_type == 14) && q.out_rows > 32768;
  uint32_t shape[] = {uint32_t(q.in_cols), uint32_t(q.out_rows), uint32_t(n),
                      uint32_t(q.out_rows)};
  [enc setComputePipelineState:pipe];
  [enc setBuffer:q.segs.front().metal
          offset:(q.segs.front().rearranged ? 0
                                            : q.segs.front().file_delta)atIndex
                :0];
  [enc setBuffer:x offset:0 atIndex:1];
  [enc setBuffer:y offset:offset atIndex:2];
  [enc setBytes:shape length:sizeof(shape) atIndex:3];
  size_t tile = (head || q.segs.front().layout == WeightLayout::SoaQ8_32) ? 128 : 32;
  bool m8 = !m64 && !m32 && q.gg_type == 12 && n <= 8 && q.segs.front().rearranged;
  size_t rows = m64 ? 64 : m32 ? 32 : (m8 ? 8 : 16);
  [enc dispatchThreadgroups:MTLSizeMake((q.out_rows + tile - 1) / tile,
                                        (n + rows - 1) / rows, 1)
      threadsPerThreadgroup:MTLSizeMake(tile == 32 && m64 ? 32 : 128, 1, 1)];
}

static bool gg_mpp_project(id<MTLComputeCommandEncoder> enc, const QuantGpuModel &model,
                           QuantMatrix &q,
                           size_t n, id<MTLBuffer> x, id<MTLBuffer> y,
                           size_t offset) {
  auto pipe = gg_mpp_pipeline(model, q, n, x);
  if (!pipe)
    return false;
  gg_mpp_encode(enc, pipe, q, n, x, y, offset);
  return true;
}
