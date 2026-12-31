static size_t cache_used(const QuantGpuModel &m) {
  size_t bytes = m.snap_bytes;
  for (auto &pool : m.pools)
    for (auto &sl : pool.slabs)
      if (sl.used)
        for (auto &b : sl.slots)
          if (!b.session_refs && b.checkpoint_refs)
            bytes += pool.block_bytes;
  return bytes;
}

static void discard_snap(QuantGpuModel &m, size_t i) {
  auto &sn = m.snaps[i];
  auto &pool = m.pools[unsigned(sn.kv_format)];
  for (auto id : sn.blocks) {
    --pool.meta(id).checkpoint_refs;
    pool.release(id);
  }
  owned.used -= sn.bytes();
  m.snap_bytes -= sn.bytes();
  m.snaps.erase(m.snaps.begin() + i);
  pool.reclaim();
}

static bool evict_oldest(QuantGpuModel &m) {
  if (m.snaps.empty())
    return false;
  size_t victim = 0;
  for (size_t i = 1; i < m.snaps.size(); ++i)
    if (m.snaps[i].last_used < m.snaps[victim].last_used)
      victim = i;
  discard_snap(m, victim);
  return true;
}

static void trim_cache(QuantGpuModel &m) {
  while (cache_used(m) > m.budget && evict_oldest(m)) {
  }
  for (auto &p : m.pools)
    p.reclaim();
}

static void drop_blocks(QuantGpuModel &m, QuantGpuSession &s) {
  auto &p = m.pools[unsigned(s.kv_format)];
  for (auto id : s.blocks) {
    --p.meta(id).session_refs;
    p.release(id);
  }
  s.blocks.clear();
}

static void pressure(QuantGpuModel &m, size_t fixed, KvPool *pool = nullptr) {
  auto fits = [&]() {
    return m.fits(fixed + (pool && !pool->available() ? pool->slab_bytes() : 0));
  };
  if (fits())
    return;
  m.scratch.clear();
  for (auto &p : m.pools)
    p.reclaim();
  while (!fits() && evict_oldest(m)) {
  }
}

// Only the suffix beginning at first can change. Keep the original tail
// pinned until completion, including when pressure evicts its checkpoint.
struct KvAppend {
  QuantGpuModel &m;
  QuantGpuSession &s;
  KvPool &pool;
  size_t first, end;
  uint32_t *table;
  // A 256-token chunk can touch nine blocks at an unaligned start.
  uint32_t fresh[9];
  size_t count = 0;

  KvAppend(QuantGpuModel &model, QuantGpuSession &session, size_t n)
      : m(model), s(session), pool(m.pools[unsigned(s.kv_format)]),
        first(s.blocks.size()), end(s.committed_pos + n),
        table((uint32_t *)s.table.contents + 1) {}

  bool exclusive_tail() const {
    auto &b = pool.meta(s.blocks.back());
    return b.session_refs == 1 && !b.checkpoint_refs && !b.reservation_refs &&
           b.filled < 32;
  }

  bool reserve_suffix() {
    size_t blocks = (end + 31) / 32;
    while (first + count < blocks) {
      if (!pool.available())
        pressure(m, 0, &pool);
      // Pressure may have removed the last checkpoint sharing our tail.
      // Reuse already reserved slots for the following rows instead.
      if (first < s.blocks.size() && exclusive_tail()) {
        ++first;
        continue;
      }
      uint32_t id = pool.available() || m.fits(pool.slab_bytes()) ? pool.reserve() : UINT32_MAX;
      if (id != UINT32_MAX)
        fresh[count++] = id;
      else if (!evict_oldest(m))
        return false;
    }
    return true;
  }

  bool prepare() {
    if (end <= s.committed_pos || end > s.capacity ||
        end - s.committed_pos > 256)
      return false;
    if (!m.full_layers) return true;
    size_t tail = s.committed_pos % 32;
    if (tail && !exclusive_tail())
      --first;
    if (!reserve_suffix())
      return false;
    if (first < s.blocks.size())
      copy_tail(tail);
    for (size_t i = 0; i < count; ++i)
      table[first + i] = fresh[i];
    return true;
  }
  void copy_tail(size_t tail) {
    auto dst = pool.data(fresh[0]), src = pool.data(s.blocks.back());
    size_t planes = 2 * m.full_layers, stride = pool.block_bytes / planes;
    size_t row = m.kv_heads * m.head_dim;
    for (size_t i = 0; i < planes; ++i, dst += stride, src += stride) {
      if (s.kv_format == KvFormat::Q8) {
        memcpy(dst, src, tail * row);
        memcpy(dst + 32 * row, src + 32 * row, tail * row / 32);
      } else
        memcpy(dst, src, tail * (stride / 32));
    }
  }
  void resident(id<MTLComputeCommandEncoder> enc) {
    if (!m.full_layers) return;
    unsigned usage[MAX_SLABS] = {};
    for (size_t i = 0; i < (end + 31) / 32; ++i)
      usage[slab_index(table[i])] |=
          MTLResourceUsageRead |
          (i >= s.committed_pos / 32 ? MTLResourceUsageWrite : 0);
    for (size_t i = 0; i < pool.slabs.size(); ++i)
      if (usage[i])
        [enc useResource:pool.slabs[i].data usage:MTLResourceUsage(usage[i])];
  }
  void commit() {
    if (!m.full_layers) { s.committed_pos = end; return; }
    bool replaced = first < s.blocks.size();
    if (replaced) {
      auto old = s.blocks.back();
      --pool.meta(old).session_refs;
      pool.release(old);
      s.blocks.pop_back();
    }
    for (size_t i = 0; i < count; ++i) {
      auto &b = pool.meta(fresh[i]);
      --b.reservation_refs;
      ++b.session_refs;
      s.blocks.push_back(fresh[i]);
    }
    for (size_t i = s.committed_pos / 32; i < s.blocks.size(); ++i)
      pool.meta(s.blocks[i]).filled = std::min(size_t(32), end - i * 32);
    if ((trace & 2) && count) {
      fprintf(stderr,
              "tensor kv allocated_slabs=%zu allocated_slab_bytes=%zu "
              "used_blocks=%zu occupancy_pct=%.2f scratch_bytes=%zu\n",
              pool.allocated, pool.allocated * pool.slab_bytes(), pool.used,
              100.0 * pool.used / (pool.slots * pool.allocated),
              m.scratch.pre_bytes);
    }
    s.committed_pos = end;
    count = 0;
    if (replaced)
      trim_cache(m);
  }
  ~KvAppend() {
    if (!count)
      return;
    for (size_t i = 0; i < count; ++i) {
      --pool.meta(fresh[i]).reservation_refs;
      pool.release(fresh[i]);
    }
    if (first < s.blocks.size())
      table[first] = s.blocks.back();
    pool.reclaim();
  }
};
