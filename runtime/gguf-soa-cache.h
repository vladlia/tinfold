#pragma once
// Consolidated 1-file-per-shard 32-row SoA cache (zero extra RAM, zero cache
// misses, zero per-layer CPU sync, minimal file count: 1 file per GGUF shard).
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

static std::mutex g_soa_cache_lock;
static std::string g_soa_override;

// Applies to future mappings. Empty restores environment discovery.
static size_t gg_set_soa_cache(Slice path, size_t bytes) {
  if (bytes > path.len * sizeof(float) || (bytes && memchr(path.data, 0, bytes)))
    return 1;
  std::lock_guard<std::mutex> lock(g_soa_cache_lock);
  if (bytes) g_soa_override.assign((const char *)path.data, bytes);
  else g_soa_override.clear();
  return 0;
}

static std::string gg_soa_cache_dir() {
  const char *env = g_soa_override.empty() ? getenv("TINFOLD_EXPERT_SOA_CACHE")
                                          : g_soa_override.c_str();
  if (env && (!strcmp(env, "0") || !strcmp(env, "off") || !strcmp(env, "false")))
    return {};
  if (env && *env && strcmp(env, "auto") != 0 && strcmp(env, "1") != 0)
    return std::string(env);
  const char *home = getenv("HOME");
  if (!home || !*home) return {};
  return std::string(home) + "/.cache/tinfold/soa-experts";
}

static bool gg_mkdir_p(const std::string &path) {
  if (path.empty()) return false;
  std::string cur;
  for (size_t i = 0; i < path.size(); ++i) {
    cur.push_back(path[i]);
    if (path[i] == '/' || i + 1 == path.size()) {
      if (cur.size() > 1) {
        struct stat st{};
        if (stat(cur.c_str(), &st) != 0) {
          if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
        }
      }
    }
  }
  return true;
}

static bool gg_pwrite_all(int fd, const void *buf, size_t bytes, size_t fileOff) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  while (off < bytes) {
    ssize_t w = pwrite(fd, p + off, std::min<size_t>(bytes - off, 16ull << 20),
                       off_t(fileOff + off));
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    off += size_t(w);
  }
  return true;
}

static bool gg_pread_all(int fd, void *buf, size_t bytes, size_t fileOff) {
  uint8_t *p = (uint8_t *)buf;
  size_t off = 0;
  while (off < bytes) {
    ssize_t r = pread(fd, p + off, bytes - off, off_t(fileOff + off));
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    off += size_t(r);
  }
  return true;
}

// Single-file-per-shard container:
//   [0..65535]: 64 KiB header (magic + count + up to 2040 32-byte entries)
//   [65536..]:  page-aligned (16 KiB) densely packed SoA payloads
struct SoaShardFile {
  static constexpr uint64_t kMagic = 0x54494E534F413032ull; // "TINSOA02"
  static constexpr size_t kHeaderBytes = 65536;
  static constexpr size_t kMaxEntries = 1600;
  struct Entry {
    uint64_t srcOff, cacheOff, bytes;
    uint32_t type, k, m, valid;
  };
  struct Header {
    uint64_t magic;
    uint32_t count;
    uint32_t reserved;
    Entry entries[kMaxEntries];
  };
  static_assert(sizeof(Header) <= kHeaderBytes, "Header exceeds 64 KiB");

  std::string path;
  Header hdr{};
  size_t nextOff = kHeaderBytes;
  bool loaded = false;

  bool loadHeaderLocked(int fd) {
    struct stat st{};
    if (fstat(fd, &st) == 0 && size_t(st.st_size) >= kHeaderBytes &&
        gg_pread_all(fd, &hdr, sizeof(hdr), 0) && hdr.magic == kMagic &&
        hdr.count <= kMaxEntries) {
      size_t fsz = size_t(st.st_size);
      size_t endOff = kHeaderBytes;
      for (uint32_t i = 0; i < hdr.count; ++i) {
        if (hdr.entries[i].valid &&
            hdr.entries[i].bytes <= fsz &&
            hdr.entries[i].cacheOff <= fsz - hdr.entries[i].bytes) {
          size_t e = (hdr.entries[i].cacheOff + hdr.entries[i].bytes + 16383ull) &
                     ~16383ull;
          if (e > endOff) endOff = e;
        } else {
          hdr.entries[i].valid = 0;
        }
      }
      nextOff = endOff;
      return true;
    }
    return false;
  }

