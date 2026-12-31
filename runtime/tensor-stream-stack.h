// Resident FP32 four-stream prefill. Each layer has two mixing stages,
// two low-rank output groups, a shared KV head and a shared expert.
// The host owns the committed cache. No writeback until the command succeeds.
struct StreamShape {
  size_t m, w, h, heads, dim, capacity, layers, experts;
  size_t q() const { return heads * dim; }
  size_t high() const { return m * std::max({q(), 3*h, w}); }
  size_t low() const { return m * std::max(q(), 3*w); }
  size_t cache() const { return layers * m * dim; }
  size_t words() const { return layers * capacity * dim + w; }
  bool supported() const {
    return m && m <= capacity && capacity <= 65536 && m <= 4096 &&
           !(m % 32) && w >= dim && w <= 4096 && !(w % 32) && h && h <= 16384 &&
           !(h % 32) && heads && heads <= 64 && !(heads % 2) && dim == 96 &&
           layers && layers <= 128 && experts >= 2 && experts <= 32 &&
           (experts+1)*w*h <= (1u<<26);
  }
  // Count active expert and attention products. The aligned tile shape
  // alone is insufficient to amortize a synchronous stack submission.
  bool worthwhile() const {
    size_t active = 9*w*h + w*w + w*q()/2 + w*dim + q()*w/4;
    return m >= 128 && double(active)*layers*m >= (1u<<30);
  }
  void sizes(size_t *out) const {
    out[0] = 4*m*w;
    out[1] = low()+m*(24+4)+experts*(m+1);
    out[2] = high();
    out[3] = cache()+32*m+1;
  }
};

enum StreamWeight {
  AttnGain, FfnGain, AttnMix, AttnScale, AttnBase, FfnMix, FfnScale, FfnBase,
  QGain, KVGain, QA, QB, KV, O0, O1, OB, Router, Bias, Gates, Ups, Downs, StreamCount
};

struct StreamWeights {
  const StreamShape &s;
  const float *ids;
  size_t bytes = 0;
  Resident *get(size_t index) const {
    size_t key;
    memcpy(&key,ids+2*index,sizeof key);
    return find_resident(key);
  }
  bool bind(size_t &at, size_t rows, size_t cols) {
    bytes += rows*cols*sizeof(float);
    // The cold planner walks exactly the same layout without handles.
    if (!ids) return true;
    auto r = get(at++);
    return block_array(r,rows,cols) && !r->panels16 && r->bind() && r->eligible();
  }
  bool validate() {
    size_t i = 0, w = s.w, e = s.experts, h = s.h;
    for (size_t l=0;l<s.layers;++l) {
      if (!bind(i,1,w) || !bind(i,1,w)) return false;
      for (int j=0;j<2;++j)
        if (!bind(i,4*w,24) || !bind(i,1,3) || !bind(i,1,24)) return false;
      if (!bind(i,1,w/2) || !bind(i,1,s.dim) || !bind(i,w,w/2) ||
          !bind(i,w/2,s.q()) || !bind(i,w,s.dim) ||
          !bind(i,s.q()/2,w/4) || !bind(i,s.q()/2,w/4) || !bind(i,w/2,w) ||
          !bind(i,w,e) || !bind(i,1,e) || !bind(i,(e+1)*w,h) ||
          !bind(i,(e+1)*w,h) || !bind(i,(e+1)*h,w)) return false;
    }
    return bind(i,4*w,4) && bind(i,1,1) && bind(i,1,4) && bind(i,1,w);
  }
};

#include "tensor-stream-encode.h"

