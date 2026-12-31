// Serial dispatches within one command buffer. The current stream bank
// is updated in place. Each dispatch finishes reading its operands before
// their storage is reused by a later dispatch. The two large slots hold
// high = max(width, queries, gated experts), low = max(queries, 3 outputs).
// The staged embeddings are dead after repeat, leaving result available.
struct StreamEncoder {
  const StreamShape &s;
  const StreamWeights &weights;
  id<MTLComputeCommandEncoder> enc;
  uint32_t rows, width, eps;
  size_t offset = 0, calls = 0;
  BlockView x{buffers[0]};
  BlockView high{buffers[2]}, low{buffers[1]};
  BlockView mix{buffers[1],s.low()};
  BlockView routes{buffers[1],mix.offset+24*s.m};
  // Rank occupies the tail of high while QA or KV occupies its start.
  // max(width, queries) >= width/2 + max(width/2, dim) for heads >= 2.
  BlockView result{buffers[2]}, rank{buffers[2],s.high()-s.m*s.w/2};
  BlockView co{buffers[3],s.cache()}, si{buffers[3],s.cache()+16*s.m};
  BlockView bad{buffers[3],bf_status_offset()/4};

  using Dims = std::initializer_list<uint32_t>;
  Resident *weight(size_t i) const { return weights.get(offset+i); }
  BlockView at(size_t i) const { return weight(i)->metal; }

  bool launch(id<MTLComputePipelineState> p, BlockGrid grid,
              std::initializer_list<BlockView> args, Dims dims, int slot=-1) {
    if (p.threadExecutionWidth != 32 || p.maxTotalThreadsPerThreadgroup < grid.tx ||
        p.staticThreadgroupMemoryLength > device.maxThreadgroupMemoryLength)
      return false;
    encode_grid(enc,p,grid,args,dims,slot);
    ++calls;
    return true;
  }

  bool project(BlockView src, size_t i, BlockView dst, bool final=false) {
    static auto dot = load_pipeline(@"stream_coefficients");
    static auto gemm = load_pipeline(@"moe_gemm");
    uint32_t n=weight(i)->cols, k=weight(i)->rows, m=final ? 1 : rows;
    if (n==24 && m%16==0) {
      static auto narrow=load_pipeline(@"stream_mix_product");
      return launch(narrow,{m/16,1,1,32},{src,at(i),dst,bad},{m,n,k},3);
    }
    BlockGrid grid = n%16 ? BlockGrid{n,m,1,32} : BlockGrid{n/16,m/16,1,32};
    return launch(n%16 ? dot : gemm,grid,{src,at(i),dst,bad},{m,n,k},3);
  }

  bool normalize(BlockView src, size_t i, BlockView dst, bool final=false) {
    static auto p=load_pipeline(@"block_norm");
    uint32_t n=weight(i)->cols, m=final ? 1 : rows;
    return launch(p,{m,1,1,32},{src,at(i),dst,bad},{m,n,eps},3);
  }

  bool reduce(BlockView src, size_t i, size_t gain, bool final=false) {
    static auto p=load_pipeline(@"stream_reduce");
    static auto head=load_pipeline(@"stream_final");
    return project(src,i,mix,final) &&
           launch(final ? head : p,{final ? 1u : rows,1,1,32},
                  {src,mix,at(i+1),at(i+2),result,bad},{width,4,eps,2},5) &&
           normalize(result,gain,low,final);
  }

  bool expand() {
    static auto p=load_pipeline(@"stream_expand");
    return launch(p,{rows,1,1,32},{x,mix,result,bad},{width,4,eps,2},3);
  }

  bool rotate(BlockView src, BlockView dst, bool kv, bool inverse) {
    static auto p=load_pipeline(@"stream_rotate");
    uint32_t heads=kv ? 1 : s.heads;
    return launch(p,{heads,rows,1,32},{src,co,si,dst,bad,at(KVGain)},
                  {heads,uint32_t(s.dim),16,eps,uint32_t(inverse),uint32_t(kv)},5);
  }

  bool attend(BlockView cache) {
    static auto direct=load_pipeline(@"stream_attention96");
    float scale=1.f/sqrtf(float(s.dim));
    uint32_t bits;
    memcpy(&bits,&scale,4);
    return launch(direct,{rows*s.heads/8,1,1,32},
                  {high,cache,low,bad},{uint32_t(s.heads),1,uint32_t(s.dim),rows,0,rows,bits});
  }

  bool attention(size_t l) {
    static auto groups=load_pipeline(@"stream_group_projection");
    BlockView cache{buffers[3],l*s.m*s.dim};
    // Finish both reads of the normalized input before QB replaces it.
    return project(low,QA,result) && normalize(result,QGain,rank) &&
           project(low,KV,result) && rotate(result,cache,true,false) &&
           project(rank,QB,low) && rotate(low,high,false,false) &&
           attend(cache) && rotate(low,high,false,true) &&
           launch(groups,{(width/4+15)/16,rows/16,2,32},{high,at(O0),at(O1),low,bad},
                  {rows,uint32_t(s.q()/2),width/4},4) &&
           project(low,OB,result);
  }

  bool experts() {
    static auto route=load_pipeline(@"stream_route");
    static auto bucket=load_pipeline(@"moe_bucket");
    static auto gate=load_pipeline(@"stream_gate");
    static auto down=load_pipeline(@"stream_down");
    static auto combine=load_pipeline(@"stream_combine");
    Dims d={rows,width,uint32_t(s.h),uint32_t(s.experts),0,0x3fc00000u}; // 1.5
    return launch(route,{(rows+127)/128,1,1,128},{low,at(Router),at(Bias),routes,bad},d) &&
           launch(bucket,{s.experts,1,1,32},{routes},d) &&
           launch(gate,{s.h/16,rows/8,s.experts+1,32},{low,at(Gates),at(Ups),routes,high,bad},d) &&
           launch(down,{width/16,rows/8,s.experts+1,32},{high,at(Downs),at(Downs),routes,low,bad},d) &&
           launch(combine,{rows*width/512,1,1,128},{low,routes,result,bad},d);
  }

  bool run() {
    static auto repeat=load_pipeline(@"stream_repeat");
    if (!launch(repeat,{rows,1,1,32},{result,x},{width,4,eps,2})) return false;
    for (size_t l=0;l<s.layers;++l,offset+=StreamCount) {
      if (!reduce(x,AttnMix,AttnGain) || !attention(l) || !expand() ||
          !reduce(x,FfnMix,FfnGain) || !experts() || !expand()) return false;
    }
    return reduce({x.buf,(s.m-1)*4*s.w},0,3,true);
  }
};