  bool loadOrInit(const std::string &p) {
    if (loaded) return true;
    path = p;
    int fd = open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) return false;
    if (flock(fd, LOCK_EX) != 0) {
      close(fd);
      return false;
    }
    if (loadHeaderLocked(fd)) {
      flock(fd, LOCK_UN);
      close(fd);
      loaded = true;
      return true;
    }
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = kMagic;
    hdr.count = 0;
    nextOff = kHeaderBytes;
    bool ok = ftruncate(fd, 0) == 0 &&
              ftruncate(fd, off_t(kHeaderBytes)) == 0 &&
              gg_pwrite_all(fd, &hdr, sizeof(hdr), 0);
    flock(fd, LOCK_UN);
    close(fd);
    loaded = ok;
    return ok;
  }

  id<MTLBuffer> findAndMap(uint64_t srcOff, uint64_t bytes, uint32_t type,
                           uint32_t k, uint32_t m, size_t &delta) const {
    for (uint32_t i = 0; i < hdr.count; ++i) {
      const auto &e = hdr.entries[i];
      if (e.valid && e.srcOff == srcOff && e.bytes == bytes &&
          e.type == type && e.k == k && e.m == m) {
        int fd = open(path.c_str(), O_RDONLY);
        if (fd < 0) return nil;
        id<MTLBuffer> buf = gg_map(fd, e.cacheOff, bytes, delta);
        close(fd);
        return buf;
      }
    }
    return nil;
  }

  id<MTLBuffer> appendAndMap(uint64_t srcOff, const void *data, uint64_t bytes,
                             uint32_t type, uint32_t k, uint32_t m,
                             size_t &delta) {
    int fd = open(path.c_str(), O_RDWR);
    if (fd < 0) return nil;
    if (flock(fd, LOCK_EX) != 0) {
      close(fd);
      return nil;
    }
    if (!loadHeaderLocked(fd)) {
      flock(fd, LOCK_UN);
      close(fd);
      return nil;
    }
    for (uint32_t i = 0; i < hdr.count; ++i) {
      const auto &e = hdr.entries[i];
      if (e.valid && e.srcOff == srcOff && e.bytes == bytes &&
          e.type == type && e.k == k && e.m == m) {
        id<MTLBuffer> buf = gg_map(fd, e.cacheOff, bytes, delta);
        flock(fd, LOCK_UN);
        close(fd);
        return buf;
      }
    }
    if (hdr.count >= kMaxEntries) {
      flock(fd, LOCK_UN);
      close(fd);
      return nil;
    }
    size_t off = (nextOff + 16383ull) & ~16383ull;
    if (!gg_pwrite_all(fd, data, bytes, off)) {
      flock(fd, LOCK_UN);
      close(fd);
      return nil;
    }
    uint32_t idx = hdr.count;
    Entry e{srcOff, off, bytes, type, k, m, 1u};
    uint32_t newCount = idx + 1;
    size_t entryOff = offsetof(Header, entries) + size_t(idx) * sizeof(Entry);
    bool ok = gg_pwrite_all(fd, &e, sizeof(Entry), entryOff) &&
              gg_pwrite_all(fd, &newCount, sizeof(newCount),
                            offsetof(Header, count));
    id<MTLBuffer> buf = nil;
    if (ok) {
      hdr.entries[idx] = e;
      hdr.count = newCount;
      nextOff = (off + bytes + 16383ull) & ~16383ull;
      buf = gg_map(fd, off, bytes, delta);
    }
    flock(fd, LOCK_UN);
    close(fd);
    return buf;
  }
};

static std::unordered_map<std::string, std::unique_ptr<SoaShardFile>> g_soa_shards;

static SoaShardFile *gg_get_soa_shard(uint64_t dev, uint64_t ino, uint64_t fsize,
                                      long mtime, long mtimeNsec) {
  std::string baseDir = gg_soa_cache_dir();
  if (baseDir.empty() || !gg_mkdir_p(baseDir)) return nullptr;
  char key[160];
  snprintf(key, sizeof(key), "v2_%llu_%llu_%llu_%ld_%ld.soa32",
           (unsigned long long)dev, (unsigned long long)ino,
           (unsigned long long)fsize, mtime, mtimeNsec);
  std::string path = baseDir + "/" + key;
  auto &slot = g_soa_shards[path];
  if (!slot) slot = std::make_unique<SoaShardFile>();
  return slot->loadOrInit(path) ? slot.get() : nullptr;
}

