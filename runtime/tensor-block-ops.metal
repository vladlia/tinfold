// Shared by standalone SwiGLU and the fused projection epilogues.
// The down projection determines the minimum safe nonzero magnitude.
inline float block_swiglu_value(float gate, float up, uint minimum, device atomic_uint *bad) {
    float v=row_swiglu(gate,up,bad);
    if (chain_invalid(v,minimum)) {
        row_reject(bad);
        return 0;
    }
    return v;
}

#if __METAL_VERSION__ >= 400 && __has_include(<MetalPerformancePrimitives/MetalPerformancePrimitives.h>)
#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>

// Tensors describe the existing contiguous buffers. No repacking or
// intermediate product buffer. Check each FP32 accumulator before storing.
inline void ops_store(device float *out, float v, device atomic_uint *bad) {
    *out=chain_operand(v,bad);
}
inline void ops_store(device ushort *out, float v, device atomic_uint *bad) {
    *out=bf_store(v,bad);
}

template<typename In, typename Out, bool Fuse, bool Relaxed, bool Single=false>
inline void block_tensor_product(device In *x, device bfloat *w, device Out *y,
                                 constant uint *d, device atomic_uint *bad, uint2 g, device const float *extra = nullptr) {
    using namespace mpp::tensor_ops;
    constexpr int rows=Fuse || sizeof(In)==4 ? 32 : 64;
    constexpr auto desc=matmul2d_descriptor(rows,64,int(dynamic_extent),false,false,Relaxed);
    // On large compact grids one SIMD group owns a full residual tile.
    // Other products retain one SIMD group per 16 rows.
    constexpr int groups=Single ? 1 : rows/16;
    matmul2d<desc,execution_simdgroups<groups>> op;
    using D=dextents<int,2>;
    tensor<device In,D,tensor_inline> a(x,D(d[2],d[0]));
    tensor<device bfloat,D,tensor_inline> b(w,D(d[1],d[2]));
    auto lhs=a.slice(0,g.y*rows);
    auto rhs=b.slice(g.x*64,0);
    auto c=op.template get_destination_cooperative_tensor<decltype(lhs),decltype(rhs),float>();
    op.run(lhs,rhs,c);
    for (ushort i=0;i<c.get_capacity();i++) {
        if (!c.is_valid_element(i)) continue;
        auto pos=c.get_multidimensional_index(i);
        uint row=g.y*rows+pos[1];
        if (row>=d[0]) continue;
        uint at=row*d[1]+g.x*64+pos[0];
        if constexpr (Fuse && sizeof(In)==2) {
            // Preserve the compact projection rounding before FP32 addition.
            float update=bf_load(bf_store(c[i],bad));
            y[at]=chain_operand(extra[at]+update,bad);
        } else if constexpr (Fuse) {
            // Validate before addition or activation as well as after.
            float value=chain_operand(c[i],bad);
            y[at]=d[3] ? block_swiglu_value(extra[at],value,71u<<23,bad)
                       : chain_operand(extra[at]+value,bad);
        } else {
            ops_store(y+at,c[i],bad);
        }
    }
}

#define BLOCK_OPS(name, In, Out, Relaxed) \
kernel void name(device In *x [[buffer(0)]], \
                 device bfloat *w [[buffer(1)]], \
                 device Out *y [[buffer(2)]], \
                 constant uint *d [[buffer(3)]], \
                 device atomic_uint *bad [[buffer(4)]], \
                 uint2 g [[threadgroup_position_in_grid]]) { \
    block_tensor_product<In,Out,false,Relaxed>(x,w,y,d,bad,g); \
}
BLOCK_OPS(block_fp_ops,float,float,false)
BLOCK_OPS(block_fp_relaxed_ops,float,float,true)
BLOCK_OPS(block_bf_ops,bfloat,ushort,false)
#undef BLOCK_OPS

