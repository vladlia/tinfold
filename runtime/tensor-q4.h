// Validated Metal dispatch lists. All model ordering and commit decisions
// belong to the caller. No file descriptors survive a buffer upload.
#include <mutex>
#include <time.h>
#include <unordered_map>
#include <vector>
namespace q4 {
// The worker borrows the packed IDs, file and graph workspace until join.
// Drain both outstanding operations even on an early encoding failure.
struct PleRead {
  dispatch_group_t group = nil;
  id<MTLCommandBuffer> first = nil;
  size_t error = 0;

  void start(size_t fd, size_t offset, Slice keys, float *dst) {
    group = dispatch_group_create();
    dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      size_t plan[10] = {fd, offset, 160003584};
      Slice inputs[3] = {keys};
      error = gg_gather(plan, inputs, {dst, 65536}, 8192);
    });
  }

  bool join() {
    if (group) dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
    group = nil;
    return !error;
  }

  bool finish() {
    if (!first) return true;
    [first waitUntilCompleted];
    bool ok = first.status == MTLCommandBufferStatusCompleted;
    first = nil;
    return ok;
  }

  ~PleRead() { join(); finish(); }
};

struct Params {
  uint32_t n, pos, prev, k, m, x, y, mode, branch;
};
struct Step {
  Params p;
  size_t delta;
  id<MTLComputePipelineState> pipe, multi;
  id<MTLBuffer> buffers[3];
  size_t bufIdx[3], stateBytes;
  unsigned groups, threads, depth, count, op;
  uint8_t ggType;
  bool once, splitWide, features, recurrent, isRoutes, isExpert, isSharedProj,
      isPreparedQ8, isSoaQ8, isSoaExpert, isSoaDraft;
};
struct Kernel {
  NSString *name;
  unsigned groups, threads;
  size_t bytes[3];
};
static const Kernel kernels[] = {
    {@"q4_embed", 64, 128, {}},
    {@"q4_single", 0, 128, {}},
    {@"q4_expand", 0, 128, {}},
    {@"q4_contract", 0, 128, {}},
    {@"q4_single", 0, 128, {}},
    {@"q4_router", 64, 128, {256 * 2048 * 2}},
    {@"q4_top", 1, 32, {}},
    {@"q4_act", 4, 128, {}},
    {@"q4_act", 32, 128, {}},
    {@"q4_reduce", 16, 128, {}},
    {@"q4_norm", 4, 32, {16384}},
    {@"q4_low", 1, 256, {}},
    {@"q4_mix", 16, 128, {}},
    {@"q4_add", 64, 128, {}},
    {@"q4_conv", 64, 128, {65536, 1048576}},
    {@"q4_conv", 64, 128, {65536, 1048576}},
    {@"q4_l2", 32, 32, {64, 64}},
    {@"q4_delta", 1024, 128, {9 * 524288 * 4}},
    {@"q4_gate", 32, 32, {256}},
    {@"q4_ple", 4, 32, {16384, 16384, 16384}},
    {@"q4_rope", 18, 32, {512, 512, 2048 * 1024 * 4}},
    {@"q4_attention", 16, 256, {2048 * 1024 * 4}},
    {@"q4_best", 1, 256, {}},
    {@"q4_tap", 16, 128, {}},
    {@"q4_bf", 0, 128, {}},
    {@"q4_dn", 1, 32, {4096}},
    {@"q4_dc", 16, 128, {16384}},
    {@"q4_dc", 16, 128, {16384}},
    {@"q4_dr", 2, 32, {256, 4194304, 256}},
    {@"q4_dr", 18, 32, {256, 4194304, 256}},
    {@"q4_da", 16, 128, {4194304}},
    {@"q4_act", 48, 128, {}},
    {@"q4_candidates", 1, 256, {}},
    {@"q4_pair", 1, 32, {127139840, 127139840}},
    {@"q4_partials", 243, 256, {}}};
// Kernels compiled for one block size, indexed by its number of positions.
// A missing entry falls back to the kernels that test each row's bounds.
struct BlockPipes {
  id<MTLComputePipelineState> at[9] = {};
  void load(NSString *prefix) {
    for (unsigned n = 2; n <= 8 && !at[n]; ++n) {
      auto pipe = load_pipeline([prefix stringByAppendingFormat:@"%u", n]);
      if (pipe && pipe.threadExecutionWidth == 32 &&
          pipe.maxTotalThreadsPerThreadgroup >= 128)
        at[n] = pipe;
    }
  }
};
// Graph buffers outlive individual dispatches. Forks retain the source
// charge for shared weights and pay separately for private state.
struct GraphBudget {
  size_t process = 0, metal = 0, bytes = 0;
  std::shared_ptr<GraphBudget> parent;

  bool reserve(size_t n) {
    if (!process && !metal) return true;
    std::lock_guard<std::mutex> guard(resident_lock);
    size_t gpu = live_metal_bytes();
    if (!owned_can_add(n) || (process && (n > process || owned.used > process - n)) ||
        (metal && (n > metal || gpu > metal - n))) return false;
    owned.add(n);
    bytes += n;
    return true;
  }

  void release(size_t n) {
    if (!process && !metal) return;
    std::lock_guard<std::mutex> guard(resident_lock);
    owned.used -= n;
    bytes -= n;
  }
  ~GraphBudget() { if (bytes) release(bytes); }
};

struct Graph {
  std::shared_ptr<GraphBudget> budget = std::make_shared<GraphBudget>();
  id<MTLBuffer> allocate(size_t n) {
    if (!n || n > device.maxBufferLength || !budget->reserve(n)) return nil;
    auto b = [device newBufferWithLength:n options:MTLResourceStorageModeShared];
    if (!b) budget->release(n);
    return b;
  }

  std::weak_ptr<Graph> parentGraph;
  struct PendingPrefix {
    bool active = false;
    size_t pos = 0, n = 0;
  } pendingPrefix;
  struct PrefixSnap {
    std::vector<uint64_t> tokens;
    std::vector<uint8_t> data;
    uint64_t savedMs = 0, lastTick = 0;
    size_t bytes() const { return data.size() + tokens.size() * sizeof(uint64_t); }
  };
  std::vector<PrefixSnap> prefixSnaps;
  size_t prefixBytes = 0;
  uint64_t prefixTick = 0;

  bool reserveSnapMem(size_t n) {
    if (!n) return true;
    std::lock_guard<std::mutex> guard(resident_lock);
    if (!owned_can_add(n) ||
        (budget->process && (n > budget->process || owned.used > budget->process - n)))
      return false;
    owned.add(n);
    return true;
  }

  void releaseSnapMem(size_t n) {
    if (!n) return;
    std::lock_guard<std::mutex> guard(resident_lock);
    owned.used = owned.used >= n ? owned.used - n : 0;
  }

  void trimPrefixCache(size_t limit) {
    while (prefixBytes > limit && !prefixSnaps.empty()) {
      size_t victim = 0;
      for (size_t i = 1; i < prefixSnaps.size(); ++i)
        if (prefixSnaps[i].lastTick < prefixSnaps[victim].lastTick) victim = i;
      size_t b = prefixSnaps[victim].bytes();
      prefixBytes -= b;
      releaseSnapMem(b);
      prefixSnaps.erase(prefixSnaps.begin() + victim);
    }
  }

  id<MTLBuffer> traceBitmap = nil;
  id<MTLComputePipelineState> ggTraceRoutes = nil;
  size_t traceCalls = 0;
  float calScale = 0.52f;
  float lastPredRawMass = 0.f;

