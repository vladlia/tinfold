// Single-command-buffer GPU decode path for quantized Qwen3.5 hybrid models.
// Opcodes 360..372:
//   360: quant_gpu_model_create (layers, width, ffn, vocab, heads, kv_heads;
//        s[0]=dims_extra[6] (head_dim, rotary_pairs, hk, hv, dk, dv) as f32-packed u32,
//        s[1]=final_gain[width], s[2]=rope_ratio_and_eps[3] (rope_ratio_f64 as 2xu32, eps_f32),
//        d[7]=embed_h, d[8]=head_h) -> gpu_model_handle (0 if unavailable)
//   361: quant_gpu_model_add_layer (gpu_model_h, layer_idx, is_full, h0, h1, h2;
//        d[7]=h3, d[8]=h4, d[9]=h5; s[0]=packed_handles_extra[3], s[1]=vecs_a, s[2]=vecs_b) -> 0/err
//   362: quant_gpu_session_create (gpu_model_h, capacity, kv_format) -> gpu_session_handle
//   363: quant_gpu_decode_token (gpu_model_h, gpu_session_h, token_id, pos, write_logits;
//        dst=logits[vocab] when write_logits=1) -> 0/err
//   364: quant_gpu_lifecycle (handle, kind:0=model/1=session) -> 0
//   365: batched prefill, 366/367: restore/save, 368: progress
//   369: configure checkpoint budget, 370: free slots, 371: pool telemetry
#pragma once

struct DeltaConvDescHost { uint32_t qc; uint32_t hist_base; };
struct DeltaRecDescHost { uint32_t hk, hv, dk, dv, s_base; float eps; };
struct DeltaConvRecDescHost {
  uint32_t hk, hv, dk, dv, qc, hist_base, s_base, pos;
  float eps; uint32_t tiled;
};
struct DeltaBatchConvDescHost { uint32_t qc, m, hist_base, pos, save_stride, branch; };
struct DeltaBatchRecDescHost { uint32_t hk, hv, dk, dv, qc, m, s_base; float eps; uint32_t tiled, save_stride, branch; };
struct QkRopeBatchDescHost {
  uint32_t heads, kv_heads, head_dim, rotary_pairs, pos, m, full_layers, full_idx, kv_format;
  float eps;
};
struct GqaBatchDescHost {
  uint32_t heads, kv_heads, head_dim, pos, m, full_layers, full_idx, kv_format;
  float scale;
  uint32_t branch;
  uint32_t sliding_window;
  uint32_t gate_contiguous;
  uint32_t branch_hi;
};
struct QkRopeDescHost {
  uint32_t heads, kv_heads, head_dim, rotary_pairs, pos, full_layers, full_idx, kv_format;
  float eps;
};
struct GqaDescHost {
  uint32_t heads, kv_heads, head_dim, seq_len, full_layers, full_idx, kv_format;
  float scale;
  uint32_t sliding_window;
  uint32_t gate_contiguous;
};
struct PostNormResDescHost {
  uint32_t width;
  float eps;
};
struct LogitCapDescHost {
  uint32_t vocab;
  float scale;
  float softcap;
};
struct QkRopeGlimmerDescHost {
  uint32_t heads, kv_heads, head_dim, rotary_pairs, pos, m, full_layers, full_idx, kv_format, use_rope;
  float eps;
};

static id<MTLComputePipelineState> q_pipe_rmsnorm = nil;
static id<MTLComputePipelineState> q_pipe_delta_conv = nil;
static id<MTLComputePipelineState> q_pipe_delta_rec = nil;
static id<MTLComputePipelineState> q_pipe_delta_conv_rec = nil;
static id<MTLComputePipelineState> q_pipe_delta_conv_batch = nil;
static id<MTLComputePipelineState> q_pipe_delta_rec_batch = nil;
static id<MTLComputePipelineState> q_pipe_qk_rope = nil;
static id<MTLComputePipelineState> q_pipe_qk_rope_batch = nil;
static id<MTLComputePipelineState> q_pipe_post_norm_res = nil;
static id<MTLComputePipelineState> q_pipe_logit_cap = nil;
static id<MTLComputePipelineState> q_pipe_qk_rope_glimmer = nil;
struct QuantAttentionPipelines {
  id<MTLComputePipelineState> scalar = nil;
  id<MTLComputePipelineState> batch = nil;

  bool prepare(uint32_t format) {
    if (scalar && batch) return true;
    auto values = [MTLFunctionConstantValues new];
    [values setConstantValue:&format type:MTLDataTypeUInt atIndex:0];
    auto make = [&](NSString *name) -> id<MTLComputePipelineState> {
      NSError *err = nil;
      auto fn = [library newFunctionWithName:name constantValues:values error:&err];
      if (!fn) return nil;
      return [device newComputePipelineStateWithFunction:fn error:&err];
    };
    scalar = make(@"quant_gqa_attend");
    batch = make(@"quant_gqa_attend_batch");
    return scalar && batch;
  }
};

static QuantAttentionPipelines quant_attention[3];

static bool ensure_decode_pipelines() {
  if (!ensure_quant_pipelines()) return false;
  if (q_pipe_rmsnorm && q_pipe_delta_conv && q_pipe_delta_rec &&
      q_pipe_delta_conv_rec && q_pipe_delta_conv_batch && q_pipe_delta_rec_batch &&
      q_pipe_qk_rope && q_pipe_qk_rope_batch &&
      q_pipe_post_norm_res && q_pipe_logit_cap && q_pipe_qk_rope_glimmer)
    return true;
  NSError *err = nil;
  auto mk = [&](NSString *name) -> id<MTLComputePipelineState> {
    id<MTLFunction> fn = [library newFunctionWithName:name];
    if (!fn) return nil;
    return [device newComputePipelineStateWithFunction:fn error:&err];
  };
  if (!q_pipe_rmsnorm) q_pipe_rmsnorm = mk(@"quant_rmsnorm");
  if (!q_pipe_delta_conv) q_pipe_delta_conv = mk(@"quant_delta_conv_silu");
  if (!q_pipe_delta_rec) q_pipe_delta_rec = mk(@"quant_delta_recurrence");
  if (!q_pipe_delta_conv_rec) q_pipe_delta_conv_rec = mk(@"quant_delta_conv_recurrence");
  if (!q_pipe_delta_conv_batch) q_pipe_delta_conv_batch = mk(@"quant_delta_conv_silu_batch");
  if (!q_pipe_delta_rec_batch) q_pipe_delta_rec_batch = mk(@"quant_delta_recurrence_batch");
  if (!q_pipe_qk_rope) q_pipe_qk_rope = mk(@"quant_qk_rope_store");
  if (!q_pipe_qk_rope_batch) q_pipe_qk_rope_batch = mk(@"quant_qk_rope_store_batch");
  if (!q_pipe_post_norm_res) q_pipe_post_norm_res = mk(@"quant_post_norm_residual_add");
  if (!q_pipe_logit_cap) q_pipe_logit_cap = mk(@"quant_logit_scale_softcap");
  if (!q_pipe_qk_rope_glimmer) q_pipe_qk_rope_glimmer = mk(@"quant_qk_rope_store_glimmer");
  return q_pipe_rmsnorm && q_pipe_delta_conv && q_pipe_delta_rec &&
         q_pipe_delta_conv_rec && q_pipe_delta_conv_batch && q_pipe_delta_rec_batch &&
         q_pipe_qk_rope && q_pipe_qk_rope_batch &&
         q_pipe_post_norm_res && q_pipe_logit_cap && q_pipe_qk_rope_glimmer;
}

struct QuantGpuLayer {
  bool is_full = false;
  size_t full_or_lin_idx = 0;
  size_t gate_h = 0, up_h = 0, down_h = 0;
  // Attention handles
  size_t q_h = 0, k_h = 0, v_h = 0, o_h = 0, attn_gate_h = 0;
  // Delta handles
  size_t qkv_h = 0, z_h = 0, a_h = 0, b_h = 0, out_h = 0;
  // Byte offsets into model.vec_buf
  size_t off_in_gain = 0, off_post_gain = 0;
  size_t off_post_attn_gain = 0, off_post_ffn_gain = 0;
  size_t off_qgain = 0, off_kgain = 0;
  size_t off_conv = 0, off_gain = 0, off_decay = 0, off_bias = 0;
  bool is_sliding = false;
  bool registered = false;
};

#include "tensor-kv-pool.h"

struct PrefillScratch {
  // Lazily allocated batched prefill scratch (up to 256 rows)
  size_t pre_cap = 0;
  size_t pre_bytes = 0;
  id<MTLBuffer> pre_x_buf = nil;
  id<MTLBuffer> pre_norm_buf = nil;
  id<MTLBuffer> pre_upd_buf = nil;
  id<MTLBuffer> pre_proj_buf = nil;
  id<MTLBuffer> pre_q_rot_buf = nil;
  id<MTLBuffer> pre_attn_buf = nil;
  id<MTLBuffer> pre_ffn_y_buf = nil;
  id<MTLBuffer> pre_ffn_z_buf = nil;
  id<MTLBuffer> pre_cos_sin_buf = nil;
  id<MTLBuffer> pre_xh_buf = nil;

  void clear() {
    owned.used -= pre_bytes;
    *this = PrefillScratch{};
  }
};

// The dense DFlash2 graph has five interleaved K/V planes. A snapshot
// owns the draft rows and target state together, including eviction.
struct QuantDraftPrefix {
  static constexpr size_t stride = 2048 * sizeof(float);
  size_t parent = 0;
  void *planes[5] = {};

  size_t bytes(size_t pos) const { return parent ? 5 * pos * stride : 0; }
  void transfer(uint8_t *state, size_t pos, bool restore) const {
    if (!parent) return;
    for (auto plane : planes) {
      if (restore) memcpy(plane, state, pos * stride);
      else memcpy(state, plane, pos * stride);
      state += pos * stride;
    }
  }
};

struct QuantHybridSnap {
  size_t draft_parent = 0;
  std::vector<size_t> tokens;
  size_t pos = 0;
  KvFormat kv_format = KvFormat::BF16;
  std::vector<uint32_t> blocks;
  // Recurrent, convolution and optional draft state share one allocation.
  std::unique_ptr<uint8_t[]> state;
  size_t state_bytes = 0;
  uint64_t last_used = 0;
  uint64_t saved_ms = 0;

  size_t bytes() const {
    return tokens.size() * sizeof(size_t) + blocks.size() * sizeof(uint32_t) + state_bytes;
  }
};

static size_t live_metal_bytes();

struct QuantGpuModel {
  size_t process_cap = SIZE_MAX, metal_cap = SIZE_MAX;
  bool fits(size_t bytes, bool metal = true) const {
    if (!owned_can_add(bytes) || owned.used > process_cap || bytes > process_cap - owned.used) return false;
    // Prefix snapshots live in host vectors. The shared allocation counter
    // includes them, but they are not part of the Metal working set.
    size_t gpu = live_metal_bytes();
    return !metal || (gpu <= metal_cap && bytes <= metal_cap - gpu);
  }
  std::shared_ptr<DiskRowTable> disk;
  size_t layers = 0, width = 0, ffn = 0, vocab = 0;
  size_t heads = 0, kv_heads = 0, head_dim = 0, rotary_pairs = 0;
  size_t hk = 0, hv = 0, dk = 0, dv = 0;
  size_t full_layers = 0, lin_layers = 0;
  double rope_ratio = 0.0;
  float eps = 1e-6f;
  bool is_glimmer = false;
  float post_norm_eps = 1e-8f;
  float logit_scale = 1.0f;
  float logit_softcap = 0.0f;
  uint32_t sliding_window = 0;
  size_t registered_layers = 0;
  size_t embed_h = 0, head_h = 0;
  std::vector<QuantGpuLayer> layer_list;
  std::vector<float> vec_staging;
  size_t off_final_gain = 0;
  id<MTLBuffer> vec_buf = nil;
  size_t vec_bytes = 0;
  std::vector<QuantHybridSnap> snaps;
  KvPool pools[3];
  PrefillScratch scratch;
  id<MTLBuffer> verify_rec = nil, verify_conv = nil;
  size_t verify_bytes = 0;
  size_t budget = 0;
  size_t snap_bytes = 0;
  uint64_t snap_tick = 0;

  QuantGpuModel() = default;
  QuantGpuModel(const QuantGpuModel &) = delete;
  QuantGpuModel &operator=(const QuantGpuModel &) = delete;