#define BLOCK_EPILOGUE(name, In, Relaxed, Single) \
kernel void name(device In *x [[buffer(0)]], \
                 device bfloat *w [[buffer(1)]], \
                 device float *y [[buffer(2)]], \
                 constant uint *d [[buffer(3)]], \
                 device atomic_uint *bad [[buffer(4)]], \
                 device const float *extra [[buffer(5)]], \
                 uint2 g [[threadgroup_position_in_grid]]) { \
    block_tensor_product<In,float,true,Relaxed,Single>(x,w,y,d,bad,g,extra); \
}
BLOCK_EPILOGUE(block_fp_epilogue,float,false,false)
BLOCK_EPILOGUE(block_fp_relaxed_epilogue,float,true,false)
BLOCK_EPILOGUE(block_bf_epilogue,bfloat,false,false)
BLOCK_EPILOGUE(block_bf_epilogue_single,bfloat,false,true)
#undef BLOCK_EPILOGUE
// Fill one FP32 value for every BF16 bit pattern. Only normal accepted
// inputs need arithmetic. Positive gates above 32 and signed zeros are
// identities in row_swiglu. The caller still rejects gates below -55.
kernel void block_silu_table(device float *table [[buffer(0)]],
                             device atomic_uint *bad [[buffer(1)]],
                             uint i [[thread_position_in_grid]]) {
    uint magnitude=i&0x7fffu;
    float gate=bf_load(ushort(i));
    bool evaluate=magnitude>=(87u<<7) && magnitude<=(as_type<uint>(55.0f)>>16);
    table[i]=evaluate ? row_swiglu(gate,1.0f,bad) : gate;
}

