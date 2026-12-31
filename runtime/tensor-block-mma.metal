// Each SIMD group computes 16 x 32 outputs. Share widened operands in
// 16-deep slices, then reuse the storage to validate and narrow results
// without depending on the matrix fragment lane layout.
#include <metal_simdgroup_matrix>

inline float4 mma_expand(float4 v) { return v; }
inline float4 mma_expand(ushort4 v) { return as_type<float4>(uint4(v)<<16); }

inline void mma_write(device float4 *out, float4 v, uint check, device atomic_uint *bad) {
    if(check) for(uint i=0;i<4;i++) v[i]=chain_operand(v[i],bad);
    *out=v;
}
inline void mma_write(device ushort4 *out, float4 v, uint, device atomic_uint *bad) {
    ushort4 result;
    for(uint i=0;i<4;i++) result[i]=bf_store(v[i],bad);
    *out=result;
}

template<uint N, typename Vec>
inline void mma_product(device const Vec *x, device const ushort4 *weights,
                        device Vec *out, constant uint *d, device atomic_uint *bad,
                        uint2 group, uint tid, uint sg, threadgroup float4 *tmp) {
    // Skew successive rows by one fragment on the wide tile to reduce
    // shared-memory bank conflicts. Both operands fit in the output tile.
    constexpr uint pad=N==64?8:0, lhsStride=16+pad, rhsStride=N+pad;
    static_assert(N*lhsStride+16*rhsStride<=N*N, "MMA scratch too small");
    using Tile = simdgroup_float8x8;
    constexpr uint threads=N/16*(N/32)*32;
    uint row=sg/(N/32)*16, col=sg%(N/32)*32;
    threadgroup float *a=reinterpret_cast<threadgroup float *>(tmp), *b=a+N*lhsStride;
    Tile acc[2][4];
    for(uint i=0;i<2;i++) for(uint j=0;j<4;j++)
        acc[i][j]=make_filled_simdgroup_matrix<float,8,8>(0);
    uint stride=d[1]/4, depth=d[2]/4;
    uint rowBase=group.y*N, m=d[0];
    x+=rowBase*depth;
    weights+=group.x*(N/4)*(d[4] ? d[2] : 1);
    out+=rowBase*stride+group.x*(N/4);
    for(uint k=0;k<depth;k+=4) {
        for(uint id=tid;id<N*4;id+=threads) {
            uint i=id/4, j=id/(N/4);
            tmp[id+i*(pad/4)]=rowBase+i<m ? mma_expand(x[i*depth+k+id%4]) : float4(0);
            uint xcol=id%(N/4);
            uint offset=d[4] ? (xcol/4*d[2]+k*4+j)*4+xcol%4 : (k*4+j)*stride+xcol;
            tmp[N*(lhsStride/4)+id+j*(pad/4)]=mma_expand(weights[offset]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for(uint t=0;t<16;t+=8) {
            Tile lhs[2],rhs[4];
            for(uint i=0;i<2;i++) simdgroup_load(lhs[i],a+(row+i*8)*lhsStride+t,lhsStride);
            for(uint j=0;j<4;j++) simdgroup_load(rhs[j],b+t*rhsStride+col+j*8,rhsStride);
            for(uint i=0;i<2;i++) for(uint j=0;j<4;j++)
                simdgroup_multiply_accumulate(acc[i][j],lhs[i],rhs[j],acc[i][j]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for(uint i=0;i<2;i++) for(uint j=0;j<4;j++)
        simdgroup_store(acc[i][j],a+(row+i*8)*N+col+j*8,N);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for(uint id=tid;id<N*N/4;id+=threads) {
        uint i=id/(N/4);
        if (rowBase+i<m) mma_write(out+i*stride+id%(N/4),tmp[id],d[3],bad);
    }
}

#define BLOCK_MMA(name, Vec, N) \
kernel void name(device const Vec *x [[buffer(0)]], \
                 device const ushort4 *weights [[buffer(1)]], \
                 device Vec *out [[buffer(2)]], \
                 constant uint *d [[buffer(3)]], \
                 device atomic_uint *bad [[buffer(4)]], \
                 uint2 group [[threadgroup_position_in_grid]], \
                 uint tid [[thread_index_in_threadgroup]], \
                 uint sg [[simdgroup_index_in_threadgroup]]) { \
    threadgroup float4 tmp[N*N/4]; \
    mma_product<N>(x,weights,out,d,bad,group,tid,sg,tmp); \
}

BLOCK_MMA(block_mma, float4, 32)
BLOCK_MMA(block_bf_mma, ushort4, 32)
BLOCK_MMA(block_bf_mma_wide, ushort4, 64)
#undef BLOCK_MMA