  ~QuantGpuModel() {
    owned.used -= (vec_bytes + snap_bytes + scratch.pre_bytes + verify_bytes);
  }
};

static bool gg_can_stage(const QuantGpuModel &model, size_t bytes) {
  return model.fits(bytes);
}

struct QuantGpuSession {
  size_t model_h = 0;
  size_t capacity = 0;
  KvFormat kv_format = KvFormat::BF16;
  id<MTLBuffer> table = nil;
  size_t committed_pos = 0;
  bool poisoned = false;
  std::vector<uint32_t> blocks;
  id<MTLBuffer> rec_mem = nil;
  id<MTLBuffer> conv_hist = nil;
  id<MTLBuffer> x_buf = nil;
  id<MTLBuffer> norm_buf = nil;
  id<MTLBuffer> upd_buf = nil;
  id<MTLBuffer> proj_buf = nil;
  id<MTLBuffer> q_rot_buf = nil;
  id<MTLBuffer> attn_buf = nil;
  id<MTLBuffer> ffn_y_buf = nil;
  id<MTLBuffer> ffn_z_buf = nil;
  id<MTLBuffer> cos_sin_buf = nil;
  id<MTLBuffer> logits_buf = nil;
  size_t total_bytes = 0;

  QuantGpuSession() = default;
  QuantGpuSession(const QuantGpuSession &) = delete;
  QuantGpuSession &operator=(const QuantGpuSession &) = delete;

  ~QuantGpuSession() {
    owned.used -= total_bytes;
  }
};

static std::unordered_map<size_t, QuantGpuModel> quant_gpu_models;
static std::unordered_map<size_t, QuantGpuSession> quant_gpu_sessions;
#include "tensor-kv-txn.h"

// Called by the memory controller under resident_lock and gpu_lock.
static void trim_quant_scratch() {
  for (auto &entry : quant_gpu_models) {
    entry.second.scratch.clear();
    for (auto &pool : entry.second.pools) pool.reclaim();
  }
}

static size_t last_gpu_handle = 0;

// Caller holds resident_lock. Checkpoints on any model are host allocations.
static size_t live_metal_bytes() {
  size_t bytes = owned.used;
  for (const auto &entry : quant_gpu_models) bytes -= entry.second.snap_bytes;
  return bytes;
}

static inline uint32_t q_f32_bits(float v) {
  uint32_t u = 0;
  memcpy(&u, &v, 4);
  return u;
}

static size_t q_append_vecs(QuantGpuModel &m, const float *src, size_t n) {
  size_t off = m.vec_staging.size() * sizeof(float);
  m.vec_staging.insert(m.vec_staging.end(), src, src + n);
  // Keep 16-byte alignment for Metal offsets
  while ((m.vec_staging.size() & 3u) != 0) m.vec_staging.push_back(0.0f);
  return off;
}

static size_t quant_gpu_model_create(const size_t d[10], const Slice s[3]) {
  size_t layers = d[0], width = d[1], ffn = d[2], vocab = d[3], heads = d[4], kv_heads = d[5];
  size_t embed_h = d[7], head_h = d[8];
  if (layers == 0 || width == 0 || s[0].len < 6 || s[1].len < width || s[2].len < 3) return 0;
  pthread_mutex_lock(&gpu_lock);
  bool gpu_ok = ensure_decode_pipelines();
  pthread_mutex_unlock(&gpu_lock);
  if (!gpu_ok) return 0;
  if (@available(macOS 13.0, *)) {
    if (device.argumentBuffersSupport < MTLArgumentBuffersTier2 ||
        ![device supportsFamily:MTLGPUFamilyMetal3]) return 0;
  } else return 0;

  std::lock_guard<std::mutex> lock(resident_lock);
  auto ie = quant_matrices.find(embed_h);
  auto ih = quant_matrices.find(head_h);
  if (ie == quant_matrices.end() || ih == quant_matrices.end()) return 0;
  if (!ie->second.disk) gg_ensure_metal(ie->second);
  gg_ensure_metal(ih->second);
  if ((!ie->second.disk && !qm_has_metal(ie->second)) || !qm_has_metal(ih->second)) return 0;

  size_t key = ++last_gpu_handle;
  QuantGpuModel &m = quant_gpu_models[key];
  m.layers = layers; m.width = width; m.ffn = ffn; m.vocab = vocab;
  m.heads = heads; m.kv_heads = kv_heads;
  m.head_dim = q_f32_bits(s[0].data[0]);
  m.rotary_pairs = q_f32_bits(s[0].data[1]);
  m.hk = q_f32_bits(s[0].data[2]);
  m.hv = q_f32_bits(s[0].data[3]);
  m.dk = q_f32_bits(s[0].data[4]);
  m.dv = q_f32_bits(s[0].data[5]);
  if (m.heads == 0 || m.kv_heads == 0 || (m.heads % m.kv_heads) != 0 ||
      m.hk == 0 || m.hv == 0 || (m.hv % m.hk) != 0 ||
      m.dk == 0 || m.dv == 0 || m.dk > 128 || m.dv > 128 ||
      m.head_dim < 128 || m.head_dim > 256 || (m.head_dim & 3u) != 0 || (m.ffn & 3u) != 0) {
    quant_gpu_models.erase(key);
    return 0;
  }
  m.rope_ratio = double(s[2].data[0]);
  m.eps = s[2].data[2];
  m.process_cap = d[9] ? d[9] : SIZE_MAX;
  size_t recommended = [device recommendedMaxWorkingSetSize];
  if (recommended) m.metal_cap = recommended;
  m.disk = ie->second.disk;
  m.embed_h = embed_h; m.head_h = head_h;
  m.layer_list.resize(layers);
  m.off_final_gain = q_append_vecs(m, s[1].data, width);
  return key;
}

static size_t quant_gpu_model_add_layer(const size_t d[10], const Slice s[3]) {
  size_t key = d[0], li = d[1], is_full = d[2];
  std::lock_guard<std::mutex> lock(resident_lock);
  auto it = quant_gpu_models.find(key);
  if (it == quant_gpu_models.end() || li >= it->second.layers) return 1;
  QuantGpuModel &m = it->second;
  QuantGpuLayer &L = m.layer_list[li];
  L.is_full = (is_full != 0);
  L.gate_h = d[3]; L.up_h = d[4]; L.down_h = d[5];
  if (s[0].len < 10 || s[1].len < 2 * m.width) return 1;
  auto unpack_h = [&](size_t idx) -> size_t {
    uint64_t lo = q_f32_bits(s[0].data[idx * 2]);
    uint64_t hi = q_f32_bits(s[0].data[idx * 2 + 1]);
    return size_t(lo | (hi << 32));
  };
  auto check_qm = [&](size_t h) -> bool {
    auto qit = quant_matrices.find(h);
    return qit != quant_matrices.end() && qit->second.ready && qm_has_metal(qit->second);
  };
  if (!check_qm(L.gate_h) || !check_qm(L.up_h) || !check_qm(L.down_h)) return 1;
  L.off_in_gain = q_append_vecs(m, s[1].data, m.width);
  L.off_post_gain = q_append_vecs(m, s[1].data + m.width, m.width);
  if (L.is_full) {
    L.full_or_lin_idx = m.full_layers++;
    L.q_h = unpack_h(0); L.k_h = unpack_h(1); L.v_h = unpack_h(2); L.o_h = unpack_h(3);
    if (!check_qm(L.q_h) || !check_qm(L.k_h) || !check_qm(L.v_h) || !check_qm(L.o_h)) return 1;
    if (s[2].len < 2 * m.head_dim) return 1;
    L.off_qgain = q_append_vecs(m, s[2].data, m.head_dim);
    L.off_kgain = q_append_vecs(m, s[2].data + m.head_dim, m.head_dim);
  } else {
    L.full_or_lin_idx = m.lin_layers++;
    L.qkv_h = unpack_h(0); L.z_h = unpack_h(1); L.a_h = unpack_h(2);
    L.b_h = unpack_h(3); L.out_h = unpack_h(4);
    if (!check_qm(L.qkv_h) || !check_qm(L.z_h) || !check_qm(L.a_h) ||
        !check_qm(L.b_h) || !check_qm(L.out_h)) return 1;
    size_t qc = 2 * m.hk * m.dk + m.hv * m.dv;
    size_t need = qc * 4 + m.dv + 2 * m.hv;
    if (s[2].len < need) return 1;
    L.off_conv = q_append_vecs(m, s[2].data, qc * 4);
    L.off_gain = q_append_vecs(m, s[2].data + qc * 4, m.dv);
    L.off_decay = q_append_vecs(m, s[2].data + qc * 4 + m.dv, m.hv);
    L.off_bias = q_append_vecs(m, s[2].data + qc * 4 + m.dv + m.hv, m.hv);
  }
  // Finalize vec_buf on last layer
  if (li + 1 == m.layers) {
    size_t bytes = m.vec_staging.size() * sizeof(float);
    if (!m.fits(bytes)) return 1;
    pthread_mutex_lock(&gpu_lock);
    m.vec_buf = [device newBufferWithBytes:m.vec_staging.data()
                                    length:bytes
                                   options:MTLResourceStorageModeShared];
    pthread_mutex_unlock(&gpu_lock);
    if (!m.vec_buf) return 1;
    m.vec_bytes = bytes;
    owned.add(bytes);
    std::vector<float>().swap(m.vec_staging);
  }
  return 0;
}

static size_t quant_gpu_model_create_glimmer(const size_t d[10], const Slice s[3]) {
  size_t layers = d[0], width = d[1], ffn = d[2], vocab = d[3], heads = d[4], kv_heads = d[5];
  size_t embed_h = d[7], head_h = d[8];
  if (layers == 0 || width == 0 || s[0].len < 3 || s[1].len < width || s[2].len < 5) return 0;
  pthread_mutex_lock(&gpu_lock);
  bool gpu_ok = ensure_decode_pipelines();
  pthread_mutex_unlock(&gpu_lock);
  if (!gpu_ok) return 0;
  if (@available(macOS 13.0, *)) {
    if (device.argumentBuffersSupport < MTLArgumentBuffersTier2 ||
        ![device supportsFamily:MTLGPUFamilyMetal3]) return 0;
  } else return 0;

  std::lock_guard<std::mutex> lock(resident_lock);
  auto ie = quant_matrices.find(embed_h);
  auto ih = quant_matrices.find(head_h);
  if (ie == quant_matrices.end() || ih == quant_matrices.end()) return 0;
  if (!ie->second.disk) gg_ensure_metal(ie->second);
  gg_ensure_metal(ih->second);
  if ((!ie->second.disk && !qm_has_metal(ie->second)) || !qm_has_metal(ih->second)) return 0;

  size_t key = ++last_gpu_handle;
  QuantGpuModel &m = quant_gpu_models[key];
  m.is_glimmer = true;
  m.layers = layers; m.width = width; m.ffn = ffn; m.vocab = vocab;
  m.heads = heads; m.kv_heads = kv_heads;
  m.head_dim = q_f32_bits(s[0].data[0]);
  m.rotary_pairs = q_f32_bits(s[0].data[1]);
  m.sliding_window = q_f32_bits(s[0].data[2]);
  m.full_layers = layers;
  m.lin_layers = 0;
  m.registered_layers = 0;
  if (m.heads == 0 || m.kv_heads == 0 || (m.heads % m.kv_heads) != 0 ||
      m.rotary_pairs == 0 || m.rotary_pairs * 2 > m.head_dim ||
      m.head_dim < 128 || m.head_dim > 256 || (m.head_dim & 3u) != 0 || (m.ffn & 3u) != 0) {
    quant_gpu_models.erase(key);
    return 0;
  }
  double rope_theta = double(s[2].data[0]);
  if (rope_theta <= 0.0) {
    quant_gpu_models.erase(key);
    return 0;
  }
  m.rope_ratio = pow(rope_theta, -1.0 / double(m.rotary_pairs));
  m.eps = s[2].data[1];
  m.post_norm_eps = s[2].data[2];
  m.logit_scale = s[2].data[3];
  m.logit_softcap = s[2].data[4];
  m.process_cap = d[9] ? d[9] : SIZE_MAX;
  size_t recommended = [device recommendedMaxWorkingSetSize];
  if (recommended) m.metal_cap = recommended;
  m.disk = ie->second.disk;
  m.embed_h = embed_h; m.head_h = head_h;
  m.layer_list.resize(layers);
  m.off_final_gain = q_append_vecs(m, s[1].data, width);
  return key;
}