// Keep both projections in the same cooperative layout. Apply SwiGLU
// directly to the paired accumulators before writing the only output.
template<typename In, typename Out, bool Relaxed, int Rows, bool Reuse, bool Table=false>
inline void paired_swiglu(device In *x, device bfloat *w, device bfloat *u,
                          device Out *y, constant uint *d, device atomic_uint *bad, uint2 g, uint sg,
                          device const float *table=nullptr) {
    using namespace mpp::tensor_ops;
    // Cooperative input fragments are scoped to one SIMD group. On
    // compact full tiles each group owns half the rows, loading the
    // same weights for adjacent rows and reusing X for both products.
    constexpr int M=Reuse ? Rows/2 : Rows, N=32, Groups=Reuse ? 1 : 2;
    constexpr int K=Reuse ? 32 : int(dynamic_extent);
    using mode=matmul2d_descriptor::mode;
    constexpr auto desc=matmul2d_descriptor(M,N,K,false,false,Relaxed,
        Reuse ? mode::multiply_accumulate : mode::multiply);
    if constexpr (Reuse) {
        g.y=2*g.y+sg;
        if (g.y*M>=d[0]) return;
    }
    matmul2d<desc,execution_simdgroups<Groups>> op;
    using D=dextents<int,2>;
    tensor<device In,D,tensor_inline> a(x,D(d[2],d[0]));
    tensor<device bfloat,D,tensor_inline> b(w,D(d[1],d[2])), c(u,D(d[1],d[2]));
    auto lhs=a.slice(0,g.y*M);
    auto rhs=b.slice(g.x*N,0);
    auto gate=op.template get_destination_cooperative_tensor<decltype(lhs),decltype(rhs),float>();
    auto up=op.template get_destination_cooperative_tensor<decltype(lhs),decltype(rhs),float>();
    if constexpr (Reuse) {
        for (ushort i=0;i<gate.get_capacity();i++) { gate[i]=0; up[i]=0; }
        auto xreg=op.template get_left_input_cooperative_tensor<In,bfloat,float>();
        // cooperative_shape guarantees a complete final K tile.
        for (uint k=0;k<d[2];k+=K) {
            auto src=a.slice(k,g.y*M);
            auto gw=b.slice(g.x*N,k), uw=c.slice(g.x*N,k);
            xreg.load(src);
            op.run(xreg,gw,gate);
            op.run(xreg,uw,up);
        }
    } else {
        op.run(lhs,rhs,gate);
        auto other=c.slice(g.x*N,0);
        op.run(lhs,other,up);
    }
    bool failed=false;
    for (ushort i=0;i<gate.get_capacity();i++) {
        if (!gate.is_valid_element(i)) continue;
        auto pos=gate.get_multidimensional_index(i);
        uint row=g.y*M+pos[1];
        if (row>=d[0]) continue;
        uint at=row*d[1]+g.x*N+pos[0];
        if constexpr (Table) {
            // Validate before indexing. Keep the gate domain check here
            // so the setup dispatch never rejects an unused entry.
            ushort word=bf_store(gate[i],bad);
            float z=table[word]*bf_load(bf_store(up[i],bad));
            if (bf_load(word)<-55.0f || chain_invalid(z,71u<<23)) {
                row_reject(bad);
                z=0;
            }
            y[at]=bf_round(z);
        } else if constexpr (sizeof(In)==2) {
            bool invalid=chain_invalid(gate[i],87u<<23) | chain_invalid(up[i],87u<<23);
            float gval=invalid ? 0.0f : bf_load(bf_round(gate[i]));
            float uval=invalid ? 0.0f : bf_load(bf_round(up[i]));
            float value=row_swiglu(gval,uval,bad);
            bool reject=chain_invalid(value,71u<<23);
            failed=failed | invalid | reject;
            y[at]=bf_round(reject ? 0.0f : value);
        } else {
            y[at]=block_swiglu_value(chain_operand(gate[i],bad),chain_operand(up[i],bad),71u<<23,bad);
        }
    }
    if (failed) row_reject(bad);
}
#define PAIRED(name, In, Out, Relaxed, Rows, Reuse) \
kernel void name(device In *x [[buffer(0)]], \
                 device bfloat *w [[buffer(1)]], \
                 device Out *y [[buffer(2)]], \
                 constant uint *d [[buffer(3)]], \
                 device atomic_uint *bad [[buffer(4)]], \
                 device bfloat *extra [[buffer(5)]], \
                 uint2 g [[threadgroup_position_in_grid]], uint sg [[simdgroup_index_in_threadgroup]]) { \
    paired_swiglu<In,Out,Relaxed,Rows,Reuse>(x,w,extra,y,d,bad,g,sg); \
}
PAIRED(block_pair,float,float,false,32,false)
PAIRED(block_relaxed_pair,float,float,true,32,false)
PAIRED(block_bf_pair,bfloat,ushort,false,32,false)
PAIRED(block_relaxed_pair_tall,float,float,true,64,false)
PAIRED(block_bf_pair_tall,bfloat,ushort,false,64,false)
PAIRED(block_bf_pair_reuse,bfloat,ushort,false,64,true)
#undef PAIRED

kernel void block_bf_pair_tall_table(device bfloat *x [[buffer(0)]],
                                     device bfloat *w [[buffer(1)]],
                                     device ushort *y [[buffer(2)]],
                                     constant uint *d [[buffer(3)]],
                                     device atomic_uint *bad [[buffer(4)]],
                                     device bfloat *up [[buffer(5)]],
                                     device const float *table [[buffer(6)]],
                                     uint2 g [[threadgroup_position_in_grid]],
                                     uint sg [[simdgroup_index_in_threadgroup]]) {
    paired_swiglu<bfloat,ushort,false,64,false,true>(x,w,up,y,d,bad,g,sg,table);
}

kernel void block_bf_pair_table(device bfloat *x [[buffer(0)]],
                                device bfloat *w [[buffer(1)]],
                                device ushort *y [[buffer(2)]],
                                constant uint *d [[buffer(3)]],
                                device atomic_uint *bad [[buffer(4)]],
                                device bfloat *up [[buffer(5)]],
                                device const float *table [[buffer(6)]],
                                uint2 g [[threadgroup_position_in_grid]],
                                uint sg [[simdgroup_index_in_threadgroup]]) {
    paired_swiglu<bfloat,ushort,false,64,true,true>(x,w,up,y,d,bad,g,sg,table);
}
#endif
