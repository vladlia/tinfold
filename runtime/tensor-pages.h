// Metal can wrap only whole page-aligned allocations. Record the extent
// provided by our allocator, never infer ownership by rounding a slice.
#include <map>
#include <memory>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>

struct TensorPages {
  std::shared_ptr<void> memory;
  size_t extent;
  size_t mapped;
  id<MTLBuffer> binding = nil;
};
static std::mutex pages_lock;
static std::map<uintptr_t, TensorPages> pages;

extern "C" void *tf_tensor_pages_alloc(size_t bytes) {
  static const size_t page = getpagesize();
  if (!bytes || bytes > SIZE_MAX - page)
    return nullptr;
  size_t mapped = (bytes + page - 1) & ~(page - 1);
  void *base = mmap(nullptr, mapped, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANON, -1, 0);
  if (base == MAP_FAILED)
    return nullptr;
  try {
    // A Metal command may retain its buffer past waitUntilCompleted.
    // Keep the mapping alive until both the allocator and Metal let go.
    auto memory =
        std::shared_ptr<void>(base, [mapped](void *p) { munmap(p, mapped); });
    std::lock_guard<std::mutex> lock(pages_lock);
    pages.emplace(uintptr_t(base), TensorPages{memory, bytes, mapped, nil});
    return base;
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}

extern "C" int tf_tensor_pages_release(void *base) {
  std::lock_guard<std::mutex> lock(pages_lock);
  return pages.erase(uintptr_t(base)) != 0;
}

// The shader uses float4 loads. Unaligned views and foreign memory use
// scratch storage. The binding belongs to the allocation, not its address.
static id<MTLBuffer> bind_pages(const float *ptr, size_t count,
                                size_t &offset) {
  uintptr_t addr = uintptr_t(ptr);
  if (!count || (addr & 15))
    return nil;
  std::lock_guard<std::mutex> lock(pages_lock);
  auto it = pages.upper_bound(addr);
  if (it == pages.begin())
    return nil;
  --it;
  size_t start = addr - it->first;
  TensorPages &p = it->second;
  if (start > p.extent || count > (p.extent - start) / sizeof(float))
    return nil;
  if (!p.binding) {
    if (p.mapped > device.maxBufferLength)
      return nil;
    auto keep = p.memory;
    p.binding = [device newBufferWithBytesNoCopy:keep.get()
                                          length:p.mapped
                                         options:MTLResourceStorageModeShared
                                     deallocator:^(void *, NSUInteger) {
                                       (void)keep;
                                     }];
  }
  if (p.binding)
    offset = start;
  return p.binding;
}
