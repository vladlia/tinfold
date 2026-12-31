#if __METAL_VERSION__ >= 400 && __has_include(<MetalPerformancePrimitives/MetalPerformancePrimitives.h>)
// Preserve both storage boundaries of separate projection and RoPE.
// Compact Q/K round before rotation, then again on publication. V rounds once.
template<typename Out>
inline Out qkv_checked(float v, device atomic_uint *bad) {
    if constexpr (sizeof(Out)==2) return bf_store(v,bad);
    else return chain_operand(v,bad);
}

inline float qkv_float(ushort v) { return bf_load(v); }
inline float qkv_float(float v) { return v; }

// All 64-column heads and both 32-column angle tables start at
// four-element boundaries. Keep both rounded halves in packed vectors.
template<int Groups>
inline void qkv_rotate_bf(threadgroup ushort4 *tile, device ushort4 *dst,
                          device const float4 *cosine, device const float4 *sine,
                          device atomic_uint *bad, uint row, uint validRows, uint cols, uint tid) {
    constexpr uint span=32/4;
    for (uint i=tid;i<validRows*span;i+=32*Groups) {
        uint at=i/span*2*span+i%span, rot=row*span+i;
        float4 a0=as_type<float4>(uint4(tile[at])<<16);
        float4 a1=as_type<float4>(uint4(tile[at+span])<<16);
        float4 co=cosine[rot], si=sine[rot];
        float4 lo=a0*co-a1*si, hi=a1*co+a0*si;
        ushort4 p,q;
        for (ushort r=0;r<4;r++) {
            p[r]=bf_store(lo[r],bad);
            q[r]=bf_store(hi[r],bad);
        }
        uint out=(i/span)*(cols/4)+i%span;
        dst[out]=p;
        dst[out+span]=q;
    }
}

// One complete 64-column rotary head per tile. Keep Q, K and V weights
// independent so the existing single-token kernels reuse the same snapshots.
template<bool Relaxed, int Groups, typename In, typename Out>
inline void qkv_project(device In *x, device bfloat *q, device bfloat *k,
                        device bfloat *v, device Out *query, device Out *keys,
                        device Out *values, device const float *cosine,
                        device const float *sine, device atomic_uint *bad,
                        constant uint *d, uint2 g, uint tid, threadgroup Out *tile) {
    using namespace mpp::tensor_ops;
    constexpr auto desc=matmul2d_descriptor(32,64,int(dynamic_extent),false,false,Relaxed);
    matmul2d<desc,execution_simdgroups<Groups>> op;
    bool cache=g.x>=d[0], value=g.x>=d[0]+d[1];
    uint head=g.x-(value ? d[0]+d[1] : cache ? d[0] : 0);
    uint width=d[0]*64, cols=cache ? d[1]*64 : width;
    uint rowBase=g.y*32, m=d[5];
    uint validRows=min(32u,m-rowBase);
    uint base=(rowBase+(cache ? d[4] : 0))*cols+head*64;
    using D=dextents<int,2>;
    tensor<device In,D,tensor_inline> a(x,D(width,m));
    tensor<device bfloat,D,tensor_inline> b(value ? v : cache ? k : q,D(cols,width));
    auto lhs=a.slice(0,rowBase);
    auto rhs=b.slice(head*64,0);
    auto c=op.template get_destination_cooperative_tensor<decltype(lhs),decltype(rhs),float>();
    op.run(lhs,rhs,c);
    for (ushort i=0;i<c.get_capacity();i++) {
        if (!c.is_valid_element(i)) continue;
        auto pos=c.get_multidimensional_index(i);
        if (rowBase+pos[1]>=m) continue;
        Out y=qkv_checked<Out>(c[i],bad);
        if (value) values[base+pos[1]*cols+pos[0]]=y;
        else tile[pos[1]*64+pos[0]]=y;
    }
    if (value) return;
    // Exchange the split halves through shared memory, independent of the
    // lane layout of the cooperative accumulator.
    threadgroup_barrier(mem_flags::mem_threadgroup);
    device Out *dst=(cache ? keys : query)+base;
    if constexpr (sizeof(Out)==2) {
        qkv_rotate_bf<Groups>(reinterpret_cast<threadgroup ushort4*>(tile),
                              reinterpret_cast<device ushort4*>(dst),
                              reinterpret_cast<device const float4*>(cosine),
                              reinterpret_cast<device const float4*>(sine),
                              bad,rowBase,validRows,cols,tid);
        return;
    }
    for(uint i=tid;i<validRows*32;i+=32*Groups) {
        uint at=i/32*64+i%32, rot=rowBase*32+i;
        float a0=qkv_float(tile[at]), a1=qkv_float(tile[at+32]);
        float co=cosine[rot], si=sine[rot];
        uint out=i/32*cols+i%32;
        dst[out]=qkv_checked<Out>(a0*co-a1*si,bad);
        dst[out+32]=qkv_checked<Out>(a1*co+a0*si,bad);
    }
}

#define BLOCK_QKV(name, In, Out, Relaxed, Groups) \
kernel void name(device In *x [[buffer(0)]], \
                 device bfloat *q [[buffer(1)]], \
                 device bfloat *k [[buffer(2)]], \
                 device bfloat *v [[buffer(3)]], \
                 device Out *query [[buffer(4)]], \
                 device Out *keys [[buffer(5)]], \
                 device Out *values [[buffer(6)]], \
                 device const float *cosine [[buffer(7)]], \
                 device const float *sine [[buffer(8)]], \
                 device atomic_uint *bad [[buffer(9)]], \
                 constant uint *d [[buffer(10)]], \
                 uint2 g [[threadgroup_position_in_grid]], \
                 uint tid [[thread_index_in_threadgroup]]) { \
    alignas(8) threadgroup Out tile[32*64]; \
    qkv_project<Relaxed,Groups>(x,q,k,v,query,keys,values,cosine,sine,bad,d,g,tid,tile); \
}
BLOCK_QKV(block_qkv,float,float,false,2)
BLOCK_QKV(block_relaxed_qkv,float,float,true,2)
BLOCK_QKV(block_bf_qkv,bfloat,ushort,false,2)
BLOCK_QKV(block_bf_qkv_single,bfloat,ushort,false,1)
#undef BLOCK_QKV
#endif
