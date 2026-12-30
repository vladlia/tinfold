// Payload bytes owned by the runtime. The GPU and resident pools share the
// locks protecting their allocations. Decoded operands belong to one thread.
struct TensorPool {
  size_t limit, used = 0, peak = 0;
  void add(size_t bytes) {
    used += bytes;
    if (peak < used)
      peak = used;
  }
};
static TensorPool staging{SIZE_MAX}, owned{SIZE_MAX};
static thread_local TensorPool expansion{128u << 20};