static size_t quant_gpu_model_add_glimmer_layer(const size_t d[10], const Slice s[3]) {
  size_t key = d[0], li = d[1], is_sliding = d[2];
  std::lock_guard<std::mutex> lock(resident_lock);
  auto it = quant_gpu_models.find(key);
  if (it == quant_gpu_models.end() || !it->second.is_glimmer || li >= it->second.layers) return 1;
  QuantGpuModel &m = it->second;
  if (li != m.registered_layers) return 1;
  QuantGpuLayer &L = m.layer_list[li];
  if (L.registered) return 1;
  L.is_full = true;
  L.is_sliding = (is_sliding != 0);
  L.full_or_lin_idx = li;
  L.gate_h = d[3]; L.up_h = d[4]; L.down_h = d[5];
  if (s[0].len < 10 || s[1].len < 4 * m.width || s[2].len < 2 * m.head_dim) return 1;
  auto unpack_h = [&](size_t idx) -> size_t {
    uint64_t lo = q_f32_bits(s[0].data[idx * 2]);
    uint64_t hi = q_f32_bits(s[0].data[idx * 2 + 1]);
    return size_t(lo | (hi << 32));
  };
  auto check_qm = [&](size_t h) -> bool {
    auto qit = quant_matrices.find(h);
    if (qit == quant_matrices.end() || !qit->second.ready) return false;
    gg_ensure_metal(qit->second);
    return qm_has_metal(qit->second);
  };
  L.q_h = unpack_h(0); L.k_h = unpack_h(1); L.v_h = unpack_h(2);
  L.o_h = unpack_h(3); L.attn_gate_h = unpack_h(4);
  if (!check_qm(L.gate_h) || !check_qm(L.up_h) || !check_qm(L.down_h) ||
      !check_qm(L.q_h) || !check_qm(L.k_h) || !check_qm(L.v_h) ||
      !check_qm(L.o_h) || !check_qm(L.attn_gate_h)) return 1;
  // s[1]: [attn_norm, ffn_norm, post_attn_norm, post_ffn_norm]
  L.off_in_gain = q_append_vecs(m, s[1].data, m.width);
  L.off_post_gain = q_append_vecs(m, s[1].data + m.width, m.width);
  L.off_post_attn_gain = q_append_vecs(m, s[1].data + 2 * m.width, m.width);
  L.off_post_ffn_gain = q_append_vecs(m, s[1].data + 3 * m.width, m.width);
  L.off_qgain = q_append_vecs(m, s[2].data, m.head_dim);
  L.off_kgain = q_append_vecs(m, s[2].data + m.head_dim, m.head_dim);
  L.registered = true;
  m.registered_layers++;
  if (m.registered_layers == m.layers) {
    size_t bytes = m.vec_staging.size() * sizeof(float);
    if (!m.fits(bytes)) return 1;
    pthread_mutex_lock(&gpu_lock);
    m.vec_buf = [device newBufferWithBytes:m.vec_staging.data()
                                    length:bytes
                                   options:MTLResourceStorageModeShared];
    pthread_mutex_unlock(&gpu_lock);
    if (!m.vec_buf) return 1;
    m.vec_bytes = bytes;
    owned.add(bytes);
    std::vector<float>().swap(m.vec_staging);
  }
  return 0;
}

static size_t quant_gpu_pool_stats(const size_t d[10], Slice dst) {
  std::lock_guard<std::mutex> lock(resident_lock);
  auto it = quant_gpu_models.find(d[0]);
  if (it == quant_gpu_models.end() || dst.len < 14) return 1;
  auto &m = it->second;
  size_t slabs = 0, bytes = 0, used = 0, slots = 0;
  for (auto &p : m.pools) {
    slabs += p.allocated;
    bytes += p.allocated * p.slab_bytes();
    used += p.used;
    slots += p.allocated * p.slots;
  }
  uint64_t stats[] = {slabs, bytes, used, slots ? 100 * used / slots : 0,
                      m.scratch.pre_bytes, cache_used(m), m.snap_bytes};
  memcpy(dst.data, stats, sizeof(stats));
  return 0;
}

static size_t quant_gpu_pool_free(const size_t d[10]) {
  std::lock_guard<std::mutex> lock(resident_lock);
  auto it = quant_gpu_models.find(d[0]);
  if (it == quant_gpu_models.end() || d[1] > 2) return 0;
  return it->second.pools[d[1]].available();
}

static size_t quant_gpu_session_create(const size_t d[10]) {
  size_t model_h = d[0], capacity = d[1], format = d[2];
  std::lock_guard<std::mutex> lock(resident_lock);
  auto it = quant_gpu_models.find(model_h);
  if (it == quant_gpu_models.end() || !it->second.vec_buf) return 0;
  QuantGpuModel &m = it->second;
  if (!capacity || capacity > UINT32_MAX || format > 2 ||
      (format == 2 && m.head_dim % 64)) return 0;
  pthread_mutex_lock(&gpu_lock);
  bool ready = !m.full_layers || quant_attention[format].prepare(uint32_t(format));
  pthread_mutex_unlock(&gpu_lock);
  if (!ready) return 0;
  auto &pool = m.pools[format];
  size_t kv_w = m.kv_heads * m.head_dim;
  if (m.full_layers && !pool.addresses) {
    pressure(m, MAX_SLABS * sizeof(uint64_t));
    if (!m.fits(MAX_SLABS * sizeof(uint64_t))) return 0;
  }
  if (m.full_layers && !pool.init(64 * m.full_layers * kv_w, KvFormat(format))) return 0;
  size_t table_bytes = ((capacity + 31) / 32 + 1) * sizeof(uint32_t);
  size_t qc = 2 * m.hk * m.dk + m.hv * m.dv;
  size_t zc = m.hv * m.dv;
  size_t rec_bytes = std::max(m.lin_layers * m.hv * m.dv * m.dk * sizeof(float), size_t(64));
  size_t conv_bytes = std::max(m.lin_layers * 4 * qc * sizeof(float), size_t(64));
  size_t proj_w = std::max(m.heads * 2 * m.head_dim + 2 * kv_w, qc + zc + 2 * m.hv);
  size_t attn_w = std::max(m.heads * m.head_dim, zc);
  size_t x_b = m.width * sizeof(float);
  size_t ffn_b = m.ffn * sizeof(float);
  size_t logits_b = m.vocab * sizeof(float);

  size_t total = table_bytes + rec_bytes + conv_bytes + 3 * x_b + proj_w * 4 +
                 std::max(m.heads * m.head_dim * 4, size_t(64)) + attn_w * 4 + std::max(2 * ffn_b, x_b) + ffn_b +
                 std::max(m.rotary_pairs * 8, size_t(64)) + logits_b;
  pressure(m, total, m.full_layers ? &pool : nullptr);
  if (!m.fits(total) || (m.full_layers && !pool.available() &&
      (!m.fits(total + pool.slab_bytes()) || !pool.grow()))) return 0;

  size_t skey = ++last_gpu_handle;
  // Commit and restore must never allocate after changing block ownership.
  try {
    quant_gpu_sessions[skey].blocks.reserve((capacity + 31) / 32);
  } catch (const std::bad_alloc &) {
    quant_gpu_sessions.erase(skey);
    pool.reclaim();
    return 0;
  }
  QuantGpuSession &sess = quant_gpu_sessions.at(skey);
  pthread_mutex_lock(&gpu_lock);
  auto alloc_zero = [&](size_t n) -> id<MTLBuffer> {
    id<MTLBuffer> b = [device newBufferWithLength:n options:MTLResourceStorageModeShared];
    if (b) memset([b contents], 0, n);
    return b;
  };
  sess.model_h = model_h;
  sess.capacity = capacity;
  sess.kv_format = KvFormat(format);
  sess.table = alloc_zero(table_bytes);
  sess.rec_mem = alloc_zero(rec_bytes);
  sess.conv_hist = alloc_zero(conv_bytes);
  sess.x_buf = alloc_zero(x_b);
  sess.norm_buf = alloc_zero(x_b);
  sess.upd_buf = alloc_zero(x_b);
  sess.proj_buf = alloc_zero(proj_w * sizeof(float));
  sess.q_rot_buf = alloc_zero(std::max(m.heads * m.head_dim * sizeof(float), size_t(64)));
  sess.attn_buf = alloc_zero(attn_w * sizeof(float));
  sess.ffn_y_buf = alloc_zero(std::max(2 * ffn_b, x_b));
  sess.ffn_z_buf = alloc_zero(ffn_b);
  sess.cos_sin_buf = alloc_zero(std::max(m.rotary_pairs * 2 * sizeof(float), size_t(64)));
  sess.logits_buf = alloc_zero(logits_b);
  pthread_mutex_unlock(&gpu_lock);
  if (!sess.table || !sess.rec_mem || !sess.conv_hist ||
      !sess.x_buf || !sess.norm_buf || !sess.upd_buf || !sess.proj_buf ||
      !sess.q_rot_buf || !sess.attn_buf || !sess.ffn_y_buf || !sess.ffn_z_buf ||
      !sess.cos_sin_buf || !sess.logits_buf) {
    quant_gpu_sessions.erase(skey);
    pool.reclaim();
    return 0;
  }
  if (trace & 2)
    fprintf(stderr, "tensor kv capacity=%zu fixed_bytes=%zu projected_bytes=%zu\n",
            capacity, total, d[3]);
  sess.total_bytes = total;
  owned.add(total);
  return skey;
}

static size_t stage_gpu_rows(std::unique_lock<std::mutex> &lock, size_t model,
                             const void *ids, size_t n, std::vector<float> &rows) {
  auto it = quant_gpu_models.find(model);
  if (it == quant_gpu_models.end()) return 1;
  auto table = it->second.disk;
  if (!table) return 0;
  if (table->in_cols != it->second.width) return 1;
  lock.unlock();
  rows.resize(n * table->in_cols);
  size_t rc = stage_rows(*table, ids, n, rows.data());
  lock.lock();
  return rc == 6 ? 7 : rc;
}

