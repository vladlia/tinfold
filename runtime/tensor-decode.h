// Serialized groups of four are independent of the hardware vector length.
#include <vector>
// A borrowed panel can be replaced at the same address. Compare the exact
// bytes, never retain caller pointers. One bounded entry per side per thread.
struct Decoded {
  size_t width = 0, extent = 0, depth = 0;
  std::vector<uint8_t> source;
  std::vector<float> data;
  bool matches(Panel a) const {
    return width == a.width && extent == a.extent && depth == a.depth &&
           source.size() == a.bytes && !memcmp(source.data(), a.base, a.bytes);
  }
  void clear() {
    expansion.used -= data.size() * sizeof(float) + source.size();
    *this = Decoded{};
  }
  const float *get(Panel a, bool left) {
    if (matches(a))
      return data.data();
    clear();
    std::vector<float> values(a.extent * a.depth);
    std::vector<uint8_t> bytes(a.base, a.base + a.bytes);
    data.swap(values);
    source.swap(bytes);
    expansion.add(data.size() * sizeof(float) + source.size());
    for (size_t k = 0; k < a.depth; k++)
      for (size_t g = 0; g < a.groups(); g++) {
        float32x4_t x = unpack(a.block(k, g), a.width);
        if (!left && 4 * g + 4 <= a.extent)
          vst1q_f32(data.data() + k * a.extent + 4 * g, x);
        else
          for (size_t r = 0; r < 4 && 4 * g + r < a.extent; r++)
            data[left ? (4 * g + r) * a.depth + k : k * a.extent + 4 * g + r] =
                x[r];
      }
    width = a.width;
    depth = a.depth;
    extent = a.extent;
    return data.data();
  }
};
static thread_local Decoded decoded[2];
static void clear_decoded() {
  for (auto &entry : decoded)
    entry.clear();
}
static bool fits_cache(Panel a, Panel b) {
  size_t room = expansion.limit;
  for (auto side : {a, b}) {
    if (!side.width)
      continue;
    if (side.bytes > room)
      return false;
    room -= side.bytes;
    if (side.extent > room / sizeof(float) / side.depth)
      return false;
    room -= side.extent * side.depth * sizeof(float);
  }
  return true;
}
// Reclaim a stale side before growing its peer. Hits are checked only once.
static void make_room(Panel a, Panel b) {
  Panel sides[] = {a, b};
  for (int i = 0; i < 2; i++) {
    auto &entry = decoded[i];
    auto side = sides[i];
    if (entry.width != side.width || entry.extent != side.extent ||
        entry.depth != side.depth)
      entry.clear();
  }
}
