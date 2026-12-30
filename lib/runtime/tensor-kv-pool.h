// All pool mutations are serialized by resident_lock. IDs encode a slab
// index and a six-bit slot, independent of the format's slab capacity.
#include <cassert>

// The upper half of each ID is a generation tag, ignored by the shader.
static inline uint32_t slab_index(uint32_t id) { return (id >> 6) & 1023u; }
enum class KvFormat : uint32_t { F32, BF16, Q8 };
constexpr size_t MAX_SLABS = 1024;
struct KvBlockMeta {
  uint32_t session_refs = 0, checkpoint_refs = 0, reservation_refs = 0;
  uint16_t filled = 0, generation = 0;
  bool live() const {
    return session_refs || checkpoint_refs || reservation_refs;
  }
};
struct KvSlab {
  id<MTLBuffer> data = nil;
  KvBlockMeta slots[64];
  size_t used = 0;
};

struct KvPool {
  size_t block_bytes = 0, slots = 0, allocated = 0, used = 0;
  id<MTLBuffer> addresses = nil;
  std::vector<KvSlab> slabs;
  size_t slab_bytes() const { return slots * block_bytes; }
  ~KvPool() { owned.used -= allocated * slab_bytes() + [addresses length]; }
  bool init(size_t elements, KvFormat format) {
    if (addresses)
      return true;
    block_bytes = format == KvFormat::Q8
                      ? elements + elements / 32
                      : elements * (format == KvFormat::BF16 ? 2 : 4);
    if (!block_bytes || block_bytes > device.maxBufferLength / 8)
      return false;
    slots = 8;
    while (slots < 64 && block_bytes <= ((128u << 20) - 1) / (3 * slots))
      slots *= 2;
    size_t bytes = MAX_SLABS * sizeof(uint64_t);
    if (!owned_can_add(bytes))
      return false;
    addresses = [device newBufferWithLength:bytes
                                    options:MTLResourceStorageModeShared];
    if (!addresses)
      return false;
    owned.add(bytes);
    return true;
  }
  KvBlockMeta &meta(uint32_t id) {
    auto &b = slabs[slab_index(id)].slots[id & 63];
    assert(b.generation == (id >> 16));
    return b;
  }
  uint8_t *data(uint32_t id) {
    return (uint8_t *)[slabs[slab_index(id)].data contents] +
           (id & 63) * block_bytes;
  }
  size_t available() const { return allocated * slots - used; }
  bool grow() {
    if (allocated == MAX_SLABS || !owned_can_add(slab_bytes()))
      return false;
    size_t i = 0;
    while (i < slabs.size() && slabs[i].data)
      ++i;
    if (i == slabs.size()) {
      try {
        slabs.emplace_back();
      } catch (const std::bad_alloc &) {
        return false;
      }
    }
    if (@available(macOS 13.0, *)) {
      auto &sl = slabs[i];
      sl.data = [device newBufferWithLength:slab_bytes()
                                    options:MTLResourceStorageModeShared];
      if (!sl.data)
        return false;
      ((uint64_t *)addresses.contents)[i] = sl.data.gpuAddress;
      owned.add(slab_bytes());
      ++allocated;
      return true;
    }
    return false;
  }
  void reclaim() {
    for (size_t i = 0; i < slabs.size(); ++i) {
      auto &sl = slabs[i];
      if (!sl.data || sl.used)
        continue;
      ((uint64_t *)addresses.contents)[i] = 0;
      sl.data = nil;
      --allocated;
      owned.used -= slab_bytes();
    }
  }
  uint32_t reserve() {
    if (!available() && !grow())
      return UINT32_MAX;
    size_t best = SIZE_MAX;
    for (size_t i = 0; i < slabs.size(); ++i) {
      auto &sl = slabs[i];
      if (sl.data && sl.used < slots &&
          (best == SIZE_MAX || sl.used > slabs[best].used))
        best = i;
    }
    auto &sl = slabs[best];
    size_t j = 0;
    while (sl.slots[j].live())
      ++j;
    ++sl.used;
    ++used;
    // Reserve UINT32_MAX as the allocation failure sentinel.
    if (++sl.slots[j].generation == UINT16_MAX)
      sl.slots[j].generation = 1;
    sl.slots[j].reservation_refs = 1;
    return (uint32_t(sl.slots[j].generation) << 16) | uint32_t(best * 64 + j);
  }
  void release(uint32_t id) {
    if (meta(id).live())
      return;
    meta(id).filled = 0;
    --slabs[slab_index(id)].used;
    --used;
  }
};