static bool stream_submit(const StreamShape &s, const Slice *args, Slice dst,
                          uint32_t eps) {
  size_t sizes[4];
  s.sizes(sizes);
  StreamWeights weights{s,args[0].data};
  if (!reserve_sizes(sizes) || !weights.validate()) return false;
  auto data=static_cast<float *>(buffers[3].contents);
  if (!stage(static_cast<float *>(buffers[2].contents),args[1].data,s.w,s.m,s.w) ||
      !stage(data+s.cache(),args[2].data,16,2*s.m,16)) return false;
  auto cmd=[queue commandBuffer];
  auto enc=[cmd computeCommandEncoder];
  if (!enc) return false;
  StreamEncoder stack{s,weights,enc,uint32_t(s.m),uint32_t(s.w),eps};
  auto flag=static_cast<uint32_t *>(buffers[3].contents)+stack.bad.offset;
  *flag=0;
  bool ok=stack.run();
  [enc endEncoding];
  if (!ok || !row_submit(cmd) || *flag) {
    if (trace & 2) fprintf(stderr,"tensor path=stream-rejected calls=%zu flag=%u\n",stack.calls,*flag);
    return false;
  }
  copy_rows(dst.data,s.capacity*s.dim,data,s.m*s.dim,s.layers,s.m*s.dim);
  auto norm=static_cast<float *>(stack.low.buf.contents)+stack.low.offset;
  memcpy(dst.data+s.words()-s.w,norm,s.w*4);
  if (trace & 2)
    fprintf(stderr,"tensor path=stream-stats rows=%zu dispatches=%zu weights=%zu "
            "upload_bytes=%zu publish_bytes=%zu scratch_bytes=%zu gpu_ms=%.3f\n",
            s.m,stack.calls,weights.bytes,4*s.m*(s.w+32),4*(s.cache()+s.w),
            4*(sizes[0]+sizes[1]+sizes[2]+sizes[3]),1000*(cmd.GPUEndTime-cmd.GPUStartTime));
  return true;
}

static size_t stream_plan(StreamShape s, bool warm) {
  if (!warm) {
    StreamWeights layout{s,nullptr};
    if (!layout.validate() || layout.bytes > owned.limit-owned.used) return 0;
  }
  // Scratch grows monotonically with aligned rows. Search the bounded
  // tile count, then apply the same work threshold as submission.
  size_t lo = 0, hi = s.m / 32;
  while (lo < hi) {
    size_t mid = (lo + hi + 1) / 2;
    s.m = mid * 32;
    size_t sizes[4];
    s.sizes(sizes);
    if (sizes[0]+sizes[1]+sizes[2]+sizes[3] <= staging.limit/sizeof(float))
      lo = mid;
    else
      hi = mid - 1;
  }
  s.m = lo * 32;
  return forced || s.worthwhile() ? s.m : 0;
}

static size_t stream_request(const size_t *d, const Slice *args, Slice dst) {
  bool plan=d[6]==335;
  size_t rows=plan ? std::min(d[0],size_t(4096))/32*32 : d[0];
  StreamShape s{rows,d[1],d[2],d[3],d[4],d[5],d[7],d[8]};
  ensure_detected();
  if (!s.supported() || d[0]>s.capacity || !(available & GPU) ||
      (forced ? forced!=GPU : !auto_batch || !s.worthwhile()))
    return plan ? 0 : 4;
  @autoreleasepool {
    std::lock_guard<std::mutex> lock(resident_lock);
    if (plan) return stream_plan(s,d[9]!=0);
    float eps;
    memcpy(&eps,d+9,4);
    if (!(eps>0) || !isfinite(eps) || args[0].len!=2*(StreamCount*s.layers+4) ||
        args[1].len!=rows*s.w || args[2].len!=rows*32 || dst.len<s.words()) return 1;
    for (int i=0;i<3;++i)
      if (overlap(dst,s.words(),args[i],args[i].len)) return 2;
    pthread_mutex_lock(&gpu_lock);
    bool ok=stream_submit(s,args,dst,uint32_t(d[9]));
    pthread_mutex_unlock(&gpu_lock);
    if (!ok) return 4;
    report_kernel(GPU,"resident-streams");
    return 0;
  }
}
