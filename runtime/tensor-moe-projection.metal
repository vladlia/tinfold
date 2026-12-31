#include <metal_simdgroup_matrix>

inline float4 projection_load(float4 w) { return w; }
inline float4 projection_load(ushort4 w) { return as_type<float4>(uint4(w)<<16); }

// Both formats have contiguous output columns and increasing depth rows.
// d = K, first width, second width. Q/K/V share an input but remain
// separate matrices. A single projection dispatches only the first width.
template<typename T>
inline void moe_gemv_rows(device const float *x,
                     device const T *a,
                     device const T *b,
                     device const T *c,
                     device float *y,
                     device float *z,
                     device float *t,
                     device atomic_uint *bad,
                     constant uint *d,
                     uint2 group,
                     uint lane) {
    uint col=group.x*8, width=d[1];
    device const T *weights=a;
    device float *out=y;
    if (col>=width) {
        col-=width;
        width=d[2];
        weights=b;
        out=z;
        if (col>=width) {
            col-=width;
            weights=c;
            out=t;
        }
    }
    float4 lo=0,hi=0;
    x+=group.y*d[0];
    out+=group.y*width+col;
    for (uint k=lane;k<d[0];k+=32) {
        float value=x[k];
        uint base=k*(width/4)+col/4;
        lo=fma(float4(value),projection_load(weights[base]),lo);
        hi=fma(float4(value),projection_load(weights[base+1]),hi);
    }
    lo=simd_sum(lo);
    hi=simd_sum(hi);
    if (lane<8)
        out[lane]=chain_operand((lane<4 ? lo : hi)[lane%4],bad);
}

#define MOE_GEMV(name,T) \
kernel void name(device const float *x [[buffer(0)]], \
                     device const T *a [[buffer(1)]], \
                     device const T *b [[buffer(2)]], \
                     device const T *c [[buffer(3)]], \
                     device float *y [[buffer(4)]], \
                     device float *z [[buffer(5)]], \
                     device float *t [[buffer(6)]], \
                     device atomic_uint *bad [[buffer(7)]], \
                     constant uint *d [[buffer(8)]], \
                     uint2 group [[threadgroup_position_in_grid]], \
                     uint lane [[thread_index_in_simdgroup]]) { \
    moe_gemv_rows(x,a,b,c,y,z,t,bad,d,group,lane); \
}
MOE_GEMV(moe_gemv,float4)
MOE_GEMV(moe_bf_gemv,ushort4)
#undef MOE_GEMV

// Both the attention and expert kernels consume 8 x 16 RHS strips.
// FP32 loads directly. BF16 widens in the unused half of the output tile.
inline void projection_strip(thread simdgroup_float8x8 *rhs, device const float *w,
                             uint n, uint, threadgroup float4 *) {
    for (uint j=0;j<2;j++) simdgroup_load(rhs[j],w+j*8,n);
}

inline void projection_strip(thread simdgroup_float8x8 *rhs, device const ushort *w,
                             uint n, uint lane, threadgroup float4 *scratch) {
    auto src=reinterpret_cast<device const ushort4 *>(w);
    scratch[lane]=projection_load(src[(lane/4)*(n/4)+lane%4]);
    simdgroup_barrier(mem_flags::mem_threadgroup);
    auto tmp=reinterpret_cast<threadgroup float *>(scratch);
    for (uint j=0;j<2;j++) simdgroup_load(rhs[j],tmp+j*8,16);
    simdgroup_barrier(mem_flags::mem_threadgroup);
}

// One SIMD group computes a 16 x 16 tile. d = M, N, K, with N and K
// multiples of 16. Only partial row tiles need padded operand storage.
template<typename T>
inline void moe_gemm_rows(device const float *x,
                     device const T *weights,
                     device float4 *out,
                     constant uint *d,
                     device atomic_uint *bad,
                     uint2 group,
                     uint lane, threadgroup float4 *scratch) {
    using Tile=simdgroup_float8x8;
    uint row=group.y*16, col=group.x*16, n=d[1], depth=d[2];
    uint rows=min(16u,d[0]-row);
    threadgroup float *tmp=reinterpret_cast<threadgroup float *>(scratch);
    Tile acc[2][2];
    for (uint i=0;i<2;i++) for (uint j=0;j<2;j++)
        acc[i][j]=make_filled_simdgroup_matrix<float,8,8>(0);
    x+=row*depth;
    for (uint k=0;k<depth;k+=8) {
        Tile lhs[2], rhs[2];
        if (rows==16) {
            for (uint i=0;i<2;i++)
                simdgroup_load(lhs[i],x+i*8*depth+k,depth);
        } else {
            uint r=lane/2;
            scratch[lane]=r<rows ? *reinterpret_cast<device const float4 *>(x+r*depth+k+lane%2*4)
                                 : float4(0);
            simdgroup_barrier(mem_flags::mem_threadgroup);
            for (uint i=0;i<2;i++)
                simdgroup_load(lhs[i],tmp+i*64,8);
            simdgroup_barrier(mem_flags::mem_threadgroup);
        }
        projection_strip(rhs,weights+k*n+col,n,lane,scratch+32);
        for (uint i=0;i<2;i++) for (uint j=0;j<2;j++)
            simdgroup_multiply_accumulate(acc[i][j],lhs[i],rhs[j],acc[i][j]);
    }
    // Read back through scratch so validation is independent of the
    // lane mapping chosen by the compiler for matrix fragments.
    for (uint i=0;i<2;i++) for (uint j=0;j<2;j++)
        simdgroup_store(acc[i][j],tmp+i*128+j*8,16);
    simdgroup_barrier(mem_flags::mem_threadgroup);
    for (uint i=lane;i<rows*4;i+=32) {
        float4 result=scratch[i];
        for (uint j=0;j<4;j++)
            result[j]=chain_operand(result[j],bad);
        out[(row+i/4)*(n/4)+col/4+i%4]=result;
    }
}

#define MOE_GEMM(name,T) \
kernel void name(device const float *x [[buffer(0)]], \
                     device const T *weights [[buffer(1)]], \
                     device float4 *out [[buffer(2)]], \
                     constant uint *d [[buffer(3)]], \
                     device atomic_uint *bad [[buffer(4)]], \
                     uint2 group [[threadgroup_position_in_grid]], \
                     uint lane [[thread_index_in_simdgroup]]) { \
    threadgroup float4 scratch[64]; \
    moe_gemm_rows(x,weights,out,d,bad,group,lane,scratch); \
}
MOE_GEMM(moe_gemm,float)
MOE_GEMM(moe_bf_gemm,ushort)
#undef MOE_GEMM

// Vocabulary width supplies the parallelism for an ordered FP32 dot.
// Terminal logits are never operands of a later kernel. As in block_head,
// validated input magnitudes and the depth limit bound the accumulator.
kernel void moe_head(device const float *x [[buffer(0)]],
                     device const float4 *weights [[buffer(1)]],
                     device float4 *out [[buffer(2)]],
                     constant uint *d [[buffer(3)]],
                     uint col [[thread_position_in_grid]]) {
    uint stride=d[1]/4;
    float4 acc=0;
    #pragma unroll 8
    for (uint k=0;k<d[2];k++)
        acc=fma(float4(x[k]),weights[k*stride+col],acc);
    out[col]=acc;
}