  void logPhase0Mem(const char *tag, size_t n, uint32_t gpuUs) {
    task_vm_info_data_t vm{};
    mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
    double footMiB = 0, intMiB = 0, extMiB = 0, compMiB = 0;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &cnt) == KERN_SUCCESS) {
      footMiB = double(vm.phys_footprint) / 1048576.0;
      intMiB = double(vm.internal) / 1048576.0;
      extMiB = double(vm.external) / 1048576.0;
      compMiB = double(vm.compressed) / 1048576.0;
    }
    int plevel = 0;
    size_t plen = sizeof(plevel);
    sysctlbyname("kern.memorystatus_vm_pressure_level", &plevel, &plen, nullptr, 0);
    fprintf(stderr,
            "PHASE0_MEM tag=%s n=%zu gpu_us=%u metal_alloc=%.1fMiB metal_rec=%.1fMiB "
            "phys=%.1fMiB int=%.1fMiB ext=%.1fMiB comp=%.1fMiB p=%d\n",
            tag, n, gpuUs, double(device.currentAllocatedSize) / 1048576.0,
            double(device.recommendedMaxWorkingSetSize) / 1048576.0,
            footMiB, intMiB, extMiB, compMiB, plevel);
  }

  void writeRouteTrace(uint8_t isPrefill, uint16_t n, uint32_t gpuUs) {
    const char *path = getenv("TINFOLD_TRACE_ROUTES");
    if (!path || !*path || !traceBitmap) return;
    FILE *f = fopen(path, "ab");
    if (!f) return;
    struct { uint8_t pre; uint8_t pad; uint16_t rows; uint32_t us; } hdr{isPrefill, 0, n, gpuUs};
    fwrite(&hdr, sizeof(hdr), 1, f);
    fwrite(traceBitmap.contents, 4, 320, f);
    fclose(f);
  }

  ~Graph() {
    if (prefixBytes) {
      releaseSnapMem(prefixBytes);
      prefixBytes = 0;
    }
  }

  struct DraftGeom {
    size_t width, kv_heads, ffn, vocab, max_tok, feat_stride, up_slot, planes, slot_stride, max_block;
    bool dense;
  };
  DraftGeom draftGeom() const {
    if (external == 6656) return {6656, 8, 19968, 202048, 202048, 33280, 13, 6, 131072, 16, true};
    if (external == 5120) return {5120, 8, 17408, 248320, 248077, 25600, 13, 6, 65536, 8, true};
    return {2048, 2, 6144, 248320, 248077, 10240, 11, 1, 65536, 8, false};
  }
  bool ensureDraftInput() {
    if (!draftInput) draftInput = allocate(16 * std::max<size_t>(25600, 5 * external) * 2);
    return draftInput != nil;
  }

  size_t prefixSnapSize(size_t pos) const {
    size_t total = 0;
    for (const auto &st : target) {
      if (st.op == 14 || st.op == 15) total += st.buffers[1].length;
      else if (st.op == 17) total += (st.buffers[0] ? st.buffers[0].length : st.stateBytes) / 9ull;
      else if (st.op == 20) total += pos * 1024ull * (st.p.mode ? 2ull : 4ull);
    }
    size_t heads = draftGeom().kv_heads;
    for (const auto &st : steps) {
      if (st.op == 28) {
        total += pos * heads * 256ull * 4ull;
      }
    }
    return total;
  }

  bool encodeSteps(id<MTLComputeCommandEncoder> enc, size_t pos, size_t n,
                   bool concurrent = false) {
    [enc setBuffer:work offset:0 atIndex:1];
    draftLastSrc = -1;
    uint32_t wMask = 0, rMask = 0;
    auto syncDraft = [&](uint32_t rm, uint32_t wm) {
      if (!concurrent) return;
      if ((wMask & (rm | wm)) != 0 || (rMask & wm) != 0) {
        [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
        wMask = 0; rMask = 0;
      }
      wMask |= wm; rMask |= rm;
    };
    for (size_t j = 0; j < steps.size(); ++j) {
      auto &st = steps[j];
      if (external == 2048 && st.op == 25 && useMpp && gg_mpp_available() &&
          j + 1 < steps.size() && steps[j + 1].op == 24 &&
          steps[j + 1].p.x == st.p.y && steps[j + 1].p.k == 2048) {
        if (!q4DnF16) q4DnF16 = load_pipeline(@"q4_dn_f16");
        if (!draftInput) draftInput = allocate(16 * std::max<size_t>(25600, 5 * external) * 2);
        if (q4DnF16 && draftInput) {
          syncDraft(0xFFFFFFFFu, (1u << st.p.y) | (1u << 25));
          st.p.branch = 0; st.p.n = unsigned(n); st.p.pos = unsigned(pos); st.p.prev = external;
          [enc setComputePipelineState:q4DnF16];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
          [enc setBuffer:draftInput offset:0 atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(st.groups, n, 1)
              threadsPerThreadgroup:MTLSizeMake(st.threads, 1, 1)];
          draftLastSrc = int(st.p.y);
          draftLastK = 2048;
          continue;
        }
      }
      if (external && st.op == 24) {
        unsigned src = (st.p.x == 21 && st.p.k > 10240) ? 24u : st.p.x;
        bool needStage = draftLastSrc != int(src) || draftLastK != st.p.k;
        syncDraft(needStage ? (1u << src) : (1u << 25),
                  (needStage ? (1u << 25) : 0u) | (1u << st.p.y));
        if (matrixDraft(enc, st, unsigned(n), concurrent)) {
          if (needStage) { wMask = 1u << st.p.y; rMask = 1u << 25; }
          continue;
        }
        if (st.isSoaDraft) return false;
      }
      syncDraft(0xFFFFFFFFu, 0xFFFFFFFFu);
      draftLastSrc = -1;
      st.p.branch = 0;
      st.p.n = unsigned(n);
      st.p.pos = unsigned(pos);
      st.p.prev = external;
      bool tile = st.multi && n > 1;
      bool full = tile && wide && n > 4;
      auto pipe = full ? wide : (tile ? st.multi : st.pipe);
      bool block = tile && n < 9 && exact.at[n];
      if (block)
        pipe = exact.at[n];
      else if (st.op == 24 && n < 9 && exactDraft.at[n])
        pipe = exactDraft.at[n];
      [enc setComputePipelineState:pipe];
      [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
      for (unsigned i = 0; i < st.count; ++i)
        [enc setBuffer:st.buffers[i] offset:(i ? 0 : st.delta) atIndex:2 + i];
      [enc dispatchThreadgroups:MTLSizeMake(
                                    st.groups,
                                    st.once
                                        ? 1
                                        : (full || block
                                               ? 1
                                               : (tile ? (n + 3) / 4 : n)),
                                    st.depth)
          threadsPerThreadgroup:MTLSizeMake(st.threads, 1, 1)];
    }
    return true;
  }

  // Draft embeddings occupy slot zero. Prefix RoPE uses slots 6 and 7,
  // while the projection and normalization steps declare both slots.
  bool prefixLeavesEmbedding() const {
    for (const auto &st : steps) {
      if (st.op == 28) continue;
      if ((st.op != 24 && st.op != 25) || !st.p.x || !st.p.y) return false;
    }
    return true;
  }

  bool writeDraftEmbeddings(Slice rows, size_t n) {
    if (pendingPrefix.active && !prefixLeavesEmbedding() && !flushPendingPrefix())
      return false;
    auto dst = (float *)work.contents;
    for (size_t j = 0; j < n; ++j)
      memcpy(dst + j * 8192, rows.data + j * external, external * sizeof(float));
    return true;
  }

  bool flushPendingPrefix() {
    if (!pendingPrefix.active) return true;
    size_t pos = pendingPrefix.pos, n = pendingPrefix.n;
    auto cb = [queue commandBuffer];
    auto enc = [cb computeCommandEncoder];
    if (!cb || !enc) return false;
    if (!encodeSteps(enc, pos, n)) {
      [enc endEncoding];
      return false;
    }
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return false;
    pendingPrefix.active = false;
    return true;
  }

  size_t savePrefix(size_t prev, const uint64_t *toks, size_t n,
                    size_t maxBytes, size_t maxEntry, uint64_t nowMs) {
    if (!ensureStateBuffers()) return 0;
    if (!flushPendingPrefix()) return 0;
    auto parent = parentGraph.lock();
    if (!parent || !n || n >= 2048 || !prev || prev > 8) return 0;
    size_t dataBytes = prefixSnapSize(n);
    size_t need = dataBytes + n * sizeof(uint64_t);
    size_t budgetLim = maxBytes;
    size_t cap = maxEntry && maxEntry < budgetLim ? maxEntry : budgetLim;
    if (!budgetLim || !dataBytes || need > cap) return 0;
    {
      std::lock_guard<std::mutex> plock(parent->lock);
      parent->trimPrefixCache(budgetLim);
      for (auto &sn : parent->prefixSnaps) {
        if (sn.tokens.size() == n &&
            memcmp(sn.tokens.data(), toks, n * sizeof(uint64_t)) == 0) {
          sn.savedMs = nowMs;
          sn.lastTick = ++parent->prefixTick;
          return 1;
        }
      }
      parent->trimPrefixCache(budgetLim > need ? budgetLim - need : 0);
      if (parent->prefixBytes + need > budgetLim) return 0;
    }
    if (!parent->reserveSnapMem(need)) return 0;
    std::vector<uint8_t> buf;
    std::vector<uint64_t> tokCopy;
    try {
      buf.resize(dataBytes);
      tokCopy.assign(toks, toks + n);
    } catch (const std::bad_alloc &) {
      parent->releaseSnapMem(need);
      return 0;
    }
    size_t off = 0;
    for (const auto &st : target) {
      if (st.op == 14 || st.op == 15) {
        size_t len = st.buffers[1].length;
        memcpy(buf.data() + off, st.buffers[1].contents, len);
        off += len;
      } else if (st.op == 17) {
        size_t slotBytes = st.buffers[0].length / 9ull;
        if ((prev + 1) * slotBytes > st.buffers[0].length) {
          parent->releaseSnapMem(need);
          return 0;
        }
        memcpy(buf.data() + off,
               (const uint8_t *)st.buffers[0].contents + prev * slotBytes,
               slotBytes);
        off += slotBytes;
      } else if (st.op == 20) {
        size_t len = n * 1024ull * (st.p.mode ? 2ull : 4ull);
        if (len > st.buffers[2].length) {
          parent->releaseSnapMem(need);
          return 0;
        }
        memcpy(buf.data() + off, st.buffers[2].contents, len);
        off += len;
      }
    }
    for (const auto &st : steps) {
      if (st.op == 28) {
        size_t heads = (external == 5120 || external == 6656) ? 8 : 2;
        size_t len = n * heads * 256ull * 4ull;
        if (len > st.buffers[1].length) {
          parent->releaseSnapMem(need);
          return 0;
        }
        memcpy(buf.data() + off, st.buffers[1].contents, len);
        off += len;
      }
    }
    std::lock_guard<std::mutex> plock(parent->lock);
    for (auto &sn : parent->prefixSnaps) {
      if (sn.tokens.size() == n &&
          memcmp(sn.tokens.data(), toks, n * sizeof(uint64_t)) == 0) {
        sn.savedMs = nowMs;
        sn.lastTick = ++parent->prefixTick;
        parent->releaseSnapMem(need);
        return 1;
      }
    }
    parent->trimPrefixCache(budgetLim > need ? budgetLim - need : 0);
    if (parent->prefixBytes + need > budgetLim) {
      parent->releaseSnapMem(need);
      return 0;
    }
    try {
      parent->prefixSnaps.reserve(parent->prefixSnaps.size() + 1);
    } catch (const std::bad_alloc &) {
      parent->releaseSnapMem(need);
      return 0;
    }
    PrefixSnap sn;
    sn.tokens = std::move(tokCopy);
    sn.data = std::move(buf);
    sn.savedMs = nowMs;
    sn.lastTick = ++parent->prefixTick;
    parent->prefixSnaps.push_back(std::move(sn));
    parent->prefixBytes += need;
    return 1;
  }

  size_t restorePrefix(const uint64_t *toks, size_t n, uint64_t nowMs,
                       uint64_t ttlMs) {
    if (!ensureStateBuffers()) return 0;
    pendingPrefix.active = false;
    auto parent = parentGraph.lock();
    if (!parent || n < 2) return 0;
    std::lock_guard<std::mutex> plock(parent->lock);
    if (ttlMs > 0) {
      for (size_t i = 0; i < parent->prefixSnaps.size();) {
        if (nowMs >= parent->prefixSnaps[i].savedMs &&
            nowMs - parent->prefixSnaps[i].savedMs > ttlMs) {
          size_t b = parent->prefixSnaps[i].bytes();
          parent->prefixBytes -= b;
          parent->releaseSnapMem(b);
          parent->prefixSnaps.erase(parent->prefixSnaps.begin() + i);
        } else {
          ++i;
        }
      }
    }
    size_t best = SIZE_MAX, bestLen = 0;
    for (size_t i = 0; i < parent->prefixSnaps.size(); ++i) {
      const auto &sn = parent->prefixSnaps[i];
      size_t m = sn.tokens.size();
      if (m == 0 || m >= n || m <= bestLen) continue;
      if (memcmp(sn.tokens.data(), toks, m * sizeof(uint64_t)) == 0) {
        best = i;
        bestLen = m;
      }
    }
    if (best == SIZE_MAX) return 0;
    auto &sn = parent->prefixSnaps[best];
    size_t need = prefixSnapSize(bestLen);
    if (sn.data.size() != need) return 0;
    size_t off = 0;
    for (auto &st : target) {
      if (st.op == 14 || st.op == 15) {
        size_t len = st.buffers[1].length;
        if (off + len > sn.data.size()) return 0;
        memcpy(st.buffers[1].contents, sn.data.data() + off, len);
        off += len;
      } else if (st.op == 17) {
        size_t slotBytes = st.buffers[0].length / 9ull;
        if (2 * slotBytes > st.buffers[0].length || off + slotBytes > sn.data.size())
          return 0;
        memcpy((uint8_t *)st.buffers[0].contents + slotBytes,
               sn.data.data() + off, slotBytes);
        off += slotBytes;
      } else if (st.op == 20) {
        size_t len = bestLen * 1024ull * (st.p.mode ? 2ull : 4ull);
        if (len > st.buffers[2].length || off + len > sn.data.size()) return 0;
        memcpy(st.buffers[2].contents, sn.data.data() + off, len);
        off += len;
      }
    }
    for (auto &st : steps) {
      if (st.op == 28) {
        size_t heads = (external == 5120 || external == 6656) ? 8 : 2;
        size_t len = bestLen * heads * 256ull * 4ull;
        if (len > st.buffers[1].length || off + len > sn.data.size()) return 0;
        memcpy(st.buffers[1].contents, sn.data.data() + off, len);
        off += len;
      }
    }
    sn.savedMs = nowMs;
    sn.lastTick = ++parent->prefixTick;
    return bestLen;
  }

  std::shared_ptr<DiskRowTable> tables[16];
  size_t bind(size_t head, size_t key) {
    if (head >= 16)
      return 1;
    std::lock_guard<std::mutex> guard(resident_lock);
    auto it = quant_matrices.find(key);
    if (it == quant_matrices.end() || !it->second.ready || !it->second.disk ||
        it->second.in_cols != 128 || it->second.out_rows > 16777216)
      return 1;
    tables[head] = it->second.disk;
    return 0;
  }

  // The graph owns the descriptors while dispatch_apply is running. No
  // global GPU or resident lock is held across positioned reads.
  bool gather(Slice rows, size_t n, float *a) {
    if (rows.len != n * 16)
      return false;
    size_t status[16] = {};
    auto result = status;
    for (auto &t : tables)
      if (!t)
        return false;
    dispatch_apply(16, DISPATCH_APPLY_AUTO, ^(size_t h) {
      size_t ids[8];
      float values[8 * 128];
      for (size_t j = 0; j < n; j++) {
        float v = rows.data[h * n + j];
        if (!(v >= 0 && v < 16777216)) {
          result[h] = 1;
          return;
        }
        ids[j] = size_t(v);
      }
      result[h] = stage_rows(*tables[h], ids, n, values);
      if (!result[h])
        for (size_t j = 0; j < n; j++)
          memcpy(a + 20 * 65536 + 8192 * j + 128 * h, values + 128 * j, 512);
    });
    for (auto rc : status)
      if (rc)
        return false;
    return true;
  }
  std::mutex lock;
  std::vector<id<MTLBuffer>> buffers{nil};
  std::vector<size_t> bufferSizes{0};
  id<MTLBuffer> work;
  id<MTLComputePipelineState> pipes[sizeof(kernels) / sizeof(Kernel)] = {};
  std::vector<Step> steps, proposal, target;
  bool bindingTarget = false;
  id<MTLComputePipelineState> ggPipes[31] = {};
  id<MTLComputePipelineState> ggCompactRoutes = nil;
  id<MTLComputePipelineState> ggTopCompact = nil;
  id<MTLComputePipelineState> ggDecodeExpertPipes[31] = {};
  id<MTLComputePipelineState> ggDecodeExpertGuPipes[31] = {};
  id<MTLComputePipelineState> ggDecodeExpertSoaMppPipes[31] = {};
  id<MTLComputePipelineState> ggDecodeExpertSoaMppGuPipes[31] = {};
  id<MTLComputePipelineState> ggDecodeExpertSoaMppUp64Pipes[31] = {};
  id<MTLComputePipelineState> ggDecodeExpertSoaMppUp32Pipes[31] = {};
  id<MTLComputePipelineState> ggDecodeExpertSoaMppDownSwiPipes[31] = {};
  id<MTLComputePipelineState> ggSharedGuP8 = nil;
  id<MTLComputePipelineState> ggSharedGu8 = nil;
  id<MTLComputePipelineState> ggGraph8R4 = nil;
  id<MTLComputePipelineState> ggGraphP8R4 = nil;
  id<MTLComputePipelineState> ggHeadArgmax8 = nil;
  id<MTLComputePipelineState> ggCastF16_2d = nil;
  id<MTLComputePipelineState> ggMppM8Soa8 = nil;
  id<MTLComputePipelineState> ggMppM8Soa8Qkvzab = nil;
  id<MTLComputePipelineState> ggMppM8Soa8Qkv = nil;
  id<MTLComputePipelineState> ggDraftGuF16 = nil, ggDraftGuF16_16 = nil, q4ActF16 = nil;
  id<MTLComputePipelineState> ggMppM8Soa8Sk = nil;
  id<MTLComputePipelineState> ggMppM8Soa8SkLowF16 = nil;
  id<MTLComputePipelineState> ggMppM8Soa8GuSk = nil;
  id<MTLComputePipelineState> ggMppM8Soa8GuSkF16 = nil;
  id<MTLComputePipelineState> ggMppM8Soa8MixF16 = nil;
  id<MTLComputePipelineState> ggHeadArgmaxSoa8 = nil;
  id<MTLBuffer> soaHalf = nil;
  id<MTLBuffer> soaHalf2 = nil;
  id<MTLComputePipelineState> q4ConvL2 = nil;
  id<MTLComputePipelineState> q4RouterMulti = nil;
  id<MTLComputePipelineState> q4ReduceAdd = nil;
  id<MTLComputePipelineState> q4ReduceAddNormF16 = nil;
  id<MTLComputePipelineState> q4AddNorm = nil;
  id<MTLComputePipelineState> q4AddNormF16 = nil;
  id<MTLComputePipelineState> q4NormF16 = nil;
  id<MTLComputePipelineState> q4LowF16 = nil;
  id<MTLComputePipelineState> q4MixF16 = nil;
  id<MTLComputePipelineState> q4GateF16 = nil;
  id<MTLComputePipelineState> q4AttentionF16 = nil;
  id<MTLComputePipelineState> q4DnF16 = nil, q4DcF16 = nil;
  id<MTLBuffer> decodeIndirect = nil;
#include "gguf-q4.h"
#include "gguf-prefill.h"
  bool drafting = false;
  bool useMpp = accel_mpp_enabled();
  // External GGUF targets supply the residual features and embeddings.
  unsigned external = 0;
  size_t headIndex = 0;

  bool ensureStateBuffers() {
    id<MTLBuffer> kvTarget = nil;
    for (auto &st : target) {
      if (st.op == 21) {
        if (kvTarget && !st.buffers[0]) st.buffers[0] = kvTarget;
        continue;
      }
      if (st.op != 14 && st.op != 15 && st.op != 17 && st.op != 20) continue;
      unsigned i = st.op == 17 ? 0 : st.op == 20 ? 2 : 1;
      if (!st.buffers[i]) {
        auto fresh = allocate(st.stateBytes);
        if (!fresh) return false;
        st.buffers[i] = fresh;
      }
      if (st.op == 20) kvTarget = st.buffers[i];
    }
    for (auto &prefix : steps) {
      if (prefix.op != 28 || prefix.buffers[1]) continue;
      auto kv = allocate(prefix.stateBytes);
      if (!kv) return false;
      prefix.buffers[1] = kv;
      size_t oldIdx = prefix.bufIdx[1];
      for (auto &st : proposal)
        for (unsigned j = 0; j < st.count; ++j)
          if (st.bufIdx[j] == oldIdx) st.buffers[j] = kv;
    }
    return true;
  }

  bool forkDraft(const Graph &source) {
    if (!source.external || !source.headIndex) return false;
    external = source.external;
    useMpp = source.useMpp;
    headIndex = source.headIndex;
    steps = source.steps;
    proposal = source.proposal;
    target = source.target;
    // Share packed mappings. Each stream needs its own convolution,
    // recurrent and attention histories, including the KV reader alias.
    id<MTLBuffer> kvTarget = nil;
    for (auto &st : target) {
      if (st.op == 21) {
        if (!kvTarget) return false;
        st.buffers[0] = kvTarget;
        continue;
      }
      if (st.op != 14 && st.op != 15 && st.op != 17 && st.op != 20) continue;
      unsigned i = st.op == 17 ? 0 : st.op == 20 ? 2 : 1;
      size_t sz = st.buffers[i] ? st.buffers[i].length : st.stateBytes;
      auto fresh = allocate(sz);
      if (!fresh) return false;
      st.buffers[i] = fresh;
      if (st.op == 20) kvTarget = fresh;
    }
    // The BF16 weights are read-only. K/V and work belong to one stream.
    for (auto &prefix : steps) {
      if (prefix.op != 28) continue;
      size_t sz = prefix.buffers[1] ? prefix.buffers[1].length : prefix.stateBytes;
      size_t oldIdx = prefix.bufIdx[1];
      auto kv = allocate(sz);
      if (!kv) return false;
      prefix.buffers[1] = kv;
      for (auto &st : proposal)
        for (unsigned j = 0; j < st.count; ++j)
          if (st.bufIdx[j] == oldIdx) st.buffers[j] = kv;
    }
    return true;
  }
  Step embedding{}, head{};
  id<MTLComputePipelineState> multi = load_pipeline(@"q4_multi");
  id<MTLComputePipelineState> wide = load_pipeline(@"q4_wide");
  BlockPipes exact, exactDraft;

  size_t upload(size_t len, size_t fd, size_t off, bool empty) {
    if (!len || len > device.maxBufferLength || off > INT64_MAX - len ||
        fd > INT_MAX)
      return 0;
    if (empty && external) {
      // Defer allocating mutable per-stream state until forkDraft().
      buffers.push_back(nil);
      bufferSizes.push_back(len);
      return buffers.size() - 1;
    }
    id<MTLBuffer> b = allocate(len);
    if (!b)
      return 0;
    if (!empty)
      for (size_t j = 0; j < len;) {
        ssize_t n = pread(int(fd), (char *)b.contents + j,
                          std::min<size_t>(len - j, 8388608), off + j);
        if (n < 0 && errno == EINTR)
          continue;
        if (n <= 0)
          return 0;
        j += n;
      }
    buffers.push_back(b);
    bufferSizes.push_back(len);
    return buffers.size() - 1;
  }

  size_t append(const size_t *d) {
    auto op = d[1], x = d[2], y = d[3], k = d[4], m = d[5];
    if (op == 37 && external == 2048) {
      bindingTarget = true;
      return 0;
    }
    if (bindingTarget && op >= 38 && op <= 41) return packedStep(d);
    if (op == 36 && steps.empty() && !drafting && (k == 2048 || k == 5120 || k == 6656)) {
      external = k;
      const auto dg_init = draftGeom();
      size_t need = (24 * dg_init.slot_stride + dg_init.max_block * 248320) * 4;
      if (!work || work.length < need) {
        work = allocate(need);
        if (!work) return 1;
      }
      return 0;
    }
    if (op == 35) {
      drafting = true;
      return 0;
    }
    if (drafting && (op == 0 || op == 4)) {
      if (external) {
        if (op) headIndex = proposal.size();
        return 0;
      }
      auto copy = op ? head : embedding;
      if (!copy.pipe)
        return 1;
      if (op) {
        copy.p.m = 32768;
        copy.groups = 4096;
      }
      proposal.push_back(copy);
      return 0;
    }
    const auto dg = draftGeom();
    if (op >= sizeof(kernels) / sizeof(Kernel) || x >= 23 || y >= 23 ||
        k > (external ? dg.feat_stride : 10240) || m > 248320)
      return 1;
    auto spec = kernels[op];
    unsigned mode = 0, depth = 1;
    if (op == 23 && x >= 5)
      return 1;
    if (dg.dense) {
      if (op == 25) spec.bytes[0] = 2 * dg.width;
      if (op == 26 || op == 27) {
        spec.bytes[0] = 8 * dg.width;
        spec.groups = dg.width / 128;
      }
      if (op == 28 || op == 29) {
        spec.groups = op == 28 ? dg.kv_heads : 40;
        spec.bytes[1] = 2048 * 2048 * 4;
      }
      if (op == 30) {
        spec.groups = 32;
        spec.bytes[0] = 2048 * 2048 * 4;
      }
      if (op == 31) spec.groups = dg.ffn / 128;
      if (op == 33) {
        spec.bytes[0] = dg.vocab * 512ull;
        spec.bytes[1] = dg.vocab * 512ull;
      }
    }
    if (op == 24) {
      if (!k || k % 128 || !m || m % 4 ||
          (m > 8192 && !(dg.dense && m == dg.ffn && (y == 10 || y == dg.up_slot))) ||
          (k > 8192 && !(x == 21 && k == dg.feat_stride) && !(dg.dense && x == 10 && k == dg.ffn)))
        return 1;
      spec.bytes[0] = 2 * k * m;
      spec.groups = m / 4;
    }
    if (op == 27)
      mode = 1;
    if (op <= 4) {
      if (k > 8192)
        return 1;
      if (!op) {
        k = 2048;
        m = 248320;
      }
      if (!k || !m || k % 256 || (op == 1 && m > 8192))
        return 1;
      if (op == 2 || op == 3) {
        if (op == 2 && (k != 2048 || m != 512))
          return 1;
        if (op == 3 && (k != 512 || m != 2048 || y != 12))
          return 1;
        depth = 8;
      }
      if (op == 4 && (k != 2048 || m != 248320))
        return 1;
      size_t total = k * m * (depth == 8 ? 256 : 1);
      spec.bytes[0] = total / 2;
      spec.bytes[1] = spec.bytes[2] = total / 32;
      if (op) {
        spec.groups = (m + 7) / 8;
        mode = op - 1;
      }
    }
    if (op == 14 || op == 15)
      mode = op == 14 ? 1 : 3;
    if (bindingTarget) {
      if (op < 5 || op > 34 || (op > 23 && op != 34)) return 1;
      if (op == 20 || op == 21) {
        if (k != 2 && k != 4) return 1;
        mode = k == 2;
        spec.bytes[op == 20 ? 2 : 0] = 2048 * 1024 * k;
      }
      k = 1; // F32 auxiliary parameters and tiled value heads.
      if (op == 5 && m == 1) {
        spec.groups = 1;
        spec.bytes[0] = 2048 * 2;
      }
      if (op == 17 && useMpp)
        spec.name = @"q4_delta_bf16";
      if (op == 5 || op == 10 || (op >= 14 && op <= 16) || op == 18 || op == 19 || op == 20)
        spec.bytes[0] *= 2;
      if (op == 16 || op == 19 || op == 20) spec.bytes[1] *= 2;
      if (op == 19) spec.bytes[2] *= 2;
    }
    if (!pipes[op])
      pipes[op] = load_pipeline(spec.name);
    if (!pipes[op])
      return 1;
    Step step{};
    step.op = op;
    step.pipe = pipes[op];
    if (op == 1 || op == 4) {
      step.multi = multi;
      exact.load(@"q4_exact");
    }
    if (op == 24 && !external)
      exactDraft.load(@"q4_bf");
    step.p = {0,           0,           0,           unsigned(k),
              unsigned(m), unsigned(x), unsigned(y), mode};
    step.groups = spec.groups;
    step.threads = spec.threads;
    step.depth = depth;
    step.recurrent = op == 17;
    step.once = op == 17 || op == 24 || op == 33;
    step.features = op >= 23 && op < 34 && !drafting;
    if (external && op == 32) {
      Step shards = step;
      shards.pipe = load_pipeline(@"q4_shortlist");
      if (!shards.pipe) return 1;
      shards.threads = 32;
      shards.groups = 256;
      proposal.push_back(shards);
    }
    if (external && op == 24) {
      if (!prepareDraft(step,d[7],spec.bytes[0])) return 1;
    } else for (unsigned i = 0; i < 3 && spec.bytes[i]; i++) {
      auto n = d[7 + i];
      size_t blen = n < buffers.size() ? (buffers[n] ? buffers[n].length : bufferSizes[n]) : 0;
      if (!n || n >= buffers.size() || blen != spec.bytes[i])
        return 1;
      step.buffers[i] = buffers[n];
      step.bufIdx[i] = n;
      if (!buffers[n])
        step.stateBytes = (op == 17 && useMpp) ? (blen / 2) : blen;
      step.count++;
    }
    const char *pairI8Env = getenv("TINFOLD_PAIR_I8");
    bool usePairI8 = !pairI8Env || pairI8Env[0] != '0';
    if (external == 2048 && op == 33 && useMpp && usePairI8 &&
        step.count == 2 && step.buffers[0] && step.buffers[1] &&
        step.bufIdx[0] != step.bufIdx[1] &&
        step.buffers[0].length == 248320ull * 512ull &&
        step.buffers[1].length == 248320ull * 512ull) {
      auto i8Pipe = load_pipeline(@"q4_pair_i8");
      if (i8Pipe) {
        constexpr size_t kRows = 248320, kRowBytes = 260, kNewBytes = kRows * kRowBytes;
        id<MTLBuffer> qbufs[2] = {allocate(kNewBytes), allocate(kNewBytes)};
        if (qbufs[0] && qbufs[1]) {
          for (int k = 0; k < 2; ++k) {
            const uint16_t *src = (const uint16_t *)step.buffers[k].contents;
            uint8_t *dst = (uint8_t *)qbufs[k].contents;
            dispatch_apply(kRows, DISPATCH_APPLY_AUTO, ^(size_t r) {
              const uint16_t *srow = src + r * 256;
              uint8_t *drow = dst + r * 260;
              float mx = 0.f;
              float vals[256];
              for (int j = 0; j < 256; ++j) {
                uint32_t bits = uint32_t(srow[j]) << 16;
                float v;
                memcpy(&v, &bits, 4);
                vals[j] = v;
                float a = fabsf(v);
                if (a > mx) mx = a;
              }
              float scale = mx > 0.f ? (mx / 127.f) : 0.f;
              float inv = scale > 0.f ? (127.f / mx) : 0.f;
              int8_t *dq = (int8_t *)drow;
              for (int j = 0; j < 256; ++j) {
                int qv = int(lrintf(vals[j] * inv));
                dq[j] = int8_t(qv < -127 ? -127 : (qv > 127 ? 127 : qv));
              }
              memcpy(drow + 256, &scale, 4);
            });
            size_t bIdx = step.bufIdx[k];
            size_t oldLen = buffers[bIdx].length;
            buffers[bIdx] = qbufs[k];
            budget->release(oldLen);
            step.buffers[k] = qbufs[k];
          }
          step.pipe = i8Pipe;
        } else {
          if (qbufs[0]) budget->release(kNewBytes);
          if (qbufs[1]) budget->release(kNewBytes);
        }
      }
    }
    if (op == 0)
      embedding = step;
    if (op == 4)
      head = step;
    (bindingTarget ? target : (drafting ? proposal : steps)).push_back(step);
    return 0;
  }

  // KV and convolution rows use absolute positions. Compact all accepted
  // physical rows in forward topological order (accepted[k] >= k).
  void commitPath(size_t pos, const size_t *rows, size_t keep) {
    bool needsMove = false;
    for (size_t k = 0; k < keep; ++k)
      if (rows[k] != k) { needsMove = true; break; }
    if (!needsMove) return;
    for (const auto &st : target) {
      bool kv = st.op == 20;
      if (!kv && st.op != 14 && st.op != 15) continue;
      auto buffer = st.buffers[kv ? 2 : 1];
      auto data = (char *)buffer.contents;
      size_t ring = kv ? 2048 : 32, stride = buffer.length / ring;
      for (size_t k = 0; k < keep; ++k) {
        if (rows[k] != k)
          memcpy(data + ((pos + k) % ring) * stride,
                 data + ((pos + rows[k]) % ring) * stride, stride);
      }
    }
  }

  static inline size_t treeParent(size_t branch, size_t n, size_t i) {
    if (i == 0) return 0;
    if (branch & 0x200000u) return (branch >> ((i - 1) * 3)) & 7u;
    if (branch && i + 1 == n) return branch - 1;
    return i - 1;
  }

  static bool validBranch(size_t branch, size_t n) {
    if (!branch) return true;
    if (branch & 0x200000u) {
      if (branch > 0x3FFFFFu) return false;
      for (size_t i = 1; i < n; ++i)
        if (treeParent(branch, n, i) >= i) return false;
      return true;
    }
    return branch < n - 1;
  }

  size_t run(const size_t *d, Slice *s, Slice out) {
    bool prefix = d[4] == 2, predict = d[4] == 3;
    bool routed = d[4] == 4;
    if (bool(external) != (prefix || predict || routed) || d[4] > 4) return 1;
    if (external && !ensureStateBuffers()) return 1;
    auto &list = routed ? target : ((d[4] && !prefix) ? proposal : steps);
    if (list.empty())
      return 1;
    size_t pos = d[1], n = s[0].len, prev = d[2];
    bool keyed = routed && d[7];
    if (keyed && (external != 2048 || d[3])) return 1;
    if (routed && n > 8 && n <= 256 && d[3] != 0 && !d[8]) {
      if (!flushPendingPrefix()) return 1;
      return runPrefill(d, s, out);
    }
    const auto dg_lim = draftGeom();
    if (!n || n > dg_lim.max_block || pos > 2048 - n || prev > 8 || out.len < n ||
        d[3] > list.size())
      return 1;
    size_t branch = routed ? d[8] : 0;
    if (branch && (!validBranch(branch, n) || d[3] || !d[5])) return 1;
    auto a = (float *)work.contents;
    QuantMatrix lm;
    PleRead ple;
    if (routed) {
      if (s[1].len != n*2048 || s[2].len != n*(keyed ? 32 : 2048) || out.len < n) return 1;
      if (!flushPendingPrefix()) return 1;
      releasePrefillScratch();
      if (keyed) ple.start(d[7] - 1, d[9], s[2], a + 20 * 65536);
      for (size_t t = 0; t < n; ++t) {
        for (size_t j = 0; j < 4; ++j)
          memcpy(a+t*8192+j*2048, s[1].data+t*2048, 8192);
        if (!keyed) memcpy(a+20*65536+t*8192,s[2].data+t*2048,8192);
      }
    } else if (prefix) {
      if (!flushPendingPrefix()) return 1;
      if (external == 2048 && s[1].len == 0 && !steps.empty()) {
        // Features are already in work + 21 * 65536 from verify().
        // d[8] carries either packed accepted rows (bit 31 set, 3 bits/row)
        // or a single swapped sibling row.
        if (d[8] & 0x80000000u) {
          for (size_t k = 0; k < n && k < 8; ++k) {
            size_t src = (d[8] >> (k * 3)) & 7u;
            if (src != k)
              memcpy(a + 21 * 65536 + k * 10240,
                     a + 21 * 65536 + src * 10240, 10240 * 4);
          }
        } else if (d[8] && d[8] < 8 && n > 0 && d[8] != n - 1) {
          memcpy(a + 21 * 65536 + (n - 1) * 10240,
                 a + 21 * 65536 + d[8] * 10240, 10240 * 4);
        }
        pendingPrefix = {true, pos, n};
        return 0;
      }
      const auto dg = draftGeom();
      if (s[1].len != n * 5 * external) return 1;
      if (pendingPrefix.active && !flushPendingPrefix()) return 1;
      memcpy(a + (dg.dense ? 24 : 21) * dg.slot_stride, s[1].data, s[1].len * 4);
      if (!steps.empty()) {
        pendingPrefix = {true, pos, n};
        return 0;
      }
    } else if (predict) {
      const auto dg = draftGeom();
      if (s[1].len != n * external || !headIndex || headIndex >= list.size()) return 1;
      if (!writeDraftEmbeddings(s[1], n)) return 1;
      std::lock_guard<std::mutex> guard(resident_lock);
      auto it = quant_matrices.find(d[7]);
      if (it == quant_matrices.end() || !it->second.gg_type ||
          it->second.in_cols != external || it->second.out_rows != dg.vocab ||
          it->second.segs.empty() || !gg_ensure_metal(it->second)) return 1;
      // Retain the Metal segment only. Copying an owning QuantMatrix
      // would subtract the target head from the budget on every draw.
      lm.gg_type = it->second.gg_type;
      lm.in_cols = external;
      lm.out_rows = dg.vocab;
      lm.w_row_bytes = it->second.w_row_bytes;
      lm.segs.push_back(it->second.segs.front());
    }
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!d[4] && !gather(s[1], n, a))
      return 6;
    const uint64_t gathered = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const auto dg_run = draftGeom();
    for (size_t j = 0; j < n; j++) {
      float token = s[0].data[j];
      if (!(token >= 0 && token < dg_run.vocab))
        return 1;
      a[23 * dg_run.slot_stride + 8192 * j] = token;
    }
    if (predict) a[23 * dg_run.slot_stride + 3] = calScale;
    bool compactDecode = routed;
    if (compactDecode && !decodeIndirect) {
      decodeIndirect = allocate(160);
      if (decodeIndirect) memset(decodeIndirect.contents, 0, 160);
    }
    if (compactDecode && !ggCompactRoutes)
      ggCompactRoutes = load_pipeline(@"gg_routes_compact");
    if (compactDecode) {
      compactDecode = decodeIndirect && ggCompactRoutes;
      for (size_t j = 0; compactDecode && j < list.size() - d[3]; ++j) {
        const auto &st = list[j];
        if (!st.isExpert) continue;
        auto &dp = ggDecodeExpertPipes[st.ggType];
        if (!dp)
          dp = load_pipeline(
              [NSString stringWithFormat:@"gg_decode_expert_%u", st.ggType]);
        if (!dp) compactDecode = false;
      }
    }
    const char *tracePath = routed ? getenv("TINFOLD_TRACE_ROUTES") : nullptr;
    bool traceOn = tracePath && *tracePath;
    if (traceOn) {
      if (!traceBitmap) traceBitmap = allocate(320 * 4);
      if (!ggTraceRoutes) ggTraceRoutes = load_pipeline(@"gg_trace_routes");
      if (traceBitmap && ggTraceRoutes) memset(traceBitmap.contents, 0, 320 * 4);
      else traceOn = false;
    }
    const char *splitEnv = routed ? getenv("TINFOLD_TEST_SPLIT_SYNC") : nullptr;
    bool splitSync = splitEnv && splitEnv[0] == '1';
    if (splitSync && !ple.join()) return 1;
    unsigned routeLayer = 0;
    const uint64_t tDispatch0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

    auto cb = [queue commandBuffer];
    bool useConc = (routed || predict) && !splitSync;
    auto enc = useConc
        ? [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent]
        : [cb computeCommandEncoder];
    if (!enc) return 1;
    if (predict && pendingPrefix.active) {
      if (!encodeSteps(enc, pendingPrefix.pos, pendingPrefix.n, true)) {
        [enc endEncoding];
        return 1;
      }
      pendingPrefix.active = false;
      [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
    }
    [enc setBuffer:work offset:0 atIndex:1];
    int lastCastSlot = -1;
    unsigned lastCastK = 0;
    draftLastSrc = -1;
    uint32_t writtenMask = 0, readMask = 0;
    uint32_t halfBit = 1u << 25;
    uint32_t halfBit2 = 1u << 27;
    constexpr uint32_t kBitInd = 1u << 26;
    constexpr uint32_t kBitAll = 0xFFFFFFFFu;
    auto syncFor = [&](uint32_t rMask, uint32_t wMask) {
      if (useConc) {
        if ((writtenMask & (rMask | wMask)) != 0 || (readMask & wMask) != 0) {
          [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
          writtenMask = 0;
          readMask = 0;
        }
        writtenMask |= wMask;
        readMask |= rMask;
      }
      if (lastCastSlot >= 0 &&
          (wMask & (halfBit | (1u << unsigned(lastCastSlot)))) != 0)
        lastCastSlot = -1;
    };
    bool useFusedF16 = routed && gg_mpp_available() && useMpp;
    if (useFusedF16 && !soaHalf) soaHalf = allocate(8 * 8192 * 2);
    if (useFusedF16 && !soaHalf2) soaHalf2 = allocate(8 * 8192 * 2);
    id<MTLBuffer> curHalf = soaHalf, altHalf = soaHalf2;
    bool routesCompacted = false;
    bool pendingTopCompact = false;
    Params pendingTopP{};
    const char *concGuEnv = routed ? getenv("TINFOLD_CONC_GU") : nullptr;
    bool useConcGu = routed && useConc && (!concGuEnv || concGuEnv[0] != '0');
    const char *up32Env = routed ? getenv("TINFOLD_UP32") : nullptr;
    bool useUp32 = useConcGu && (!up32Env || up32Env[0] != '0');
    for (size_t j = 0; j < list.size() - d[3]; j++) {
      auto &st = list[j];
      if (st.features && !d[5])
        continue;
      // Layer zero never touches slot 20. Submit it only if the PLE
      // gather is still pending at the first key projection. The same
      // queue orders the dependent buffer after this one.
      if (ple.group && !ple.first && st.isSharedProj && st.p.x == 20 &&
          dispatch_group_wait(ple.group, DISPATCH_TIME_NOW) != 0) {
        [enc endEncoding];
        ple.first = cb;
        [cb commit];
        cb = [queue commandBuffer];
        enc = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
        if (!enc) return 1;
        [enc setBuffer:work offset:0 atIndex:1];
        readMask = writtenMask = 0;
      }
      if (predict && j == headIndex) {
        // Project Latin/code and control rows together across positions.
        // The anchor has no candidate. Skip its embedding and scores.
        syncFor(kBitAll, kBitAll);
        int dh = n > 1 ? draftHead(enc, lm, n - 1, useConc) : 1;
        if (!dh) return 1;
        [enc setBuffer:work offset:0 atIndex:1];
        if (dh == 2 && st.op == 32 && st.groups == 256)
          continue;
      }
      // Dynamic convolution feeds Q/K/V from slot 3. Like draft norm,
      // it can stage its output while the FP32 value is still in registers.
      bool conv = st.op == 26;
      unsigned dst = conv ? 3u : st.p.y;
      if (predict && (conv || st.op == 25) && useMpp && gg_mpp_available() &&
          j + 1 < list.size() - d[3] && list[j + 1].op == 24 &&
          list[j + 1].p.x == dst && list[j + 1].p.k == external) {
        auto &stage = conv ? q4DcF16 : q4DnF16;
        if (!stage) stage = load_pipeline(conv ? @"q4_dc_f16" : @"q4_dn_f16");
        if (!draftInput) draftInput = allocate(16 * std::max<size_t>(25600, 5 * external) * 2);
        if (stage && draftInput) {
          syncFor(kBitAll, (1u << dst) | halfBit);
          st.p.branch = branch; st.p.n = n; st.p.pos = pos; st.p.prev = external;
          [enc setComputePipelineState:stage];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
          [enc setBuffer:draftInput offset:0 atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(st.groups, n, 1)
              threadsPerThreadgroup:MTLSizeMake(st.threads, 1, 1)];
          draftLastSrc = int(dst);
          draftLastK = external;
          continue;
        }
      }
      // Dense FFN rows span three work slots. Stage eight input rows,
      // then put the fused activation in the unused tail of draftInput.
      unsigned ffn = unsigned(dg_run.ffn);
      unsigned upSlot = unsigned(dg_run.up_slot);
      if (predict && st.op == 24 && st.isSoaDraft &&
          st.p.y == 10 && st.p.k == external && st.p.m == ffn &&
          j + 3 < list.size() - d[3] &&
          list[j + 1].op == 24 && list[j + 1].isSoaDraft && list[j + 1].p.y == upSlot &&
          list[j + 1].p.k == external && list[j + 1].p.m == ffn && list[j + 1].p.x == st.p.x &&
          list[j + 2].op == 31 &&
          list[j + 3].op == 24 && list[j + 3].isSoaDraft && list[j + 3].p.x == 10 &&
          list[j + 3].p.k == ffn && list[j + 3].p.m == external &&
          useMpp && gg_mpp_available() && n <= 8 &&
          draftLastSrc == int(st.p.x) && draftLastK == external && draftInput) {
        if (!ggDraftGuF16) ggDraftGuF16 = load_pipeline(@"gg_draft_matrix_m8_soa_gu_f16");
        static auto project8Soa = load_pipeline(@"gg_draft_matrix_m8_soa");
        auto guPipe = ggDraftGuF16;
        auto dnPipe = project8Soa;
        if (guPipe && dnPipe) {
          auto &stU = list[j + 1];
          auto &stDn = list[j + 3];
          syncFor(halfBit, halfBit2);
          uint32_t gshape[] = {unsigned(external), ffn, unsigned(n), 8192u};
          size_t offset = (n <= 8 ? 8 : 16) * external * sizeof(uint16_t);
          [enc setComputePipelineState:guPipe];
          [enc setBuffer:st.buffers[0] offset:0 atIndex:0];
          [enc setBuffer:stU.buffers[0] offset:0 atIndex:1];
          [enc setBuffer:draftInput offset:0 atIndex:2];
          [enc setBuffer:draftInput offset:offset atIndex:3];
          [enc setBytes:gshape length:sizeof(gshape) atIndex:4];
          [enc dispatchThreadgroups:MTLSizeMake(ffn / 32, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          syncFor(halfBit2, 1u << stDn.p.y);
          uint32_t dshape[] = {ffn, stDn.p.m, unsigned(n), std::max(8192u, stDn.p.m)};
          [enc setComputePipelineState:dnPipe];
          [enc setBuffer:stDn.buffers[0] offset:0 atIndex:0];
          [enc setBuffer:draftInput offset:offset atIndex:1];
          [enc setBuffer:work offset:size_t(stDn.p.y) * dg_run.slot_stride * 4 atIndex:2];
          [enc setBytes:dshape length:sizeof(dshape) atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(stDn.p.m / 32, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          [enc setBuffer:work offset:0 atIndex:1];
          draftLastSrc = -1;
          j += 3;
          continue;
        }
      }
      if (predict && st.op == 31 && dg_run.dense && useMpp && gg_mpp_available() &&
          j + 1 < list.size() - d[3] && list[j + 1].op == 24 &&
          list[j + 1].p.x == 10 && list[j + 1].p.k == ffn && ensureDraftInput()) {
        if (!q4ActF16) q4ActF16 = load_pipeline(@"q4_act_f16");
        if (q4ActF16) {
          syncFor((1u << 10) | (1u << upSlot), halfBit);
          st.p.branch = branch; st.p.n = n; st.p.pos = pos; st.p.prev = external;
          [enc setComputePipelineState:q4ActF16];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:draftInput offset:0 atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake(st.groups, n, 1)
              threadsPerThreadgroup:MTLSizeMake(st.threads, 1, 1)];
          draftLastSrc = 10;
          draftLastK = ffn;
          continue;
        }
      }
      if (external && st.op == 24) {
        unsigned src = (st.p.x == 21 && st.p.k > 10240) ? 24u : st.p.x;
        bool needStage = draftLastSrc != int(src) || draftLastK != st.p.k;
        syncFor(needStage ? (1u << src) : halfBit,
                (needStage ? halfBit : 0u) | (1u << st.p.y));
        if (matrixDraft(enc, st, n, useConc)) {
          if (needStage) { writtenMask = 1u << st.p.y; readMask = halfBit; }
          continue;
        }
        if (st.isSoaDraft) return 1;
      }
      draftLastSrc = -1;
      st.p.branch = branch;
      st.p.n = n;
      st.p.pos = pos;
      st.p.prev = external && !routed ? external : prev;
      if (st.recurrent)
        st.p.mode = d[3] ? 1 : 0;
      if (compactDecode && !splitSync && st.op == 6) {
        if (!ggTopCompact) ggTopCompact = load_pipeline(@"gg_top_compact");
        if (ggTopCompact) {
          pendingTopCompact = true;
          pendingTopP = st.p;
          continue;
        }
      }
      if (compactDecode && st.isRoutes) {
        if (pendingTopCompact) {
          syncFor(1u << 18, (1u << 18) | (1u << 19) | kBitInd);
          [enc setComputePipelineState:ggTopCompact];
          [enc setBytes:&pendingTopP length:sizeof(Params) atIndex:0];
          [enc setBuffer:decodeIndirect offset:0 atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          pendingTopCompact = false;
          routesCompacted = true;
        }
        if (!routesCompacted) {
          syncFor(1u << 19, (1u << 18) | kBitInd);
          [enc setComputePipelineState:ggCompactRoutes];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:decodeIndirect offset:0 atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        }
        routesCompacted = false;
        if (traceOn && routeLayer < 40) {
          syncFor(1u << 19, 0);
          Params tp = st.p;
          tp.x = routeLayer;
          tp.k = 65536;
          [enc setComputePipelineState:ggTraceRoutes];
          [enc setBytes:&tp length:sizeof(Params) atIndex:0];
          [enc setBuffer:traceBitmap offset:0 atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        }
        routeLayer++;
        if (splitSync) {
          [enc endEncoding];
          [cb commit];
          [cb waitUntilCompleted];
          if (cb.status != MTLCommandBufferStatusCompleted) return 1;
          cb = [queue commandBuffer];
          enc = [cb computeCommandEncoder];
          [enc setBuffer:work offset:0 atIndex:1];
        }
        continue;
      }
      if (compactDecode && st.isExpert) {
        if (st.isSoaExpert) {
          if (useConcGu && st.p.mode == 2 && st.p.y == 10 &&
              j + 3 < list.size() - d[3] &&
              list[j + 1].isExpert && list[j + 1].isSoaExpert &&
              list[j + 1].p.mode == 2 && list[j + 1].p.y == 11 &&
              list[j + 2].op == 8 &&
              list[j + 3].isExpert && list[j + 3].isSoaExpert &&
              list[j + 3].p.mode == 3) {
            auto &gp = useUp32 ? ggDecodeExpertSoaMppUp32Pipes[st.ggType]
                               : ggDecodeExpertSoaMppUp64Pipes[st.ggType];
            if (!gp)
              gp = load_pipeline([NSString
                  stringWithFormat:(useUp32 ? @"gg_decode_expert_soa_mpp_up32_%u"
                                            : @"gg_decode_expert_soa_mpp_up64_%u"),
                                   st.ggType]);
            auto &up = useUp32 ? ggDecodeExpertSoaMppUp32Pipes[list[j + 1].ggType]
                               : ggDecodeExpertSoaMppUp64Pipes[list[j + 1].ggType];
            if (!up)
              up = load_pipeline([NSString
                  stringWithFormat:(useUp32 ? @"gg_decode_expert_soa_mpp_up32_%u"
                                            : @"gg_decode_expert_soa_mpp_up64_%u"),
                                   list[j + 1].ggType]);
            auto &dp = ggDecodeExpertSoaMppDownSwiPipes[list[j + 3].ggType];
            if (!dp)
              dp = load_pipeline([NSString
                  stringWithFormat:@"gg_decode_expert_soa_mpp_down_swi_%u", list[j + 3].ggType]);
            if (gp && up && dp && curHalf && lastCastSlot == 4 && lastCastK == 2048) {
              auto &stU = list[j + 1];
              auto &stD = list[j + 3];
              stU.p.branch = branch; stU.p.n = n; stU.p.pos = pos; stU.p.prev = prev;
              stD.p.branch = branch; stD.p.n = n; stD.p.pos = pos; stD.p.prev = prev;
              // Grid 5 contains route pairs. The 64-thread fallback uses whole experts.
              constexpr NSUInteger pairGrid = 5 * 16;
              auto project = [&](Step &step, id<MTLComputePipelineState> pipe) {
                syncFor(halfBit | (1u << 18) | kBitInd, 1u << step.p.y);
                [enc setComputePipelineState:pipe];
                [enc setBytes:&step.p length:sizeof(Params) atIndex:0];
                [enc setBuffer:step.buffers[0] offset:step.delta atIndex:2];
                [enc setBuffer:curHalf offset:0 atIndex:3];
                [enc dispatchThreadgroupsWithIndirectBuffer:decodeIndirect
                                       indirectBufferOffset:(useUp32 ? pairGrid : 64)
                                      threadsPerThreadgroup:MTLSizeMake(useUp32 ? 32 : 64, 1, 1)];
              };
              project(st, gp);
              project(stU, up);
              syncFor((1u << 10) | (1u << 11) | (1u << 18) | kBitInd, 1u << 12);
              [enc setComputePipelineState:dp];
              [enc setBytes:&stD.p length:sizeof(Params) atIndex:0];
              [enc setBuffer:stD.buffers[0] offset:stD.delta atIndex:2];
              [enc dispatchThreadgroupsWithIndirectBuffer:decodeIndirect
                                     indirectBufferOffset:pairGrid
                                    threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
              j += 3;
              continue;
            }
          }
          if (st.p.mode == 2 && st.p.y == 10 && j + 2 < list.size() - d[3] &&
              list[j + 1].isExpert && list[j + 1].isSoaExpert &&
              list[j + 1].p.mode == 2 && list[j + 1].p.y == 11 &&
              list[j + 1].ggType == st.ggType && list[j + 2].op == 8) {
            auto &gup = ggDecodeExpertSoaMppGuPipes[st.ggType];
            if (!gup)
              gup = load_pipeline([NSString
                  stringWithFormat:@"gg_decode_expert_soa_mpp_gu_%u", st.ggType]);
            if (gup) {
              syncFor((1u << 4) | (1u << 18) | kBitInd, 1u << 10);
              [enc setComputePipelineState:gup];
              [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
              [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
              [enc setBuffer:list[j + 1].buffers[0]
                      offset:list[j + 1].delta
                     atIndex:3];
              [enc dispatchThreadgroupsWithIndirectBuffer:decodeIndirect
                                     indirectBufferOffset:64
                                    threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
              j += 2;
              continue;
            }
          }
          auto &mp = ggDecodeExpertSoaMppPipes[st.ggType];
          if (!mp)
            mp = load_pipeline([NSString
                stringWithFormat:@"gg_decode_expert_soa_mpp_%u", st.ggType]);
          if (mp) {
            uint32_t rm = (st.p.mode == 3 ? (1u << 10) : (1u << 4)) | (1u << 18) | kBitInd;
            uint32_t wm = 1u << (st.p.mode == 3 ? 12u : st.p.y);
            syncFor(rm, wm);
            [enc setComputePipelineState:mp];
            [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
            [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
            [enc dispatchThreadgroupsWithIndirectBuffer:decodeIndirect
                                   indirectBufferOffset:(st.p.mode == 3 ? 48 : 32)
                                  threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
            continue;
          }
          return 1;
        }
        if (st.p.mode == 2 && st.p.y == 10 && j + 2 < list.size() - d[3] &&
            list[j + 1].isExpert && list[j + 1].p.mode == 2 &&
            list[j + 1].p.y == 11 && list[j + 1].ggType == st.ggType &&
            list[j + 2].op == 8 &&
            (st.ggType == 12 || st.ggType == 13 || st.ggType == 23)) {
          auto &gup = ggDecodeExpertGuPipes[st.ggType];
          if (!gup)
            gup = load_pipeline([NSString
                stringWithFormat:@"gg_decode_expert_gu_%u", st.ggType]);
          if (gup) {
            syncFor((1u << 4) | (1u << 18) | kBitInd, 1u << 10);
            [enc setComputePipelineState:gup];
            [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
            [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
            [enc setBuffer:list[j + 1].buffers[0]
                    offset:list[j + 1].delta
                   atIndex:3];
            [enc dispatchThreadgroupsWithIndirectBuffer:decodeIndirect
                                   indirectBufferOffset:0
                                  threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
            j += 2;
            continue;
          }
        }
        syncFor((st.p.mode == 3 ? (1u << 10) : (1u << 4)) | (1u << 18) | kBitInd,
                1u << (st.p.mode == 3 ? 12u : st.p.y));
        [enc setComputePipelineState:ggDecodeExpertPipes[st.ggType]];
        [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
        [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
        [enc dispatchThreadgroupsWithIndirectBuffer:decodeIndirect
                               indirectBufferOffset:(st.p.mode == 3 ? 16 : 0)
                              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
        continue;
      }
      if (routed && st.op == 5 && st.p.m != 1 && n >= 2) {
        if (!q4RouterMulti)
          q4RouterMulti = load_pipeline(@"q4_router_multi");
        if (q4RouterMulti) {
          syncFor(1u << 4, 1u << 18);
          [enc setComputePipelineState:q4RouterMulti];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake(64, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          continue;
        }
      }
      if (routed && st.op == 9 &&
          j + 1 < list.size() - d[3] && list[j + 1].op == 13) {
        if (useFusedF16 && curHalf && j + 3 < list.size() - d[3] &&
            list[j + 2].op == 10 && list[j + 3].isSoaQ8 &&
            list[j + 3].p.x == 1 && list[j + 3].p.k == 8192) {
          if (!q4ReduceAddNormF16)
            q4ReduceAddNormF16 = load_pipeline(@"q4_reduce_add_norm_f16");
          if (q4ReduceAddNormF16) {
            auto &nrm = list[j + 2];
            nrm.p.branch = branch; nrm.p.n = n; nrm.p.pos = pos; nrm.p.prev = prev;
            syncFor((1u << 0) | (1u << 2) | (1u << 12) | (1u << 14) | (1u << 15) | (1u << 19),
                    (1u << 0) | (1u << 1) | halfBit);
            [enc setComputePipelineState:q4ReduceAddNormF16];
            [enc setBytes:&nrm.p length:sizeof(Params) atIndex:0];
            [enc setBuffer:nrm.buffers[0] offset:nrm.delta atIndex:2];
            [enc setBuffer:curHalf offset:0 atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(4, 8, 1)
                threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
            lastCastSlot = 1; lastCastK = 8192;
            j += 2;
            continue;
          }
        }
        if (!q4ReduceAdd)
          q4ReduceAdd = load_pipeline(@"q4_reduce_add");
        if (q4ReduceAdd) {
          syncFor((1u << 0) | (1u << 2) | (1u << 12) | (1u << 14) | (1u << 15) | (1u << 19), 1u << 0);
          [enc setComputePipelineState:q4ReduceAdd];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc dispatchThreadgroups:MTLSizeMake(16, n, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          j += 1;
          continue;
        }
      }
      if (routed && st.op == 14 && st.p.mode == 1 &&
          j + 1 < list.size() - d[3] && list[j + 1].op == 16) {
        if (!q4ConvL2) q4ConvL2 = load_pipeline(@"q4_conv_l2");
        if (q4ConvL2) {
          auto &l2 = list[j + 1];
          syncFor((1u << 5) | (1u << 8) | (1u << 16), (1u << 6) | (1u << 8) | (1u << 16));
          [enc setComputePipelineState:q4ConvL2];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
          [enc setBuffer:st.buffers[1] offset:0 atIndex:3];
          [enc setBuffer:l2.buffers[0] offset:l2.delta atIndex:4];
          [enc setBuffer:l2.buffers[1] offset:0 atIndex:5];
          [enc dispatchThreadgroups:MTLSizeMake(64, n, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          j += 1;
          continue;
        }
      }
      if (routed && st.op == 13 &&
          j + 1 < list.size() - d[3] && list[j + 1].op == 10) {
        auto &nxt = list[j + 1];
        nxt.p.branch = branch; nxt.p.n = n; nxt.p.pos = pos; nxt.p.prev = prev;
        if (useFusedF16 && curHalf && j + 2 < list.size() - d[3] &&
            list[j + 2].isSoaQ8 && list[j + 2].p.x == 1 && list[j + 2].p.k == 8192) {
          if (!q4AddNormF16) q4AddNormF16 = load_pipeline(@"q4_add_norm_f16");
          if (q4AddNormF16) {
            syncFor((1u << 0) | (1u << 2) | (1u << 9), (1u << 0) | (1u << 1) | halfBit);
            [enc setComputePipelineState:q4AddNormF16];
            [enc setBytes:&nxt.p length:sizeof(Params) atIndex:0];
            [enc setBuffer:nxt.buffers[0] offset:nxt.delta atIndex:2];
            [enc setBuffer:curHalf offset:0 atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(4, 8, 1)
                threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
            lastCastSlot = 1; lastCastK = 8192;
            j += 1;
            continue;
          }
        }
        if (!q4AddNorm)
          q4AddNorm = load_pipeline(@"q4_add_norm");
        if (q4AddNorm) {
          syncFor((1u << 0) | (1u << 2) | (1u << 9), (1u << 0) | (1u << 1));
          [enc setComputePipelineState:q4AddNorm];
          [enc setBytes:&nxt.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:nxt.buffers[0] offset:nxt.delta atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake(4, n, 1)
              threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
          j += 1;
          continue;
        }
      }
      if (useFusedF16 && curHalf && st.op == 10 && j + 1 < list.size() - d[3] &&
          list[j + 1].isSoaQ8 && list[j + 1].p.x == 1 && list[j + 1].p.k == 8192) {
        if (!q4NormF16) q4NormF16 = load_pipeline(@"q4_norm_f16");
        if (q4NormF16) {
          syncFor(1u << 0, (1u << 1) | halfBit);
          [enc setComputePipelineState:q4NormF16];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
          [enc setBuffer:curHalf offset:0 atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(4, 8, 1)
              threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
          lastCastSlot = 1; lastCastK = 8192;
          continue;
        }
      }
      if (useFusedF16 && curHalf && st.op == 11 && j + 1 < list.size() - d[3] &&
          list[j + 1].isSoaQ8 && list[j + 1].p.x == 2 && list[j + 1].p.k == 256) {
        if (!q4LowF16) q4LowF16 = load_pipeline(@"q4_low_f16");
        if (q4LowF16) {
          syncFor(1u << 2, (1u << 2) | halfBit);
          [enc setComputePipelineState:q4LowF16];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:curHalf offset:0 atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake(1, 8, 1)
              threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          lastCastSlot = 2; lastCastK = 256;
          continue;
        }
      }
      if (useFusedF16 && curHalf && st.op == 18 && j + 1 < list.size() - d[3] &&
          list[j + 1].isSoaQ8 && list[j + 1].p.x == 17 && list[j + 1].p.k == 4096) {
        if (!q4GateF16) q4GateF16 = load_pipeline(@"q4_gate_f16");
        if (q4GateF16) {
          syncFor((1u << 17) | (1u << 7), halfBit);
          [enc setComputePipelineState:q4GateF16];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
          [enc setBuffer:curHalf offset:0 atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(32, 8, 1)
              threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
          lastCastSlot = 17; lastCastK = 4096;
          continue;
        }
      }
      if (useFusedF16 && curHalf && st.op == 21 && j + 1 < list.size() - d[3] &&
          list[j + 1].isSoaQ8 && list[j + 1].p.x == 17 && list[j + 1].p.k == 4096) {
        if (!q4AttentionF16) q4AttentionF16 = load_pipeline(@"q4_attention_f16");
        if (q4AttentionF16) {
          syncFor(1u << 5, halfBit);
          [enc setComputePipelineState:q4AttentionF16];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
          [enc setBuffer:curHalf offset:0 atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(16, 8, 1)
              threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          lastCastSlot = 17; lastCastK = 4096;
          continue;
        }
      }
      if (useFusedF16 && curHalf && st.op == 12) {
        if (!q4MixF16) q4MixF16 = load_pipeline(@"q4_mix_f16");
        if (q4MixF16) {
          syncFor((1u << 1) | (1u << 3), (1u << 4) | halfBit);
          [enc setComputePipelineState:q4MixF16];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:curHalf offset:0 atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake(16, 8, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          lastCastSlot = 4; lastCastK = 2048;
          continue;
        }
      }
      if (routed && st.isSoaQ8 && (st.isSharedProj || st.p.mode == 4)) {
        if (!curHalf) { soaHalf = allocate(8 * 8192 * 2); curHalf = soaHalf; }
        if (!ggCastF16_2d) ggCastF16_2d = load_pipeline(@"gg_cast_f16_2d");
        if (!ggMppM8Soa8) ggMppM8Soa8 = load_pipeline(@"gg_mpp_m8_soa8");
        if (!ggMppM8Soa8Sk) ggMppM8Soa8Sk = load_pipeline(@"gg_mpp_m8_soa8_sk");
        if (curHalf && ggCastF16_2d && ggMppM8Soa8 && ggMppM8Soa8Sk) {
          if (lastCastSlot != int(st.p.x) || lastCastK != st.p.k) {
            syncFor(1u << st.p.x, halfBit);
            uint32_t cshape[] = {st.p.k, unsigned(n), 8192u, 8u};
            [enc setComputePipelineState:ggCastF16_2d];
            [enc setBuffer:work offset:size_t(st.p.x) * 65536 * 4 atIndex:0];
            [enc setBuffer:curHalf offset:0 atIndex:1];
            [enc setBytes:cshape length:sizeof(cshape) atIndex:2];
            [enc dispatchThreadgroups:MTLSizeMake(((st.p.k / 4) + 63) / 64, 8, 1)
                threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            lastCastSlot = int(st.p.x);
            lastCastK = st.p.k;
          }
          if (st.isSharedProj && st.p.x == 4 && st.p.y == 5 && st.p.k == 2048 &&
              st.p.m == 8192 && j + 3 < list.size() - d[3] &&
              list[j + 1].isSoaQ8 && list[j + 1].p.y == 7 && list[j + 1].p.m == 4096 &&
              list[j + 2].isSoaQ8 && list[j + 2].p.y == 8 && list[j + 2].p.m == 32 &&
              list[j + 3].isSoaQ8 && list[j + 3].p.y == 16 && list[j + 3].p.m == 32) {
            if (!ggMppM8Soa8Qkvzab)
              ggMppM8Soa8Qkvzab = load_pipeline(@"gg_mpp_m8_soa8_qkvzab");
            if (ggMppM8Soa8Qkvzab) {
              syncFor(halfBit, (1u << 5) | (1u << 7) | (1u << 8) | (1u << 16));
              uint32_t shape[] = {2048u, 8192u, unsigned(n), 8192u};
              [enc setComputePipelineState:ggMppM8Soa8Qkvzab];
              [enc setBuffer:st.buffers[0] offset:st.delta atIndex:0];
              [enc setBuffer:list[j + 1].buffers[0] offset:list[j + 1].delta atIndex:1];
              [enc setBuffer:list[j + 2].buffers[0] offset:list[j + 2].delta atIndex:2];
              [enc setBuffer:list[j + 3].buffers[0] offset:list[j + 3].delta atIndex:3];
              [enc setBuffer:curHalf offset:0 atIndex:4];
              [enc setBuffer:work offset:0 atIndex:5];
              [enc setBytes:shape length:sizeof(shape) atIndex:6];
              [enc dispatchThreadgroups:MTLSizeMake(98, 1, 1)
                  threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
              [enc setBuffer:work offset:0 atIndex:1];
              j += 3;
              continue;
            }
          }
          if (st.isSharedProj && st.p.x == 4 && st.p.y == 5 && st.p.k == 2048 &&
              st.p.m == 8192 && j + 2 < list.size() - d[3] &&
              list[j + 1].isSoaQ8 && list[j + 1].p.y == 6 && list[j + 1].p.m == 512 &&
              list[j + 2].isSoaQ8 && list[j + 2].p.y == 7 && list[j + 2].p.m == 512) {
            if (!ggMppM8Soa8Qkv)
              ggMppM8Soa8Qkv = load_pipeline(@"gg_mpp_m8_soa8_qkv");
            if (ggMppM8Soa8Qkv) {
              syncFor(halfBit, (1u << 5) | (1u << 6) | (1u << 7));
              uint32_t shape[] = {2048u, 8192u, unsigned(n), 8192u};
              [enc setComputePipelineState:ggMppM8Soa8Qkv];
              [enc setBuffer:st.buffers[0] offset:st.delta atIndex:0];
              [enc setBuffer:list[j + 1].buffers[0] offset:list[j + 1].delta atIndex:1];
              [enc setBuffer:list[j + 2].buffers[0] offset:list[j + 2].delta atIndex:2];
              [enc setBuffer:curHalf offset:0 atIndex:3];
              [enc setBuffer:work offset:0 atIndex:4];
              [enc setBytes:shape length:sizeof(shape) atIndex:5];
              [enc dispatchThreadgroups:MTLSizeMake(72, 1, 1)
                  threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
              [enc setBuffer:work offset:0 atIndex:1];
              j += 2;
              continue;
            }
          }
          if (st.isSharedProj && altHalf && st.p.x == 2 && st.p.y == 3 &&
              st.p.k == 256 && st.p.m == 8192 &&
              j + 1 < list.size() - d[3] && list[j + 1].op == 12) {
            if (!ggMppM8Soa8MixF16)
              ggMppM8Soa8MixF16 = load_pipeline(@"gg_mpp_m8_soa8_mix_f16");
            if (ggMppM8Soa8MixF16) {
              syncFor(halfBit | (1u << 1), (1u << 4) | halfBit2);
              uint32_t mshape[] = {256u, 8192u, unsigned(n), 0u};
              [enc setComputePipelineState:ggMppM8Soa8MixF16];
              [enc setBuffer:st.buffers[0] offset:st.delta atIndex:0];
              [enc setBuffer:curHalf offset:0 atIndex:1];
              [enc setBuffer:work offset:0 atIndex:2];
              [enc setBuffer:altHalf offset:0 atIndex:3];
              [enc setBytes:mshape length:sizeof(mshape) atIndex:4];
              [enc dispatchThreadgroups:MTLSizeMake(64, 1, 1)
                  threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
              [enc setBuffer:work offset:0 atIndex:1];
              std::swap(curHalf, altHalf);
              std::swap(halfBit, halfBit2);
              lastCastSlot = 4; lastCastK = 2048;
              j += 1;
              continue;
            }
          }
          if (st.p.mode == 4 && out.len == n &&
              j + 1 < list.size() - d[3] && list[j + 1].op == 34) {
            if (!ggHeadArgmaxSoa8)
              ggHeadArgmaxSoa8 = load_pipeline(@"gg_head_argmax_soa8");
            if (ggHeadArgmaxSoa8) {
              syncFor(halfBit, 1u << 18);
              uint32_t hshape[] = {st.p.k, st.p.m, unsigned(n), 0u};
              [enc setComputePipelineState:ggHeadArgmaxSoa8];
              [enc setBuffer:st.buffers[0] offset:st.delta atIndex:0];
              [enc setBuffer:curHalf offset:0 atIndex:1];
              [enc setBuffer:work offset:0 atIndex:2];
              [enc setBytes:hshape length:sizeof(hshape) atIndex:3];
              [enc dispatchThreadgroups:MTLSizeMake(1944, 1, 1)
                  threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
              [enc setBuffer:work offset:0 atIndex:1];
              j += 1;
              continue;
            }
          }
          if (st.isSharedProj && st.p.y == 10 && j + 2 < list.size() - d[3] &&
              list[j + 1].isSharedProj && list[j + 1].isSoaQ8 &&
              list[j + 1].p.y == 11 && list[j + 1].p.x == st.p.x &&
              list[j + 1].p.k == st.p.k && list[j + 1].p.m == st.p.m &&
              list[j + 2].op == 7) {
            if (altHalf && j + 3 < list.size() - d[3] &&
                list[j + 3].isSharedProj && list[j + 3].isSoaQ8 &&
                list[j + 3].p.x == 10 && list[j + 3].p.k == st.p.m) {
              if (!ggMppM8Soa8GuSkF16)
                ggMppM8Soa8GuSkF16 = load_pipeline(@"gg_mpp_m8_soa8_gu_sk_f16");
              if (ggMppM8Soa8GuSkF16) {
                auto &stDn = list[j + 3];
                syncFor(halfBit, halfBit2);
                uint32_t gshape[] = {st.p.k, st.p.m, unsigned(n), 8192u};
                [enc setComputePipelineState:ggMppM8Soa8GuSkF16];
                [enc setBuffer:st.buffers[0] offset:st.delta atIndex:0];
                [enc setBuffer:list[j + 1].buffers[0]
                        offset:list[j + 1].delta
                       atIndex:1];
                [enc setBuffer:curHalf offset:0 atIndex:2];
                [enc setBuffer:altHalf offset:0 atIndex:3];
                [enc setBytes:gshape length:sizeof(gshape) atIndex:4];
                [enc dispatchThreadgroups:MTLSizeMake((st.p.m + 31) / 32, 1, 1)
                    threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
                syncFor(halfBit2, 1u << stDn.p.y);
                uint32_t dshape[] = {stDn.p.k, stDn.p.m, unsigned(n), 8192u};
                [enc setComputePipelineState:ggMppM8Soa8Sk];
                [enc setBuffer:stDn.buffers[0] offset:stDn.delta atIndex:0];
                [enc setBuffer:altHalf offset:0 atIndex:1];
                [enc setBuffer:work offset:size_t(stDn.p.y) * 65536 * 4 atIndex:2];
                [enc setBytes:dshape length:sizeof(dshape) atIndex:3];
                [enc dispatchThreadgroups:MTLSizeMake((stDn.p.m + 31) / 32, 1, 1)
                    threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
                [enc setBuffer:work offset:0 atIndex:1];
                if (pendingTopCompact) {
                  syncFor(1u << 18, (1u << 18) | (1u << 19) | kBitInd);
                  [enc setComputePipelineState:ggTopCompact];
                  [enc setBytes:&pendingTopP length:sizeof(Params) atIndex:0];
                  [enc setBuffer:decodeIndirect offset:0 atIndex:2];
                  [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                      threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                  pendingTopCompact = false;
                  routesCompacted = true;
                }
                j += 3;
                continue;
              }
            }
            if (!ggMppM8Soa8GuSk)
              ggMppM8Soa8GuSk = load_pipeline(@"gg_mpp_m8_soa8_gu_sk");
            if (ggMppM8Soa8GuSk) {
              syncFor(halfBit, 1u << 10);
              uint32_t gshape[] = {st.p.k, st.p.m, unsigned(n), 8192u};
              [enc setComputePipelineState:ggMppM8Soa8GuSk];
              [enc setBuffer:st.buffers[0] offset:st.delta atIndex:0];
              [enc setBuffer:list[j + 1].buffers[0]
                      offset:list[j + 1].delta
                     atIndex:1];
              [enc setBuffer:curHalf offset:0 atIndex:2];
              [enc setBuffer:work offset:size_t(st.p.y) * 65536 * 4 atIndex:3];
              [enc setBytes:gshape length:sizeof(gshape) atIndex:4];
              [enc dispatchThreadgroups:MTLSizeMake((st.p.m + 31) / 32, 1, 1)
                  threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
              [enc setBuffer:work offset:0 atIndex:1];
              j += 2;
              continue;
            }
          }
          bool fullHead = st.p.mode == 4;
          if (!fullHead && altHalf && st.p.y == 2 && st.p.k == 8192 && st.p.m <= 512 &&
              j + 2 < list.size() - d[3] && list[j + 1].op == 11 &&
              list[j + 2].isSoaQ8 && list[j + 2].p.x == 2 && list[j + 2].p.k == 256) {
            if (!ggMppM8Soa8SkLowF16)
              ggMppM8Soa8SkLowF16 = load_pipeline(@"gg_mpp_m8_soa8_sk_low_f16");
            if (ggMppM8Soa8SkLowF16) {
              syncFor(halfBit, (1u << 2) | halfBit2);
              uint32_t shape[] = {st.p.k, st.p.m, unsigned(n), 8192u};
              [enc setComputePipelineState:ggMppM8Soa8SkLowF16];
              [enc setBuffer:st.buffers[0] offset:st.delta atIndex:0];
              [enc setBuffer:curHalf offset:0 atIndex:1];
              [enc setBuffer:work offset:2 * 65536 * 4 atIndex:2];
              [enc setBuffer:altHalf offset:0 atIndex:3];
              [enc setBytes:shape length:sizeof(shape) atIndex:4];
              [enc dispatchThreadgroups:MTLSizeMake((st.p.m + 15) / 16, 1, 1)
                  threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
              [enc setBuffer:work offset:0 atIndex:1];
              std::swap(curHalf, altHalf);
              std::swap(halfBit, halfBit2);
              lastCastSlot = 2; lastCastK = 256;
              j += 1;
              continue;
            }
          }
          bool useSk = !fullHead && st.p.m <= 2048;
          syncFor(halfBit, 1u << (fullHead ? 24u : st.p.y));
          uint32_t shape[] = {st.p.k, st.p.m, unsigned(n),
                              fullHead ? 248320u : 8192u};
          [enc setComputePipelineState:(useSk ? ggMppM8Soa8Sk : ggMppM8Soa8)];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:0];
          [enc setBuffer:curHalf offset:0 atIndex:1];
          [enc setBuffer:work
                  offset:size_t(fullHead ? 24 : st.p.y) * 65536 * 4
                 atIndex:2];
          [enc setBytes:shape length:sizeof(shape) atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(
                                        useSk ? (st.p.m + 31) / 32
                                              : (st.p.m + 127) / 128,
                                        1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          [enc setBuffer:work offset:0 atIndex:1];
          continue;
        }
      }
      if (routed && st.isSharedProj && st.ggType == 8 && st.p.y == 10 &&
          j + 2 < list.size() - d[3] && list[j + 1].isSharedProj &&
          list[j + 1].ggType == 8 && list[j + 1].p.y == 11 &&
          list[j + 1].isPreparedQ8 == st.isPreparedQ8 &&
          list[j + 1].p.k == st.p.k && list[j + 1].p.m == st.p.m &&
          list[j + 2].op == 7) {
        auto &sgp = st.isPreparedQ8 ? ggSharedGuP8 : ggSharedGu8;
        if (!sgp)
          sgp = load_pipeline(st.isPreparedQ8 ? @"gg_graph_gu_p8"
                                              : @"gg_graph_gu_8");
        if (sgp) {
          [enc setComputePipelineState:sgp];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
          [enc setBuffer:list[j + 1].buffers[0]
                  offset:list[j + 1].delta
                 atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(st.groups, n >= 6 ? 2 : 1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          j += 2;
          continue;
        }
      }
      if (routed && st.isSharedProj && st.ggType == 8 && n <= 4 &&
          st.p.m >= 2048 && st.p.m % 16 == 0) {
        auto &r4 = st.isPreparedQ8 ? ggGraphP8R4 : ggGraph8R4;
        if (!r4)
          r4 = load_pipeline(st.isPreparedQ8 ? @"gg_graph_p8_r4" : @"gg_graph_8_r4");
        if (r4) {
          [enc setComputePipelineState:r4];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake((st.p.m + 15) / 16, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          continue;
        }
      }
      if (routed && st.p.mode == 4 && st.ggType == 8 && out.len == n &&
          j + 1 < list.size() - d[3] && list[j + 1].op == 34) {
        if (!ggHeadArgmax8)
          ggHeadArgmax8 = load_pipeline(@"gg_head_argmax_8");
        if (ggHeadArgmax8) {
          [enc setComputePipelineState:ggHeadArgmax8];
          [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
          [enc setBuffer:st.buffers[0] offset:st.delta atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake(1944, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          j += 1;
          continue;
        }
      }
      if (useConc) {
        if (st.op == 5 && st.p.m == 1) syncFor(1u << 4, 1u << 14);
        else if (st.op == 5) syncFor(1u << 4, 1u << 18);
        else if (st.op == 6) syncFor(1u << 18, 1u << 19);
        else if (st.op == 23) syncFor(1u << 4, 1u << 21);
        else syncFor(kBitAll, kBitAll);
      }
      bool tile = st.multi && n > 1;
      bool full = tile && wide && n > 4;
      auto pipe = full ? wide : (tile ? st.multi : st.pipe);
      bool block = tile && n < 9 && exact.at[n];
      if (block)
        pipe = exact.at[n];
      else if (st.op == 24 && n < 9 && exactDraft.at[n])
        pipe = exactDraft.at[n];
      [enc setComputePipelineState:pipe];
      [enc setBytes:&st.p length:sizeof(Params) atIndex:0];
      for (unsigned i = 0; i < st.count; i++)
        [enc setBuffer:st.buffers[i] offset:(i ? 0 : st.delta) atIndex:2 + i];
      [enc dispatchThreadgroups:MTLSizeMake(
                                    st.groups,
                                    st.once
                                        ? (st.splitWide && n >= 6 ? 2 : 1)
                                        : (full || block ? 1 : (tile ? (n + 3) / 4 : n)),
                                    st.depth)
          threadsPerThreadgroup:MTLSizeMake(st.threads, 1, 1)];
      if (st.isRoutes && !compactDecode) {
        if (traceOn && routeLayer < 40) {
          syncFor(1u << 19, 0);
          Params tp = st.p;
          tp.x = routeLayer;
          tp.k = 65536;
          [enc setComputePipelineState:ggTraceRoutes];
          [enc setBytes:&tp length:sizeof(Params) atIndex:0];
          [enc setBuffer:traceBitmap offset:0 atIndex:2];
          [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        }
        routeLayer++;
        if (splitSync) {
          [enc endEncoding];
          [cb commit];
          [cb waitUntilCompleted];
          if (cb.status != MTLCommandBufferStatusCompleted) return 1;
          cb = [queue commandBuffer];
          enc = [cb computeCommandEncoder];
          [enc setBuffer:work offset:0 atIndex:1];
        }
      }
    }
    [enc endEncoding];
    if (!ple.join()) return 1;
    [cb commit];
    [cb waitUntilCompleted];
    if (!ple.finish() || cb.status != MTLCommandBufferStatusCompleted)
      return 1;
    if (traceOn) {
      uint32_t us = uint32_t((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - tDispatch0) / 1000);
      writeRouteTrace(0, uint16_t(n), us);
      if ((traceCalls++ % 40) == 0) logPhase0Mem("decode", n, us);
    } else if (predict && tracePath && *tracePath) {
      static uint64_t draftSumUs = 0, draftCnt = 0;
      draftSumUs += (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - tDispatch0) / 1000;
      if ((++draftCnt % 50) == 0)
        fprintf(stderr, "PHASE0_DRAFT calls=%llu avg_us=%.1f\n",
                (unsigned long long)draftCnt, double(draftSumUs) / double(draftCnt));
    }
    for (size_t j = 0; j < n; j++)
      out.data[j] = a[23 * dg_run.slot_stride + 8192 * j + 1];
    if (predict && out.len >= 2*n) {
      // Dense proposals include one ID plane and one probability plane
      // per sibling rank. Preserve the first two planes for older callers.
      size_t planes = dg_run.dense && out.len >= 7 * n ? dg_run.planes : 1;
      out.data[n] = a[23 * dg_run.slot_stride + 2];
      for (size_t i = 1; i < n; ++i) {
        auto row = a + 23 * dg_run.slot_stride + i * 8192;
        for (size_t j = 0; j < planes; ++j)
          out.data[(j + 1) * n + i] = row[2 + j];
      }
      lastPredRawMass = a[23 * dg_run.slot_stride + 4];
    }
    if (routed) {
      size_t accRows[8] = {};
      size_t keep = 0, row = 0;
      while (keep < n) {
        accRows[keep++] = row;
        size_t id = size_t(out.data[row]);
        if (id == 248044 || id == 248046 || (id >= 248063 && id <= 248065)) break;
        size_t nextRow = n;
        for (size_t c = row + 1; c < n; ++c) {
          if (treeParent(branch, n, c) == row && size_t(s[0].data[c]) == id) {
            nextRow = c;
            break;
          }
        }
        if (nextRow == n) break;
        row = nextRow;
      }
      if (branch) commitPath(pos, accRows, keep);
      if (n > 1 && lastPredRawMass > 0.1f) {
        float obs = float(keep - 1) / lastPredRawMass;
        obs = std::min(0.90f, std::max(0.30f, obs));
        calScale = 0.85f * calScale + 0.15f * obs;
        lastPredRawMass = 0.f;
      }
    }
    if (routed && out.len == n + 248320) {
      memcpy(out.data + n, a + 24 * 65536 + (n - 1) * 248320, 248320 * 4);
    } else {
      if (routed && out.len >= n * 10241)
        memcpy(out.data + n, a + 21 * 65536, n * 10240 * 4);
      if (routed && out.len >= n * 10241 + 248320)
        memcpy(out.data + n * 10241, a + 24 * 65536 + (n - 1) * 248320, 248320 * 4);
    }
    // Optional timing trailer, in microseconds. GPU time excludes host
    // command encoding and queue waits. Row time includes dequantization.
    if (!d[4] && out.len >= n + 2) {
      out.data[n] = float((gathered - start) / 1000);
      out.data[n + 1] = float((cb.GPUEndTime - cb.GPUStartTime) * 1e6);
    }
    return 0;
  }
};
static std::mutex &graph_registry_mutex() {
  static std::mutex registry;
  return registry;
}
static std::unordered_map<size_t, std::shared_ptr<Graph>> &graph_registry() {
  static std::unordered_map<size_t, std::shared_ptr<Graph>> graphs;
  return graphs;
}
// Pin the session graph before taking the target's resident lock. Never
// restore only half a checkpoint if the graph or its KV storage is absent.
static size_t dense_cache(const size_t *d, const Slice *s) {
  std::shared_ptr<Graph> graph;
  {
    std::lock_guard<std::mutex> guard(graph_registry_mutex());
    auto &all = graph_registry();
    auto it = all.find(d[7]), parent = all.find(d[8]);
    if (it == all.end() || parent == all.end() ||
        it->second->parentGraph.lock() != parent->second) return 0;
    graph = it->second;
  }
  std::lock_guard<std::mutex> lock(graph->lock);
  if ((graph->external != 5120 && graph->external != 6656) || !graph->ensureStateBuffers()) return 0;
  if (graph->pendingPrefix.active && !graph->flushPendingPrefix()) return 0;
  QuantDraftPrefix draft;
  draft.parent = d[8];
  size_t i = 0;
  for (const auto &step : graph->steps) {
    if (step.op != 28) continue;
    auto kv = step.buffers[1];
    if (i == 5 || kv.length < 2048 * QuantDraftPrefix::stride || !kv.contents) return 0;
    draft.planes[i++] = kv.contents;
  }
  if (i != 5 || (d[6] == 367 && d[2] > 2048)) return 0;
  return d[6] == 366 ? quant_gpu_cache_restore(d, s, draft) : quant_gpu_cache_save(d, s, draft);
}

static void clear_graphs() {
  std::lock_guard<std::mutex> guard(graph_registry_mutex());
  graph_registry().clear();
}
static size_t request(const size_t *d, Slice *s, Slice out) {
  auto &registry = graph_registry_mutex();
  static size_t serial = 0;
  auto &graphs = graph_registry();
  @autoreleasepool {
    std::unique_lock<std::mutex> guard(registry);
    if (d[6] == 380) {
      if (!ensure_device())
        return 0;
      auto graph = std::make_shared<Graph>();
      if (d[0]) {
        auto source = graphs.find(d[0]);
        if (source == graphs.end()) return 0;
        auto parent = source->second->budget;
        graph->budget->parent = parent;
        graph->budget->process = parent->process;
        graph->budget->metal = parent->metal;
      } else {
        graph->budget->process = d[1];
        graph->budget->metal = d[2];
      }
      size_t workBytes = (24 * 65536 + 8 * 248320) * 4;
      if (d[0]) {
        auto source = graphs.find(d[0]);
        if (source == graphs.end()) return 0;
        if (source->second->work && source->second->work.length > workBytes)
          workBytes = source->second->work.length;
      }
      graph->work = graph->allocate(workBytes);
      if (!graph->work)
        return 0;
      if (d[0]) {
        auto source = graphs.find(d[0]);
        if (source == graphs.end()) return 0;
        std::lock_guard<std::mutex> lock(source->second->lock);
        if (!graph->forkDraft(*source->second)) return 0;
        graph->parentGraph = source->second;
      }
      graphs[++serial] = graph;
      return serial;
    }
    auto it = graphs.find(d[0]);
    if (it == graphs.end())
      return d[6] == 381 ? 0 : 1;
    auto graph = it->second;
    if (d[6] == 384) {
      graphs.erase(it);
      return 0;
    }
    guard.unlock();
    std::lock_guard<std::mutex> exclusive(graph->lock);
    if (d[6] == 385)
      return graph->bind(d[1], d[2]);
    if (d[6] == 381 && d[4] == 2) return graph->floats(s[0]);
    if (d[6] == 381)
      return graph->upload(d[1], d[2], d[3], d[4]);
    if (d[6] == 382)
      return graph->append(d);
    if (d[6] == 390) {
      size_t n = d[2];
      if (s[0].len < n * 2) return 0;
      return graph->savePrefix(d[1], (const uint64_t *)s[0].data, n, d[3], d[4],
                               d[5]);
    }
    if (d[6] == 391) {
      size_t n = d[1];
      if (s[0].len < n * 2) return 0;
      return graph->restorePrefix((const uint64_t *)s[0].data, n, d[2], d[3]);
    }
    if (d[6] == 392) {
      graph->trimPrefixCache(d[1]);
      return 0;
    }
    return graph->run(d, s, out);
  }
}
} // namespace q4