static size_t quant_gpu_decode_token(const size_t d[10], Slice dst) {
  size_t model_h = d[0], sess_h = d[1], tok_id = d[2], pos = d[3], write_logits = d[4];
  std::unique_lock<std::mutex> lock(resident_lock);
  std::vector<float> staged;
  if (auto rc = stage_gpu_rows(lock, model_h, &tok_id, 1, staged)) return rc;
  auto im = quant_gpu_models.find(model_h);
  auto is = quant_gpu_sessions.find(sess_h);
  if (im == quant_gpu_models.end() || is == quant_gpu_sessions.end()) return 1;
  QuantGpuModel &m = im->second;
  QuantGpuSession &s = is->second;
  if (s.poisoned || pos != s.committed_pos || s.model_h != model_h || pos >= s.capacity || tok_id >= m.vocab) return 1;
  if (write_logits != 0 && dst.len < m.vocab) return 1;
  auto ie = quant_matrices.find(m.embed_h);
  auto ih = quant_matrices.find(m.head_h);
  if (ie == quant_matrices.end() || ih == quant_matrices.end()) return 1;

  KvAppend append(m, s, 1);
  if (!append.prepare()) return 6;
  // Dequantize 1 embedding row and compute RoPE cos/sin on CPU (microseconds)
  float *x_ptr = (float *)[s.x_buf contents];
  if (m.disk) memcpy(x_ptr, staged.data(), m.width * sizeof(float));
  else quant_dequant_row_cpu(ie->second, tok_id, x_ptr);
  if (m.is_glimmer) {
    double sq = 0.0;
    for (size_t i = 0; i < m.width; ++i) sq += double(x_ptr[i]) * double(x_ptr[i]);
    float inv = 1.0f / sqrtf(float(sq / double(m.width)) + m.eps);
    for (size_t i = 0; i < m.width; ++i) x_ptr[i] *= inv;
  }
  float *cs = (float *)[s.cos_sin_buf contents];
  double freq = 1.0;
  for (size_t i = 0; i < m.rotary_pairs; ++i) {
    double angle = m.is_glimmer ? (double(pos) * freq) : double(float(pos) * float(freq));
    cs[i] = float(cos(angle));
    cs[m.rotary_pairs + i] = float(sin(angle));
    freq *= m.rope_ratio;
  }

  size_t q_out = m.heads * 2 * m.head_dim;
  size_t kv_w = m.kv_heads * m.head_dim;
  size_t qc = 2 * m.hk * m.dk + m.hv * m.dv;
  size_t zc = m.hv * m.dv;
  size_t ffn_bytes = m.ffn * sizeof(float);
  float attn_scale = 1.0f / sqrtf(float(m.head_dim));
  RmsNormDescHost rms_d{uint32_t(m.width), m.eps};
  uint32_t n_ffn = uint32_t(m.ffn);

  pthread_mutex_lock(&gpu_lock);
  bool ok = false;
  @autoreleasepool {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc =
        [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
    if (cb && enc) {
      append.resident(enc);
      auto barrier = [&]() {
        [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
      };
      // Layer 0 Input RMSNorm: x -> norm
      [enc setComputePipelineState:q_pipe_rmsnorm];
      [enc setBuffer:s.x_buf offset:0 atIndex:0];
      [enc setBuffer:m.vec_buf offset:m.layer_list[0].off_in_gain atIndex:1];
      [enc setBuffer:s.norm_buf offset:0 atIndex:2];
      [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:3];
      [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
      barrier();

      for (size_t li = 0; li < m.layers; ++li) {
        const QuantGpuLayer &L = m.layer_list[li];

        if (m.is_glimmer) {
          size_t q_w = m.heads * m.head_dim;
          encode_quant_matrix(enc, quant_matrices.at(L.q_h), 1, s.norm_buf, 0, s.proj_buf, 0);
          encode_quant_matrix(enc, quant_matrices.at(L.k_h), 1, s.norm_buf, 0, s.proj_buf, q_w * 4);
          encode_quant_matrix(enc, quant_matrices.at(L.v_h), 1, s.norm_buf, 0, s.proj_buf, (q_w + kv_w) * 4);
          encode_quant_matrix(enc, quant_matrices.at(L.attn_gate_h), 1, s.norm_buf, 0, s.proj_buf, (q_w + 2 * kv_w) * 4);
          barrier();

          QkRopeGlimmerDescHost qkd{
              uint32_t(m.heads), uint32_t(m.kv_heads), uint32_t(m.head_dim),
              uint32_t(m.rotary_pairs), uint32_t(pos), 1u, uint32_t(m.full_layers),
              uint32_t(L.full_or_lin_idx), uint32_t(s.kv_format), L.is_sliding ? 1u : 0u, m.eps
          };
          [enc setComputePipelineState:q_pipe_qk_rope_glimmer];
          [enc setBuffer:s.proj_buf offset:0 atIndex:0];
          [enc setBuffer:m.vec_buf offset:L.off_qgain atIndex:1];
          [enc setBuffer:m.vec_buf offset:L.off_kgain atIndex:2];
          [enc setBuffer:s.cos_sin_buf offset:0 atIndex:3];
          [enc setBuffer:s.q_rot_buf offset:0 atIndex:4];
          [enc setBuffer:append.pool.addresses offset:0 atIndex:5];
          [enc setBuffer:s.table offset:0 atIndex:6];
          [enc setBytes:&qkd length:sizeof(qkd) atIndex:7];
          [enc dispatchThreadgroups:MTLSizeMake(m.heads + m.kv_heads, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          barrier();

          GqaDescHost gd{
              uint32_t(m.heads), uint32_t(m.kv_heads), uint32_t(m.head_dim),
              uint32_t(pos + 1), uint32_t(m.full_layers), uint32_t(L.full_or_lin_idx),
              uint32_t(s.kv_format), attn_scale, L.is_sliding ? m.sliding_window : 0u, 1u
          };
          [enc setComputePipelineState:quant_attention[unsigned(s.kv_format)].scalar];
          [enc setBuffer:s.q_rot_buf offset:0 atIndex:0];
          [enc setBuffer:s.proj_buf offset:(q_w + 2 * kv_w) * 4 atIndex:1];
          [enc setBuffer:append.pool.addresses offset:0 atIndex:2];
          [enc setBuffer:s.table offset:0 atIndex:3];
          [enc setBuffer:s.attn_buf offset:0 atIndex:4];
          [enc setBytes:&gd length:sizeof(gd) atIndex:5];
          [enc dispatchThreadgroups:MTLSizeMake(m.heads, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          barrier();

          encode_quant_matrix(enc, quant_matrices.at(L.o_h), 1, s.attn_buf, 0, s.upd_buf, 0);
          barrier();

          // Post-attention sandwich norm + residual, then pre-FFN norm
          PostNormResDescHost pnd{uint32_t(m.width), m.post_norm_eps};
          [enc setComputePipelineState:q_pipe_post_norm_res];
          [enc setBuffer:s.x_buf offset:0 atIndex:0];
          [enc setBuffer:s.upd_buf offset:0 atIndex:1];
          [enc setBuffer:m.vec_buf offset:L.off_post_attn_gain atIndex:2];
          [enc setBytes:&pnd length:sizeof(pnd) atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          barrier();

          [enc setComputePipelineState:q_pipe_rmsnorm];
          [enc setBuffer:s.x_buf offset:0 atIndex:0];
          [enc setBuffer:m.vec_buf offset:L.off_post_gain atIndex:1];
          [enc setBuffer:s.norm_buf offset:0 atIndex:2];
          [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          barrier();

          // FFN: separate gate + up, SwiGLU, down
          encode_quant_matrix(enc, quant_matrices.at(L.gate_h), 1, s.norm_buf, 0, s.ffn_y_buf, 0);
          encode_quant_matrix(enc, quant_matrices.at(L.up_h), 1, s.norm_buf, 0, s.ffn_y_buf, ffn_bytes);
          barrier();
          [enc setComputePipelineState:q_pipe_swiglu];
          [enc setBuffer:s.ffn_y_buf offset:0 atIndex:0];
          [enc setBuffer:s.ffn_y_buf offset:ffn_bytes atIndex:1];
          [enc setBuffer:s.ffn_z_buf offset:0 atIndex:2];
          [enc setBytes:&n_ffn length:sizeof(n_ffn) atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(((n_ffn + 3u) / 4u + 255u) / 256u, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          barrier();

          encode_quant_matrix(enc, quant_matrices.at(L.down_h), 1, s.ffn_z_buf, 0, s.upd_buf, 0);
          barrier();

          // Post-FFN sandwich norm + residual
          [enc setComputePipelineState:q_pipe_post_norm_res];
          [enc setBuffer:s.x_buf offset:0 atIndex:0];
          [enc setBuffer:s.upd_buf offset:0 atIndex:1];
          [enc setBuffer:m.vec_buf offset:L.off_post_ffn_gain atIndex:2];
          [enc setBytes:&pnd length:sizeof(pnd) atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          barrier();

          if (li + 1 < m.layers) {
            [enc setComputePipelineState:q_pipe_rmsnorm];
            [enc setBuffer:s.x_buf offset:0 atIndex:0];
            [enc setBuffer:m.vec_buf offset:m.layer_list[li + 1].off_in_gain atIndex:1];
            [enc setBuffer:s.norm_buf offset:0 atIndex:2];
            [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            barrier();
          } else if (write_logits != 0) {
            [enc setComputePipelineState:q_pipe_rmsnorm];
            [enc setBuffer:s.x_buf offset:0 atIndex:0];
            [enc setBuffer:m.vec_buf offset:m.off_final_gain atIndex:1];
            [enc setBuffer:s.norm_buf offset:0 atIndex:2];
            [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            barrier();
            encode_quant_matrix(enc, ih->second, 1, s.norm_buf, 0, s.logits_buf, 0);
            barrier();
            LogitCapDescHost lcd{uint32_t(m.vocab), m.logit_scale, m.logit_softcap};
            [enc setComputePipelineState:q_pipe_logit_cap];
            [enc setBuffer:s.logits_buf offset:0 atIndex:0];
            [enc setBytes:&lcd length:sizeof(lcd) atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake((m.vocab + 255u) / 256u, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          }
          continue;
        }

        if (L.is_full) {
          encode_quant_matrix(enc, quant_matrices.at(L.q_h), 1, s.norm_buf, 0, s.proj_buf, 0);
          encode_quant_matrix(enc, quant_matrices.at(L.k_h), 1, s.norm_buf, 0, s.proj_buf, q_out * 4);
          encode_quant_matrix(enc, quant_matrices.at(L.v_h), 1, s.norm_buf, 0, s.proj_buf, (q_out + kv_w) * 4);
          barrier();

          QkRopeDescHost qkd{
              uint32_t(m.heads), uint32_t(m.kv_heads), uint32_t(m.head_dim),
              uint32_t(m.rotary_pairs), uint32_t(pos), uint32_t(m.full_layers),
              uint32_t(L.full_or_lin_idx), uint32_t(s.kv_format), m.eps
          };
          [enc setComputePipelineState:q_pipe_qk_rope];
          [enc setBuffer:s.proj_buf offset:0 atIndex:0];
          [enc setBuffer:m.vec_buf offset:L.off_qgain atIndex:1];
          [enc setBuffer:m.vec_buf offset:L.off_kgain atIndex:2];
          [enc setBuffer:s.cos_sin_buf offset:0 atIndex:3];
          [enc setBuffer:s.q_rot_buf offset:0 atIndex:4];
          [enc setBuffer:append.pool.addresses offset:0 atIndex:5];
          [enc setBuffer:s.table offset:0 atIndex:6];
          [enc setBytes:&qkd length:sizeof(qkd) atIndex:7];
          [enc dispatchThreadgroups:MTLSizeMake(m.heads + m.kv_heads, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          barrier();

          GqaDescHost gd{
              uint32_t(m.heads), uint32_t(m.kv_heads), uint32_t(m.head_dim),
              uint32_t(pos + 1), uint32_t(m.full_layers), uint32_t(L.full_or_lin_idx),
              uint32_t(s.kv_format), attn_scale, 0u, 0u
          };
          [enc setComputePipelineState:quant_attention[unsigned(s.kv_format)].scalar];
          [enc setBuffer:s.q_rot_buf offset:0 atIndex:0];
          [enc setBuffer:s.proj_buf offset:0 atIndex:1];
          [enc setBuffer:append.pool.addresses offset:0 atIndex:2];
          [enc setBuffer:s.table offset:0 atIndex:3];
          [enc setBuffer:s.attn_buf offset:0 atIndex:4];
          [enc setBytes:&gd length:sizeof(gd) atIndex:5];
          [enc dispatchThreadgroups:MTLSizeMake(m.heads, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          barrier();

          encode_quant_matrix(enc, quant_matrices.at(L.o_h), 1, s.attn_buf, 0, s.upd_buf, 0);
          barrier();
        } else {
          encode_quant_matrix(enc, quant_matrices.at(L.qkv_h), 1, s.norm_buf, 0, s.proj_buf, 0);
          encode_quant_matrix(enc, quant_matrices.at(L.z_h), 1, s.norm_buf, 0, s.proj_buf, qc * 4);
          encode_quant_matrix(enc, quant_matrices.at(L.a_h), 1, s.norm_buf, 0, s.proj_buf, (qc + zc) * 4);
          encode_quant_matrix(enc, quant_matrices.at(L.b_h), 1, s.norm_buf, 0, s.proj_buf, (qc + zc + m.hv) * 4);
          barrier();

          DeltaConvRecDescHost crd{
              uint32_t(m.hk), uint32_t(m.hv), uint32_t(m.dk), uint32_t(m.dv),
              uint32_t(qc), uint32_t(L.full_or_lin_idx * 4 * qc),
              uint32_t(L.full_or_lin_idx * m.hv * m.dv * m.dk), uint32_t(pos), m.eps, ie->second.gg_type
          };
          [enc setComputePipelineState:q_pipe_delta_conv_rec];
          [enc setBuffer:s.proj_buf offset:0 atIndex:0];
          [enc setBuffer:s.proj_buf offset:qc * 4 atIndex:1];
          [enc setBuffer:s.proj_buf offset:(qc + zc) * 4 atIndex:2];
          [enc setBuffer:s.proj_buf offset:(qc + zc + m.hv) * 4 atIndex:3];
          [enc setBuffer:m.vec_buf offset:L.off_conv atIndex:4];
          [enc setBuffer:m.vec_buf offset:L.off_decay atIndex:5];
          [enc setBuffer:m.vec_buf offset:L.off_bias atIndex:6];
          [enc setBuffer:m.vec_buf offset:L.off_gain atIndex:7];
          [enc setBuffer:s.conv_hist offset:0 atIndex:8];
          [enc setBuffer:s.rec_mem offset:0 atIndex:9];
          [enc setBuffer:s.attn_buf offset:0 atIndex:10];
          [enc setBytes:&crd length:sizeof(crd) atIndex:11];
          [enc dispatchThreadgroups:MTLSizeMake(m.hv, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          barrier();

          encode_quant_matrix(enc, quant_matrices.at(L.out_h), 1, s.attn_buf, 0, s.upd_buf, 0);
          barrier();
        }

        // Residual add + Post RMSNorm: x += upd, norm = rms(x) * post_gain
        [enc setComputePipelineState:q_pipe_add_rmsnorm];
        [enc setBuffer:s.x_buf offset:0 atIndex:0];
        [enc setBuffer:s.upd_buf offset:0 atIndex:1];
        [enc setBuffer:m.vec_buf offset:L.off_post_gain atIndex:2];
        [enc setBuffer:s.norm_buf offset:0 atIndex:3];
        [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:4];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        barrier();

        // FFN: fused gate+up+SwiGLU (or concurrent fallback), then down
        if (!encode_quant_gate_up_swiglu_m1(
                enc, quant_matrices.at(L.gate_h), quant_matrices.at(L.up_h),
                s.norm_buf, 0, s.ffn_z_buf, 0)) {
          encode_quant_matrix(enc, quant_matrices.at(L.gate_h), 1, s.norm_buf, 0, s.ffn_y_buf, 0);
          encode_quant_matrix(enc, quant_matrices.at(L.up_h), 1, s.norm_buf, 0, s.ffn_y_buf, ffn_bytes);
          barrier();
          [enc setComputePipelineState:q_pipe_swiglu];
          [enc setBuffer:s.ffn_y_buf offset:0 atIndex:0];
          [enc setBuffer:s.ffn_y_buf offset:ffn_bytes atIndex:1];
          [enc setBuffer:s.ffn_z_buf offset:0 atIndex:2];
          [enc setBytes:&n_ffn length:sizeof(n_ffn) atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(((n_ffn + 3u) / 4u + 255u) / 256u, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        }
        barrier();

        encode_quant_matrix(enc, quant_matrices.at(L.down_h), 1, s.ffn_z_buf, 0, s.upd_buf, 0);
        barrier();

        // Fuse residual add with next layer's input RMSNorm (or final RMSNorm)
        if (li + 1 < m.layers) {
          [enc setComputePipelineState:q_pipe_add_rmsnorm];
          [enc setBuffer:s.x_buf offset:0 atIndex:0];
          [enc setBuffer:s.upd_buf offset:0 atIndex:1];
          [enc setBuffer:m.vec_buf offset:m.layer_list[li + 1].off_in_gain atIndex:2];
          [enc setBuffer:s.norm_buf offset:0 atIndex:3];
          [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:4];
          [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          barrier();
        } else if (write_logits != 0) {
          [enc setComputePipelineState:q_pipe_add_rmsnorm];
          [enc setBuffer:s.x_buf offset:0 atIndex:0];
          [enc setBuffer:s.upd_buf offset:0 atIndex:1];
          [enc setBuffer:m.vec_buf offset:m.off_final_gain atIndex:2];
          [enc setBuffer:s.norm_buf offset:0 atIndex:3];
          [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:4];
          [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          barrier();
          encode_quant_matrix(enc, ih->second, 1, s.norm_buf, 0, s.logits_buf, 0);
        }
      }
      [enc endEncoding];

      [cb commit];
      [cb waitUntilCompleted];
      ok = ([cb status] == MTLCommandBufferStatusCompleted) && !((uint32_t *)s.table.contents)[0];
      if (ok && write_logits != 0) {
        memcpy(dst.data, [s.logits_buf contents], m.vocab * sizeof(float));
      }
    }
  }
  pthread_mutex_unlock(&gpu_lock);
  if (ok) append.commit();
  else s.poisoned = true;
  return ok ? 0 : 5;
}

static bool ensure_gpu_prefill_scratch(QuantGpuModel &m, PrefillScratch &s, size_t need_m) {
  if (s.pre_cap >= need_m && s.pre_x_buf) return true;
  size_t cap_m = (need_m + 31) & ~size_t(31);
  size_t kv_w = m.kv_heads * m.head_dim;
  size_t qc = 2 * m.hk * m.dk + m.hv * m.dv;
  size_t zc = m.hv * m.dv;
  size_t proj_w = std::max(m.heads * 2 * m.head_dim + 2 * kv_w, qc + zc + 2 * m.hv);
  size_t attn_w = std::max(m.heads * m.head_dim, zc);
  size_t x_b = cap_m * m.width * sizeof(float);
  size_t proj_b = cap_m * proj_w * sizeof(float);
  size_t qrot_b = std::max(cap_m * m.heads * m.head_dim * sizeof(float), size_t(64));
  size_t attn_b = cap_m * attn_w * sizeof(float);
  size_t ffn_b = cap_m * m.ffn * sizeof(float);
  size_t cs_b = std::max(cap_m * m.rotary_pairs * 2 * sizeof(float), size_t(64));
  size_t xh_w = std::max(m.width, std::max(attn_w, m.ffn));
  size_t xh_b = cap_m * xh_w * 2u;
  size_t new_bytes = 3 * x_b + proj_b + qrot_b + attn_b + 2 * ffn_b + ffn_b + cs_b + xh_b;
  // Release old scratch before allocating replacement buffers so peak memory stays within budget.
  s.clear();
  pressure(m, new_bytes);
  if (!m.fits(new_bytes)) return false;

  pthread_mutex_lock(&gpu_lock);
  auto alloc_b = [&](size_t n) -> id<MTLBuffer> {
    return [device newBufferWithLength:n options:MTLResourceStorageModeShared];
  };
  id<MTLBuffer> bx = alloc_b(x_b);
  id<MTLBuffer> bn = alloc_b(x_b);
  id<MTLBuffer> bu = alloc_b(x_b);
  id<MTLBuffer> bp = alloc_b(proj_b);
  id<MTLBuffer> bqr = alloc_b(qrot_b);
  id<MTLBuffer> ba = alloc_b(attn_b);
  id<MTLBuffer> bfy = alloc_b(2 * ffn_b);
  id<MTLBuffer> bfz = alloc_b(ffn_b);
  id<MTLBuffer> bcs = alloc_b(cs_b);
  id<MTLBuffer> bxh = alloc_b(xh_b);
  pthread_mutex_unlock(&gpu_lock);
  if (!bx || !bn || !bu || !bp || !bqr || !ba || !bfy || !bfz || !bcs || !bxh) {
    return false;
  }
  s.pre_x_buf = bx;
  s.pre_norm_buf = bn;
  s.pre_upd_buf = bu;
  s.pre_proj_buf = bp;
  s.pre_q_rot_buf = bqr;
  s.pre_attn_buf = ba;
  s.pre_ffn_y_buf = bfy;
  s.pre_ffn_z_buf = bfz;
  s.pre_cos_sin_buf = bcs;
  s.pre_xh_buf = bxh;
  s.pre_cap = cap_m;
  s.pre_bytes = new_bytes;
  owned.add(new_bytes);
  return true;
}

static std::atomic<int> g_quant_progress_override{-1};

static bool quant_progress_enabled() {
  int ov = g_quant_progress_override.load(std::memory_order_relaxed);
  if (ov >= 0) return ov != 0;
  const char *v = getenv("TINLLM_PROGRESS");
  if (!v || v[0] == '\0') return false;
  if (strcmp(v, "0") == 0 || strcmp(v, "false") == 0 || strcmp(v, "FALSE") == 0 ||
      strcmp(v, "off") == 0 || strcmp(v, "OFF") == 0) {
    return false;
  }
  return true;
}

static size_t quant_gpu_set_progress(const size_t d[10]) {
  int mode = (d[0] == 0) ? 0 : (d[0] == 1 ? 1 : -1);
  g_quant_progress_override.store(mode, std::memory_order_relaxed);
  return 0;
}

#include "gguf-verify.h"
static size_t quant_gpu_prefill_chunk(const size_t d[10], const Slice s_in[3], Slice dst) {
  size_t model_h = d[0], sess_h = d[1], count = d[2], pos = d[3], write_logits = d[4];
  if (count == 0) return 1;
  uint32_t branch = 0, branch_hi = 0;
  if (count > 256 || s_in[0].len < count * 2) return 1;
  std::unique_lock<std::mutex> lock(resident_lock);
  std::vector<float> staged;
  // Avoid staging a chunk that cannot get even its first scratch allocation.
  {
    auto session = quant_gpu_sessions.find(sess_h);
    if (!quant_gpu_models.count(model_h) || session == quant_gpu_sessions.end() || session->second.model_h != model_h) return 1;
    if (d[5] == 2 && !GgVerify::branches(d[7], count, branch, branch_hi, quant_gpu_models.at(model_h).is_glimmer)) return 1;
    if (!quant_gpu_models.at(model_h).scratch.pre_cap && !owned_can_add(1)) return 4;
  }
  if (auto rc = stage_gpu_rows(lock, model_h, s_in[0].data, count, staged)) return rc;
  auto im = quant_gpu_models.find(model_h);
  auto is = quant_gpu_sessions.find(sess_h);
  if (im == quant_gpu_models.end() || is == quant_gpu_sessions.end()) return 1;
  QuantGpuModel &m = im->second;
  QuantGpuSession &s = is->second;
  if (s.poisoned || pos != s.committed_pos || s.model_h != model_h || count > 256 || pos > s.capacity || count > s.capacity - pos) return 1;
  if (s_in[0].len < count * 2) return 1;
  if (write_logits != 0 && dst.len < m.vocab) return 1;
  auto ie = quant_matrices.find(m.embed_h);
  auto ih = quant_matrices.find(m.head_h);
  if (ie == quant_matrices.end() || ih == quant_matrices.end()) return 1;

  GgVerify draft;
  if (!draft.prepare(m,s,count,d[5],dst)) return 6;
  KvAppend append(m, s, count);
  if (!append.prepare()) return 6;
  // resident_lock is held through waitUntilCompleted, leasing scratch exclusively.
  auto &scratch = m.scratch;
  if (!ensure_gpu_prefill_scratch(m, scratch, count)) return 4;

  if (m.is_glimmer && !m.disk && !ie->second.segs.empty() && ie->second.segs.front().mapped) {
    static bool prefetched_emb = false;
    if (!prefetched_emb) {
      prefetched_emb = true;
      auto &eseg = ie->second.segs.front();
      size_t page = getpagesize();
      size_t extent = (eseg.bytes + eseg.file_delta + page - 1) & ~(page - 1);
      madvise(eseg.mapped.get(), extent, MADV_WILLNEED);
    }
  }
  // Dequantize `count` embedding rows and compute `count` rows of RoPE cos/sin on CPU.
  float *x_dst = (float *)[scratch.pre_x_buf contents];
  float *cs_dst = (float *)[scratch.pre_cos_sin_buf contents];
  uint32_t leavesLeft = branch;
  size_t treeDepth[16] = {};
  size_t rowDepths[256] = {};
  size_t rowToks[256] = {};
  bool treeMode = (branch_hi & 0x80000000u) != 0u;
  uint64_t tree64 = uint64_t(branch) | (uint64_t(branch_hi) << 32);
  for (size_t r = 0; r < count; ++r) {
    size_t depth = r;
    if (treeMode) {
      depth = r == 0 ? 0 : treeDepth[GgVerify::treeParent(tree64, r)] + 1;
      treeDepth[r] = depth;
    } else if (r >= count - __builtin_popcount(branch)) {
      depth = __builtin_ctz(leavesLeft) / 4;
      leavesLeft &= leavesLeft-1;
    }
    size_t tok_id = 0;
    memcpy(&tok_id, s_in[0].data + r * 2, sizeof(size_t));
    if (tok_id >= m.vocab) return 1;
    rowDepths[r] = depth;
    rowToks[r] = tok_id;
  }
  auto prep_row = [&](size_t r) {
    size_t tok_id = rowToks[r];
    size_t depth = rowDepths[r];
    if (m.disk) memcpy(x_dst + r * m.width, staged.data() + r * m.width, m.width * sizeof(float));
    else quant_dequant_row_cpu(ie->second, tok_id, x_dst + r * m.width);
    if (m.is_glimmer) {
      float *row = x_dst + r * m.width;
      double sq = 0.0;
      for (size_t i = 0; i < m.width; ++i) sq += double(row[i]) * double(row[i]);
      float inv = 1.0f / sqrtf(float(sq / double(m.width)) + m.eps);
      for (size_t i = 0; i < m.width; ++i) row[i] *= inv;
    }
    float *cs = cs_dst + r * 2 * m.rotary_pairs;
    double freq = 1.0;
    for (size_t i = 0; i < m.rotary_pairs; ++i) {
      double angle = m.is_glimmer ? (double(pos + depth) * freq) : double(float(pos + depth) * float(freq));
      cs[i] = float(cos(angle));
      cs[m.rotary_pairs + i] = float(sin(angle));
      freq *= m.rope_ratio;
    }
  };
#ifdef __APPLE__
  if (count >= 4 && !m.disk) {
    dispatch_apply(count, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t r) {
      prep_row(r);
    });
  } else
#endif
  {
    for (size_t r = 0; r < count; ++r) prep_row(r);
  }

  size_t q_out = m.heads * 2 * m.head_dim;
  size_t kv_w = m.kv_heads * m.head_dim;
  size_t qc = 2 * m.hk * m.dk + m.hv * m.dv;
  size_t zc = m.hv * m.dv;
  size_t ffn_bytes = count * m.ffn * sizeof(float);
  float attn_scale = 1.0f / sqrtf(float(m.head_dim));
  RmsNormDescHost rms_d{uint32_t(m.width), m.eps};
  uint32_t n_ffn = uint32_t(count * m.ffn);

  pthread_mutex_lock(&gpu_lock);
  bool ok = false;
  bool submitted = false;
  double gpu_dt = 0.0;
  @autoreleasepool {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc =
        [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
    if (cb && enc) {
      append.resident(enc);
      auto barrier = [&]() {
        [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
      };
      bool gg_tile = gg_mpp_available() && (draft.features || count > 1);
      static id<MTLComputePipelineState> halfGate = nil;
      if (gg_tile && !halfGate) halfGate = load_pipeline(@"gg_swiglu_half");
      bool use_f16x = gg_tile || (count >= 16 && (q_pipe_gemm_q4_bf16_mpp_f16x || q_pipe_gemm_q8_bf16_mpp_f16x));
      auto cast_f16 = [&](id<MTLBuffer> src, uint32_t elems) {
        if (!use_f16x) return;
        [enc setComputePipelineState:q_pipe_f32_to_f16];
        [enc setBuffer:src offset:0 atIndex:0];
        [enc setBuffer:scratch.pre_xh_buf offset:0 atIndex:1];
        [enc setBytes:&elems length:sizeof(elems) atIndex:2];
        [enc dispatchThreadgroups:MTLSizeMake(((elems + 3u) / 4u + 255u) / 256u, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        barrier();
      };
      auto project = [&](size_t handle, id<MTLBuffer> x, id<MTLBuffer> y, size_t offset) {
        auto &q = quant_matrices.at(handle);
        if (gg_tile && gg_mpp_project(enc,m,q,count,scratch.pre_xh_buf,y,offset)) return;
        encode_quant_matrix_f16x(enc,q,count,scratch.pre_xh_buf,0,x,0,y,offset);
      };
      // Stage half inputs during residual normalization. Keep FP32 values
      // available for any projection that falls back to the vector path.
      static id<MTLComputePipelineState> stageNorm = nil;
      static id<MTLComputePipelineState> glimmerStageNorm = nil;
      if (draft.features && gg_tile && !stageNorm)
        stageNorm = load_pipeline(@"quant_add_rmsnorm_stage");
      if (m.is_glimmer && gg_tile && !glimmerStageNorm)
        glimmerStageNorm = load_pipeline(@"quant_post_norm_res_rmsnorm_stage");
      bool stage = draft.features && gg_tile && stageNorm;
      bool gstage = m.is_glimmer && gg_tile && glimmerStageNorm;
      struct PostNormStageDescHost {
        uint32_t width;
        float post_eps;
        float next_eps;
      };
      PostNormStageDescHost gsd{uint32_t(m.width), m.post_norm_eps, m.eps};
      auto glimmer_residual = [&](size_t post_gain, size_t next_gain) {
        [enc setComputePipelineState:glimmerStageNorm];
        [enc setBuffer:scratch.pre_x_buf offset:0 atIndex:0];
        [enc setBuffer:scratch.pre_upd_buf offset:0 atIndex:1];
        [enc setBuffer:m.vec_buf offset:post_gain atIndex:2];
        [enc setBuffer:m.vec_buf offset:next_gain atIndex:3];
        [enc setBuffer:scratch.pre_norm_buf offset:0 atIndex:4];
        [enc setBuffer:scratch.pre_xh_buf offset:0 atIndex:5];
        [enc setBytes:&gsd length:sizeof(gsd) atIndex:6];
        [enc dispatchThreadgroups:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        barrier();
      };
      auto residual = [&](size_t gain) {
        [enc setComputePipelineState:(stage ? stageNorm : q_pipe_add_rmsnorm)];
        [enc setBuffer:scratch.pre_x_buf offset:0 atIndex:0];
        [enc setBuffer:scratch.pre_upd_buf offset:0 atIndex:1];
        [enc setBuffer:m.vec_buf offset:gain atIndex:2];
        [enc setBuffer:scratch.pre_norm_buf offset:0 atIndex:3];
        [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:4];
        if (stage) [enc setBuffer:scratch.pre_xh_buf offset:0 atIndex:5];
        [enc dispatchThreadgroups:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        barrier();
      };
      // Layer 0 Input RMSNorm across all `count` rows
      [enc setComputePipelineState:q_pipe_rmsnorm];
      [enc setBuffer:scratch.pre_x_buf offset:0 atIndex:0];
      [enc setBuffer:m.vec_buf offset:m.layer_list[0].off_in_gain atIndex:1];
      [enc setBuffer:scratch.pre_norm_buf offset:0 atIndex:2];
      [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:3];
      [enc dispatchThreadgroups:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
      barrier();

      for (size_t li = 0; li < m.layers; ++li) {
        const QuantGpuLayer &L = m.layer_list[li];
        if (m.is_glimmer) {
          if (!li || !gstage) cast_f16(scratch.pre_norm_buf, uint32_t(count * m.width));
          size_t q_w = m.heads * m.head_dim;
          project(L.q_h, scratch.pre_norm_buf, scratch.pre_proj_buf, 0);
          project(L.k_h, scratch.pre_norm_buf, scratch.pre_proj_buf, count * q_w * 4);
          project(L.v_h, scratch.pre_norm_buf, scratch.pre_proj_buf, count * (q_w + kv_w) * 4);
          project(L.attn_gate_h, scratch.pre_norm_buf, scratch.pre_proj_buf, count * (q_w + 2 * kv_w) * 4);
          barrier();

          QkRopeGlimmerDescHost qkd{
              uint32_t(m.heads), uint32_t(m.kv_heads), uint32_t(m.head_dim),
              uint32_t(m.rotary_pairs), uint32_t(pos), uint32_t(count),
              uint32_t(m.full_layers), uint32_t(L.full_or_lin_idx),
              uint32_t(s.kv_format), L.is_sliding ? 1u : 0u, m.eps
          };
          static id<MTLComputePipelineState> qkRope128Bf16 = nil;
          if (!qkRope128Bf16 && s.kv_format == KvFormat::BF16)
            qkRope128Bf16 = load_pipeline(@"quant_qk_rope_store_glimmer_128_bf16");
          bool useQkFast = s.kv_format == KvFormat::BF16 && m.head_dim == 128 &&
                           m.rotary_pairs <= 64 && qkRope128Bf16;
          [enc setComputePipelineState:(useQkFast ? qkRope128Bf16 : q_pipe_qk_rope_glimmer)];
          [enc setBuffer:scratch.pre_proj_buf offset:0 atIndex:0];
          [enc setBuffer:m.vec_buf offset:L.off_qgain atIndex:1];
          [enc setBuffer:m.vec_buf offset:L.off_kgain atIndex:2];
          [enc setBuffer:scratch.pre_cos_sin_buf offset:0 atIndex:3];
          [enc setBuffer:scratch.pre_q_rot_buf offset:0 atIndex:4];
          [enc setBuffer:append.pool.addresses offset:0 atIndex:5];
          [enc setBuffer:s.table offset:0 atIndex:6];
          [enc setBytes:&qkd length:sizeof(qkd) atIndex:7];
          [enc dispatchThreadgroups:MTLSizeMake(m.heads + m.kv_heads, count, 1)
              threadsPerThreadgroup:MTLSizeMake(useQkFast ? 32u : 128u, 1, 1)];
          barrier();

          GqaBatchDescHost gd{
              uint32_t(m.heads), uint32_t(m.kv_heads), uint32_t(m.head_dim),
              uint32_t(pos), uint32_t(count), uint32_t(m.full_layers),
              uint32_t(L.full_or_lin_idx), uint32_t(s.kv_format), attn_scale, branch,
              L.is_sliding ? m.sliding_window : 0u, gg_tile ? 3u : 1u, branch_hi
          };
          static id<MTLComputePipelineState> gqa16x128 = nil;
          if (!gqa16x128 && s.kv_format == KvFormat::BF16)
            gqa16x128 = load_pipeline(@"quant_gqa_attend_batch_bf16_16x128");
          bool use16x128 = s.kv_format == KvFormat::BF16 && m.head_dim == 128 && count <= 16 && gqa16x128;
          [enc setComputePipelineState:(use16x128 ? gqa16x128 : quant_attention[unsigned(s.kv_format)].batch)];
          [enc setBuffer:scratch.pre_q_rot_buf offset:0 atIndex:0];
          [enc setBuffer:scratch.pre_proj_buf offset:count * (q_w + 2 * kv_w) * 4 atIndex:1];
          [enc setBuffer:append.pool.addresses offset:0 atIndex:2];
          [enc setBuffer:s.table offset:0 atIndex:3];
          [enc setBuffer:scratch.pre_attn_buf offset:0 atIndex:4];
          [enc setBytes:&gd length:sizeof(gd) atIndex:5];
          [enc setBuffer:(gg_tile ? scratch.pre_xh_buf : scratch.pre_attn_buf) offset:0 atIndex:6];
          [enc dispatchThreadgroups:MTLSizeMake(m.heads, use16x128 ? 1u : (count + 31u) / 32u, 1)
              threadsPerThreadgroup:MTLSizeMake(use16x128 ? 64u : 128u, 1, 1)];
          barrier();

          if (!gg_tile) cast_f16(scratch.pre_attn_buf, uint32_t(count * q_w));
          project(L.o_h, scratch.pre_attn_buf, scratch.pre_upd_buf, 0);
          barrier();

          PostNormResDescHost pnd{uint32_t(m.width), m.post_norm_eps};
          if (gstage) {
            glimmer_residual(L.off_post_attn_gain, L.off_post_gain);
          } else {
            [enc setComputePipelineState:q_pipe_post_norm_res];
            [enc setBuffer:scratch.pre_x_buf offset:0 atIndex:0];
            [enc setBuffer:scratch.pre_upd_buf offset:0 atIndex:1];
            [enc setBuffer:m.vec_buf offset:L.off_post_attn_gain atIndex:2];
            [enc setBytes:&pnd length:sizeof(pnd) atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            barrier();

            [enc setComputePipelineState:q_pipe_rmsnorm];
            [enc setBuffer:scratch.pre_x_buf offset:0 atIndex:0];
            [enc setBuffer:m.vec_buf offset:L.off_post_gain atIndex:1];
            [enc setBuffer:scratch.pre_norm_buf offset:0 atIndex:2];
            [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            barrier();

            cast_f16(scratch.pre_norm_buf, uint32_t(count * m.width));
          }
          project(L.gate_h, scratch.pre_norm_buf, scratch.pre_ffn_y_buf, 0);
          project(L.up_h, scratch.pre_norm_buf, scratch.pre_ffn_y_buf, ffn_bytes);
          barrier();

          auto &down = quant_matrices.at(L.down_h);
          auto downPipe = gg_tile && halfGate ? gg_mpp_pipeline(m, down, count, scratch.pre_xh_buf) : nil;
          bool direct = downPipe != nil;
          [enc setComputePipelineState:(direct ? halfGate : q_pipe_swiglu)];
          [enc setBuffer:scratch.pre_ffn_y_buf offset:0 atIndex:0];
          [enc setBuffer:scratch.pre_ffn_y_buf offset:ffn_bytes atIndex:1];
          [enc setBuffer:(direct ? scratch.pre_xh_buf : scratch.pre_ffn_z_buf) offset:0 atIndex:2];
          [enc setBytes:&n_ffn length:sizeof(n_ffn) atIndex:3];
          [enc dispatchThreadgroups:MTLSizeMake(((n_ffn + 3u) / 4u + 255u) / 256u, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          barrier();

          if (direct) {
            gg_mpp_encode(enc, downPipe, down, count, scratch.pre_xh_buf, scratch.pre_upd_buf, 0);
          } else {
            cast_f16(scratch.pre_ffn_z_buf, n_ffn);
            project(L.down_h, scratch.pre_ffn_z_buf, scratch.pre_upd_buf, 0);
          }
          barrier();

          if (li + 1 < m.layers) {
            if (gstage) {
              glimmer_residual(L.off_post_ffn_gain, m.layer_list[li + 1].off_in_gain);
              draft.tap(enc, li, scratch.pre_x_buf, count);
            } else {
              [enc setComputePipelineState:q_pipe_post_norm_res];
              [enc setBuffer:scratch.pre_x_buf offset:0 atIndex:0];
              [enc setBuffer:scratch.pre_upd_buf offset:0 atIndex:1];
              [enc setBuffer:m.vec_buf offset:L.off_post_ffn_gain atIndex:2];
              [enc setBytes:&pnd length:sizeof(pnd) atIndex:3];
              [enc dispatchThreadgroups:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
              barrier();

              draft.tap(enc, li, scratch.pre_x_buf, count);

              [enc setComputePipelineState:q_pipe_rmsnorm];
              [enc setBuffer:scratch.pre_x_buf offset:0 atIndex:0];
              [enc setBuffer:m.vec_buf offset:m.layer_list[li + 1].off_in_gain atIndex:1];
              [enc setBuffer:scratch.pre_norm_buf offset:0 atIndex:2];
              [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:3];
              [enc dispatchThreadgroups:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
              barrier();
            }
          } else if (draft.verify) {
            if (gstage) {
              glimmer_residual(L.off_post_ffn_gain, m.off_final_gain);
            } else {
              [enc setComputePipelineState:q_pipe_post_norm_res];
              [enc setBuffer:scratch.pre_x_buf offset:0 atIndex:0];
              [enc setBuffer:scratch.pre_upd_buf offset:0 atIndex:1];
              [enc setBuffer:m.vec_buf offset:L.off_post_ffn_gain atIndex:2];
              [enc setBytes:&pnd length:sizeof(pnd) atIndex:3];
              [enc dispatchThreadgroups:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
              barrier();

              [enc setComputePipelineState:q_pipe_rmsnorm];
              [enc setBuffer:scratch.pre_x_buf offset:0 atIndex:0];
              [enc setBuffer:m.vec_buf offset:m.off_final_gain atIndex:1];
              [enc setBuffer:scratch.pre_norm_buf offset:0 atIndex:2];
              [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:3];
              [enc dispatchThreadgroups:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
              barrier();

              cast_f16(scratch.pre_norm_buf, uint32_t(count * m.width));
            }
            static id<MTLComputePipelineState> verifyHeadPh12 = nil;
            static id<MTLComputePipelineState> verifyArgmaxShards = nil;
            if (!verifyHeadPh12 && gg_mpp_available())
              verifyHeadPh12 = load_pipeline(@"gg_verify_head_argmax_ph12");
            if (!verifyArgmaxShards && gg_mpp_available())
              verifyArgmaxShards = load_pipeline(@"gg_verify_argmax_shards");
            if (gstage && verifyHeadPh12 && verifyArgmaxShards && draft.best_ids &&
                count <= 16 && ih->second.gg_type == 12 &&
                ih->second.out_rows == 202048 && gg_rearrange(ih->second, m)) {
              uint32_t vshape[4] = {uint32_t(ih->second.in_cols), uint32_t(ih->second.out_rows),
                                    uint32_t(count), 202048u};
              [enc setComputePipelineState:verifyHeadPh12];
              [enc setBuffer:ih->second.segs.front().metal offset:0 atIndex:0];
              [enc setBuffer:scratch.pre_xh_buf offset:0 atIndex:1];
              [enc setBuffer:draft.scores offset:0 atIndex:2];
              [enc setBytes:vshape length:sizeof(vshape) atIndex:3];
              [enc dispatchThreadgroups:MTLSizeMake(256, 1, 1)
                  threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
              barrier();
              [enc setComputePipelineState:verifyArgmaxShards];
              [enc setBuffer:draft.scores offset:0 atIndex:0];
              [enc setBuffer:draft.best_ids offset:0 atIndex:1];
              [enc dispatchThreadgroups:MTLSizeMake(count, 1, 1)
                  threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            } else {
              project(m.head_h, scratch.pre_norm_buf, draft.scores, 0);
              draft.encodeArgmax(enc, count);
            }
          } else if (write_logits != 0) {
            size_t last_off = (count - 1) * m.width * sizeof(float);
            if (gstage) {
              [enc setComputePipelineState:glimmerStageNorm];
              [enc setBuffer:scratch.pre_x_buf offset:last_off atIndex:0];
              [enc setBuffer:scratch.pre_upd_buf offset:last_off atIndex:1];
              [enc setBuffer:m.vec_buf offset:L.off_post_ffn_gain atIndex:2];
              [enc setBuffer:m.vec_buf offset:m.off_final_gain atIndex:3];
              [enc setBuffer:s.norm_buf offset:0 atIndex:4];
              [enc setBuffer:scratch.pre_xh_buf offset:0 atIndex:5];
              [enc setBytes:&gsd length:sizeof(gsd) atIndex:6];
              [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
              barrier();
              if (!gg_mpp_project(enc, m, ih->second, 1, scratch.pre_xh_buf, s.logits_buf, 0)) {
                encode_quant_matrix(enc, ih->second, 1, s.norm_buf, 0, s.logits_buf, 0);
              }
            } else {
              [enc setComputePipelineState:q_pipe_post_norm_res];
              [enc setBuffer:scratch.pre_x_buf offset:last_off atIndex:0];
              [enc setBuffer:scratch.pre_upd_buf offset:last_off atIndex:1];
              [enc setBuffer:m.vec_buf offset:L.off_post_ffn_gain atIndex:2];
              [enc setBytes:&pnd length:sizeof(pnd) atIndex:3];
              [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
              barrier();

              [enc setComputePipelineState:q_pipe_rmsnorm];
              [enc setBuffer:scratch.pre_x_buf offset:last_off atIndex:0];
              [enc setBuffer:m.vec_buf offset:m.off_final_gain atIndex:1];
              [enc setBuffer:s.norm_buf offset:0 atIndex:2];
              [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:3];
              [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
              barrier();

              encode_quant_matrix(enc, ih->second, 1, s.norm_buf, 0, s.logits_buf, 0);
            }
            barrier();
            LogitCapDescHost lcd{uint32_t(m.vocab), m.logit_scale, m.logit_softcap};
            [enc setComputePipelineState:q_pipe_logit_cap];
            [enc setBuffer:s.logits_buf offset:0 atIndex:0];
            [enc setBytes:&lcd length:sizeof(lcd) atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake((m.vocab + 255u) / 256u, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          }
          continue;
        }
        if (!li || !stage) cast_f16(scratch.pre_norm_buf, uint32_t(count * m.width));

        if (L.is_full) {
          project(L.q_h, scratch.pre_norm_buf, scratch.pre_proj_buf, 0);
          project(L.k_h, scratch.pre_norm_buf, scratch.pre_proj_buf, count * q_out * 4);
          project(L.v_h, scratch.pre_norm_buf, scratch.pre_proj_buf, count * (q_out + kv_w) * 4);
          barrier();

          QkRopeBatchDescHost qkd{
              uint32_t(m.heads), uint32_t(m.kv_heads), uint32_t(m.head_dim),
              uint32_t(m.rotary_pairs), uint32_t(pos), uint32_t(count),
              uint32_t(m.full_layers), uint32_t(L.full_or_lin_idx),
              uint32_t(s.kv_format), m.eps
          };
          [enc setComputePipelineState:q_pipe_qk_rope_batch];
          [enc setBuffer:scratch.pre_proj_buf offset:0 atIndex:0];
          [enc setBuffer:m.vec_buf offset:L.off_qgain atIndex:1];
          [enc setBuffer:m.vec_buf offset:L.off_kgain atIndex:2];
          [enc setBuffer:scratch.pre_cos_sin_buf offset:0 atIndex:3];
          [enc setBuffer:scratch.pre_q_rot_buf offset:0 atIndex:4];
          [enc setBuffer:append.pool.addresses offset:0 atIndex:5];
          [enc setBuffer:s.table offset:0 atIndex:6];
          [enc setBytes:&qkd length:sizeof(qkd) atIndex:7];
          [enc dispatchThreadgroups:MTLSizeMake(m.heads + m.kv_heads, count, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          barrier();

          GqaBatchDescHost gd{
              uint32_t(m.heads), uint32_t(m.kv_heads), uint32_t(m.head_dim),
              uint32_t(pos), uint32_t(count), uint32_t(m.full_layers),
              uint32_t(L.full_or_lin_idx), uint32_t(s.kv_format), attn_scale, branch, 0u, gg_tile ? 2u : 0u, branch_hi
          };
          [enc setComputePipelineState:quant_attention[unsigned(s.kv_format)].batch];
          [enc setBuffer:scratch.pre_q_rot_buf offset:0 atIndex:0];
          [enc setBuffer:scratch.pre_proj_buf offset:0 atIndex:1];
          [enc setBuffer:append.pool.addresses offset:0 atIndex:2];
          [enc setBuffer:s.table offset:0 atIndex:3];
          [enc setBuffer:scratch.pre_attn_buf offset:0 atIndex:4];
          [enc setBytes:&gd length:sizeof(gd) atIndex:5];
          [enc setBuffer:(gg_tile ? scratch.pre_xh_buf : scratch.pre_attn_buf) offset:0 atIndex:6];
          [enc dispatchThreadgroups:MTLSizeMake(m.heads, (count + 31u) / 32u, 1)
              threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          barrier();

          if (!gg_tile) cast_f16(scratch.pre_attn_buf, uint32_t(count * m.heads * m.head_dim));
          project(L.o_h, scratch.pre_attn_buf, scratch.pre_upd_buf, 0);
          barrier();
        } else {
          project(L.qkv_h, scratch.pre_norm_buf, scratch.pre_proj_buf, 0);
          project(L.z_h, scratch.pre_norm_buf, scratch.pre_proj_buf, count * qc * 4);
          project(L.a_h, scratch.pre_norm_buf, scratch.pre_proj_buf, count * (qc + zc) * 4);
          project(L.b_h, scratch.pre_norm_buf, scratch.pre_proj_buf, count * (qc + zc + m.hv) * 4);
          barrier();

          DeltaBatchConvDescHost cd{
              uint32_t(qc), uint32_t(count),
              uint32_t(L.full_or_lin_idx * 4 * qc), uint32_t(pos), uint32_t(draft.verify ? s.conv_hist.length / 4 : 0), branch
          };
          [enc setComputePipelineState:q_pipe_delta_conv_batch];
          [enc setBuffer:scratch.pre_proj_buf offset:0 atIndex:0];
          [enc setBuffer:s.conv_hist offset:0 atIndex:1];
          [enc setBuffer:m.vec_buf offset:L.off_conv atIndex:2];
          [enc setBytes:&cd length:sizeof(cd) atIndex:3];
          [enc setBuffer:(draft.conv ?: s.conv_hist) offset:0 atIndex:4];
          [enc dispatchThreadgroups:MTLSizeMake((qc + 255u) / 256u, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          barrier();

          DeltaBatchRecDescHost rd{
              uint32_t(m.hk), uint32_t(m.hv), uint32_t(m.dk), uint32_t(m.dv),
              uint32_t(qc), uint32_t(count),
              uint32_t(L.full_or_lin_idx * m.hv * m.dv * m.dk), m.eps, ie->second.gg_type, draft.heads, branch
          };
          [enc setComputePipelineState:q_pipe_delta_rec_batch];
          [enc setBuffer:scratch.pre_proj_buf offset:0 atIndex:0];
          [enc setBuffer:scratch.pre_proj_buf offset:count * qc * 4 atIndex:1];
          [enc setBuffer:scratch.pre_proj_buf offset:count * (qc + zc) * 4 atIndex:2];
          [enc setBuffer:scratch.pre_proj_buf offset:count * (qc + zc + m.hv) * 4 atIndex:3];
          [enc setBuffer:m.vec_buf offset:L.off_decay atIndex:4];
          [enc setBuffer:m.vec_buf offset:L.off_bias atIndex:5];
          [enc setBuffer:m.vec_buf offset:L.off_gain atIndex:6];
          [enc setBuffer:s.rec_mem offset:0 atIndex:7];
          [enc setBuffer:scratch.pre_attn_buf offset:0 atIndex:8];
          [enc setBytes:&rd length:sizeof(rd) atIndex:9];
          [enc setBuffer:(draft.rec ?: s.rec_mem) offset:0 atIndex:10];
          [enc dispatchThreadgroups:MTLSizeMake(m.hv, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          barrier();

          cast_f16(scratch.pre_attn_buf, uint32_t(count * zc));
          project(L.out_h, scratch.pre_attn_buf, scratch.pre_upd_buf, 0);
          barrier();
        }

        // Residual add + Post RMSNorm across all `count` rows
        residual(L.off_post_gain);

        // FFN: concurrent gate + up GEMM, SwiGLU, down GEMM
        if (!stage) cast_f16(scratch.pre_norm_buf, uint32_t(count * m.width));
        project(L.gate_h, scratch.pre_norm_buf, scratch.pre_ffn_y_buf, 0);
        project(L.up_h, scratch.pre_norm_buf, scratch.pre_ffn_y_buf, ffn_bytes);
        barrier();

        // Only skip the FP32 activation when the down projection is
        // guaranteed to consume the staged half tile.
        auto &down = quant_matrices.at(L.down_h);
        auto downPipe = gg_tile && halfGate ? gg_mpp_pipeline(m, down, count, scratch.pre_xh_buf) : nil;
        bool direct = downPipe != nil;
        [enc setComputePipelineState:(direct ? halfGate : q_pipe_swiglu)];
        [enc setBuffer:scratch.pre_ffn_y_buf offset:0 atIndex:0];
        [enc setBuffer:scratch.pre_ffn_y_buf offset:ffn_bytes atIndex:1];
        [enc setBuffer:(direct ? scratch.pre_xh_buf : scratch.pre_ffn_z_buf) offset:0 atIndex:2];
        [enc setBytes:&n_ffn length:sizeof(n_ffn) atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(((n_ffn + 3u) / 4u + 255u) / 256u, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        barrier();

        if (direct) {
          gg_mpp_encode(enc, downPipe, down, count, scratch.pre_xh_buf, scratch.pre_upd_buf, 0);
        } else {
          cast_f16(scratch.pre_ffn_z_buf, n_ffn);
          project(L.down_h, scratch.pre_ffn_z_buf, scratch.pre_upd_buf, 0);
        }
        barrier();

        if (li + 1 < m.layers) {
          residual(m.layer_list[li + 1].off_in_gain);
          draft.tap(enc,li,scratch.pre_x_buf,count);
        } else if (draft.verify) {
          residual(m.off_final_gain);
          if (!stage) cast_f16(scratch.pre_norm_buf, uint32_t(count * m.width));
          project(m.head_h, scratch.pre_norm_buf, draft.scores, 0);
          draft.encodeArgmax(enc, count);
        } else if (write_logits != 0) {
          // Only normalize + project the final token (row count - 1)!
          size_t last_off = (count - 1) * m.width * sizeof(float);
          [enc setComputePipelineState:q_pipe_add_rmsnorm];
          [enc setBuffer:scratch.pre_x_buf offset:last_off atIndex:0];
          [enc setBuffer:scratch.pre_upd_buf offset:last_off atIndex:1];
          [enc setBuffer:m.vec_buf offset:m.off_final_gain atIndex:2];
          [enc setBuffer:s.norm_buf offset:0 atIndex:3];
          [enc setBytes:&rms_d length:sizeof(rms_d) atIndex:4];
          [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          barrier();
          encode_quant_matrix(enc, ih->second, 1, s.norm_buf, 0, s.logits_buf, 0);
        }
      }
      [enc endEncoding];
      submitted = true;
      [cb commit];
      [cb waitUntilCompleted];
      ok = ([cb status] == MTLCommandBufferStatusCompleted) && !((uint32_t *)s.table.contents)[0];
      if (ok && write_logits != 0) {
        memcpy(dst.data, [s.logits_buf contents], m.vocab * sizeof(float));
      }
      if (ok) {
        gpu_dt = [cb GPUEndTime] - [cb GPUStartTime];
      }
    }
  }
  if (ok) ok = draft.finish(s, append, s_in[0], dst, count, branch, branch_hi);
  pthread_mutex_unlock(&gpu_lock);
  if (ok) append.commit();
  else if (submitted) s.poisoned = true;
  if (ok && quant_progress_enabled()) {
    size_t end_pos = pos + count;
    if ((end_pos % 256u) < count) {
      double tps = (gpu_dt > 1e-6) ? (double(count) / gpu_dt) : 0.0;
      fprintf(stderr, "  [prefill] pos=%zu (%.1f tok/s)\n", end_pos, tps);
      fflush(stderr);
    }
  }
  return ok ? 0 : (submitted ? 5 : 4);
}

static size_t quant_gpu_cache_restore(const size_t d[10], const Slice s[3],
                                     const QuantDraftPrefix &draft = {}) {
  size_t model_h = d[0], sess_h = d[1], prompt_len = d[2], now_ms = d[3], ttl_ms = d[4];
  if (prompt_len <= 1 || prompt_len > s[0].len / 2) return 0;
  std::lock_guard<std::mutex> lock(resident_lock);
  auto im = quant_gpu_models.find(model_h);
  auto is = quant_gpu_sessions.find(sess_h);
  if (im == quant_gpu_models.end() || is == quant_gpu_sessions.end()) return 0;
  QuantGpuModel &m = im->second;
  QuantGpuSession &sess = is->second;
  if (sess.poisoned || sess.model_h != model_h || m.snaps.empty()) return 0;

  // Sweep expired snapshots first
  if (ttl_ms > 0) {
    for (size_t i = m.snaps.size(); i > 0; --i) {
      auto &sn = m.snaps[i - 1];
      if (now_ms >= sn.saved_ms && (now_ms - sn.saved_ms) > ttl_ms) {
        discard_snap(m, i - 1);
      }
    }
    if (m.snaps.empty()) return 0;
  }

  size_t best_idx = SIZE_MAX, best_pos = 0;
  for (size_t i = 0; i < m.snaps.size(); ++i) {
    const auto &sn = m.snaps[i];
    if (sn.kv_format != sess.kv_format || sn.draft_parent != draft.parent) continue;
    if (sn.pos == 0 || sn.pos >= prompt_len || sn.pos > sess.capacity) continue;
    if (sn.pos <= best_pos) continue;
    if (memcmp(sn.tokens.data(), s[0].data, sn.pos * sizeof(size_t)) == 0) {
      best_idx = i;
      best_pos = sn.pos;
    }
  }
  if (best_idx == SIZE_MAX) return 0;
  auto &sn = m.snaps[best_idx];
  sn.last_used = ++m.snap_tick;
  sn.saved_ms = now_ms;

  auto &pool = m.pools[unsigned(sess.kv_format)];
  for (auto id : sn.blocks) ++pool.meta(id).session_refs;
  drop_blocks(m, sess);
  sess.blocks = sn.blocks;
  if (!sn.blocks.empty()) memcpy((uint32_t *)sess.table.contents + 1, sn.blocks.data(), sn.blocks.size() * sizeof(uint32_t));
  sess.committed_pos = sn.pos;
  size_t restored = sn.pos;
  memcpy(sess.rec_mem.contents, sn.state.get(), sess.rec_mem.length);
  memcpy(sess.conv_hist.contents, sn.state.get() + sess.rec_mem.length, sess.conv_hist.length);
  draft.transfer(sn.state.get() + sess.rec_mem.length + sess.conv_hist.length, restored, true);
  trim_cache(m);
  return restored;
}

static size_t quant_gpu_cache_save(const size_t d[10], const Slice s[3],
                                     const QuantDraftPrefix &draft = {}) {
  size_t model_h = d[0], sess_h = d[1], pos = d[2], max_bytes = d[3], now_ms = d[5];
  std::lock_guard<std::mutex> lock(resident_lock);
  auto im = quant_gpu_models.find(model_h);
  auto is = quant_gpu_sessions.find(sess_h);
  if (im == quant_gpu_models.end() || is == quant_gpu_sessions.end()) return 0;
  QuantGpuModel &m = im->second;
  const QuantGpuSession &sess = is->second;
  if (sess.poisoned || sess.model_h != model_h) return 0;
  m.budget = max_bytes;
  trim_cache(m);
  if (!max_bytes || !pos || pos != sess.committed_pos || s[0].len < pos * 2) return 0;

  for (auto &sn : m.snaps) {
    if (sn.draft_parent == draft.parent && sn.kv_format == sess.kv_format && sn.pos == pos &&
        memcmp(sn.tokens.data(), s[0].data, pos * sizeof(size_t)) == 0) {
      sn.last_used = ++m.snap_tick;
      sn.saved_ms = now_ms;
      return 1;
    }
  }
  size_t rec_b = [sess.rec_mem length], conv_b = [sess.conv_hist length];
  size_t need = rec_b + conv_b + draft.bytes(pos) + pos * sizeof(size_t)
              + sess.blocks.size() * sizeof(uint32_t);
  if (need > max_bytes || (d[4] && need > d[4])) return 0;
  // After session close, the checkpoint also pays for its target blocks.
  // Keep a shorter hit if the longer draft checkpoint could never fit.
  if (draft.parent && sess.blocks.size() * m.pools[unsigned(sess.kv_format)].block_bytes > max_bytes - need)
    return 0;
  while (cache_used(m) > max_bytes - need && evict_oldest(m)) {}
  pressure(m, need);
  if (!m.fits(need, false)) return 0;

  QuantHybridSnap sn;
  try {
    m.snaps.reserve(m.snaps.size() + 1);
    sn.tokens.resize(pos);
    sn.blocks = sess.blocks;
  } catch (const std::bad_alloc &) {
    return 0;
  }
  memcpy(sn.tokens.data(), s[0].data, pos * sizeof(size_t));
  sn.pos = pos;
  sn.kv_format = sess.kv_format;
  sn.last_used = ++m.snap_tick;
  sn.saved_ms = now_ms;
  sn.draft_parent = draft.parent;
  sn.state_bytes = rec_b + conv_b + draft.bytes(pos);
  sn.state.reset(new (std::nothrow) uint8_t[sn.state_bytes]);
  if (!sn.state) return 0;
  auto &pool = m.pools[unsigned(sess.kv_format)];
  for (auto id : sn.blocks) ++pool.meta(id).checkpoint_refs;
  memcpy(sn.state.get(), sess.rec_mem.contents, rec_b);
  memcpy(sn.state.get() + rec_b, sess.conv_hist.contents, conv_b);
  draft.transfer(sn.state.get() + rec_b + conv_b, pos, false);
  size_t sb = sn.bytes();
  m.snap_bytes += sb;
  owned.add(sb);
  m.snaps.push_back(std::move(sn));
  return 1;
}

static size_t quant_gpu_cache_configure(const size_t d[10]) {
  size_t model_h = d[0], max_bytes = d[1];
  std::lock_guard<std::mutex> lock(resident_lock);
  auto im = quant_gpu_models.find(model_h);
  if (im == quant_gpu_models.end()) return 0;
  QuantGpuModel &m = im->second;
  m.budget = max_bytes;
  trim_cache(m);
  return 0;
}

static size_t quant_gpu_lifecycle(const size_t d[10]) {
  size_t key = d[0], kind = d[1];
  std::lock_guard<std::mutex> lock(resident_lock);
  if (kind == 0) quant_gpu_models.erase(key);
  else {
    auto session = quant_gpu_sessions.find(key);
    if (session == quant_gpu_sessions.end()) return 0;
    auto model = quant_gpu_models.find(session->second.model_h);
    if (model != quant_gpu_models.end()) {
      drop_blocks(model->second, session->second);
      trim_cache(model->second);
    }
    quant_gpu_sessions.erase(session);
  }
  return 0;
}