// Map a 32-row SoA rearranged expert bank from the consolidated shard cache.
static id<MTLBuffer> gg_map_soa_expert_bank(int srcFd, const struct stat &srcSt,
                                            size_t off, size_t bytes,
                                            unsigned k, unsigned m,
                                            unsigned type, size_t &delta) {
  if ((type != 12 && type != 13 && type != 14 && type != 23) || (m % 32) != 0 ||
      (k % 256) != 0)
    return nil;
  size_t blkBytes = type == 12 ? 144 : type == 13 ? 176 : type == 14 ? 210 : 136;
  uint32_t blocks = k / 256;
  size_t expected = 256ull * size_t(m) * size_t(blocks) * blkBytes;
  if (bytes != expected) return nil;
  static auto pipe = load_pipeline(@"gg_rearrange");
  if (!pipe) return nil;

  std::lock_guard<std::mutex> lk(g_soa_cache_lock);
#if defined(__APPLE__)
  long mtimeNsec = long(srcSt.st_mtimespec.tv_nsec);
#else
  long mtimeNsec = long(srcSt.st_mtim.tv_nsec);
#endif
  auto *shard = gg_get_soa_shard(uint64_t(srcSt.st_dev), uint64_t(srcSt.st_ino),
                                 uint64_t(srcSt.st_size), long(srcSt.st_mtime),
                                 mtimeNsec);
  if (!shard) return nil;
  if (auto existing = shard->findAndMap(off, bytes, type, k, m, delta))
    return existing;

  @autoreleasepool {
    size_t rawDelta = 0;
    id<MTLBuffer> raw = gg_map(srcFd, off, bytes, rawDelta);
    if (!raw) return nil;
    id<MTLBuffer> dst = [device newBufferWithLength:bytes
                                            options:MTLResourceStorageModeShared];
    if (!dst) return nil;
    uint32_t dims[] = {type, blocks};
    auto cb = [queue commandBuffer];
    auto enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pipe];
    [enc setBuffer:raw offset:rawDelta atIndex:0];
    [enc setBuffer:dst offset:0 atIndex:1];
    [enc setBytes:dims length:sizeof(dims) atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake(size_t(256) * m * blocks, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    madvise(raw.contents, raw.length, MADV_DONTNEED);
    if (cb.status != MTLCommandBufferStatusCompleted) return nil;
    return shard->appendAndMap(off, dst.contents, bytes, type, k, m, delta);
  }
}

// Cache shared Q8 tiles and dense K-block projections. The latter keep
// the original mapped rows available for the scalar fallback.
struct QuantGpuModel;
static bool gg_can_stage(const QuantGpuModel &model, size_t bytes);

static id<MTLBuffer> gg_map_soa_matrix(const QuantMatrix &q, size_t &delta,
                                        const QuantGpuModel *model = nullptr) {
  const auto &seg = q.segs.front();
  bool q8 = q.gg_type == 8;
  if ((!q8 && q.gg_type != 12 && q.gg_type != 14 && q.gg_type != 20 &&
       q.gg_type != 23) || !seg.src_size ||
      !q.out_rows || q.in_cols % 256 || (!q8 && q.out_rows % 32) ||
      (!seg.metal && !seg.mapped))
    return nil;
  static auto q8Pipe = load_pipeline(@"gg_rearrange_q8_soa32");
  static auto kPipe = load_pipeline(@"gg_rearrange");
  auto pipe = q8 ? q8Pipe : kPipe;
  if (!pipe) return nil;

  uint32_t blocks = uint32_t(q.in_cols / 256);
  size_t tileRows = (q.out_rows + 31) / 32;
  size_t soaBytes = q8 ? tileRows * size_t(blocks) * 8704ull : seg.bytes;

  std::lock_guard<std::mutex> lk(g_soa_cache_lock);
  auto *shard = gg_get_soa_shard(seg.src_dev, seg.src_ino, seg.src_size,
                                 seg.src_mtime, seg.src_mtime_nsec);
  if (!shard) return nil;
  if (auto existing = shard->findAndMap(seg.src_off, soaBytes, q.gg_type,
                                        uint32_t(q.in_cols),
                                        uint32_t(q.out_rows), delta))
    return existing;

  // Hits reuse mapped storage. Only a miss needs a temporary output matrix.
  if (model && !gg_can_stage(*model, soaBytes)) return nil;
  @autoreleasepool {
    id<MTLBuffer> srcBuf = seg.metal;
    if (!srcBuf && seg.mapped) {
      size_t page = getpagesize();
      size_t extent = (seg.bytes + seg.file_delta + page - 1) & ~(page - 1);
      srcBuf = [device newBufferWithBytesNoCopy:seg.mapped.get()
                                         length:extent
                                        options:MTLResourceStorageModeShared
                                    deallocator:nil];
    }
    if (!srcBuf) return nil;
    id<MTLBuffer> dst = [device newBufferWithLength:soaBytes
                                            options:MTLResourceStorageModeShared];
    if (!dst) return nil;
    uint32_t dims[] = {q8 ? blocks : uint32_t(q.gg_type), q8 ? uint32_t(q.out_rows) : blocks};
    auto cb = [queue commandBuffer];
    auto enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pipe];
    [enc setBuffer:srcBuf offset:seg.file_delta atIndex:0];
    [enc setBuffer:dst offset:0 atIndex:1];
    [enc setBytes:dims length:sizeof(dims) atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake((q8 ? tileRows : q.out_rows) * blocks, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return nil;
    return shard->appendAndMap(seg.src_off, dst.contents, soaBytes, q.gg_type,
                               uint32_t(q.in_cols), uint32_t(q.out_rows), delta);
  }
}
