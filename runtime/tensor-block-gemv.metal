inline float gemv_load(float v) { return v; }
inline float gemv_load(ushort v) { return bf_load(v); }
inline void gemv_store(device float *out, float v, device atomic_uint *bad) {
    *out=chain_operand(v,bad);
}
inline void gemv_store(device ushort *out, float v, device atomic_uint *bad) {
    *out=bf_store(v,bad);
}

// Resident widths are multiples of 32. Each aligned 16-byte read
// supplies eight adjacent BF16 weights. Unroll independent loads across
// depth without changing the per-lane FMA sequence or SIMD reduction.
template<typename T>
inline void block_dot16(device const T *x, device const uint4 *weights,
                       uint depth, uint width, uint col, uint lane, bool panels,
                       thread float4 *acc) {
    uint pitch=panels ? 2 : width/8;
    weights+=panels ? col/16*depth*2 : col/8;
    #pragma unroll 2
    for (uint k=lane;k<depth;k+=32) {
        float value=gemv_load(x[k]);
        uint base=k*pitch;
        for (uint i=0;i<2;i++) {
            uint4 bits=weights[base+i];
            float4 lo=as_type<float4>(uint4(as_type<ushort4>(bits.xy))<<16);
            float4 hi=as_type<float4>(uint4(as_type<ushort4>(bits.zw))<<16);
            acc[2*i]=fma(float4(value),lo,acc[2*i]);
            acc[2*i+1]=fma(float4(value),hi,acc[2*i+1]);
        }
    }
}

// Independent projections of the same input share a dispatch. Route
// whole groups to Q/K/V, or gate/up without packing.
// d = depth, first width, second width. The third width equals the second.
template<typename T>
inline void grouped_gemv(device const T *x, device const uint4 *a,
                         device const uint4 *b, device const uint4 *c,
                         device T *y, device T *z, device T *t,
                         device atomic_uint *bad, constant uint *d,
                         uint group, uint lane) {
    uint col=group*16, width=d[1], index=3;
    device const uint4 *weights=a;
    device T *out=y;
    if (col>=width) {
        col-=width;
        width=d[2];
        weights=b;
        index=4;
        out=z;
        if (col>=width) {
            col-=width;
            weights=c;
            index=5;
            out=t;
        }
    }
    float4 acc[4]={};
    block_dot16(x,weights,d[0],width,col,lane,d[index],acc);
    for (uint i=0;i<4;i++) {
        float4 v=simd_sum(acc[i]);
        if (lane<4)
            gemv_store(out+col+i*4+lane,v[lane],bad);
    }
}

#define BLOCK_GEMV(name, T) \
kernel void name(device const T *x [[buffer(0)]], \
                 device const uint4 *a [[buffer(1)]], \
                 device const uint4 *b [[buffer(2)]], \
                 device const uint4 *c [[buffer(3)]], \
                 device T *y [[buffer(4)]], \
                 device T *z [[buffer(5)]], \
                 device T *t [[buffer(6)]], \
                 device atomic_uint *bad [[buffer(7)]], \
                 constant uint *d [[buffer(8)]], \
                 uint group [[threadgroup_position_in_grid]], \
                 uint lane [[thread_index_in_simdgroup]]) { \
    grouped_gemv(x,a,b,c,y,z,t,bad,d,group,lane); \
}
BLOCK_GEMV(block_gemv,float)
BLOCK_GEMV(block_bf_gemv,ushort)
#undef BLOCK_GEMV

// Preserve the intermediate projection guard and compact rounding
// before the FP32 residual add. Each lane owns its residual element,
// so the input residual may alias the destination after layer zero.
inline float gemv_update(float v, device atomic_uint *bad, float) {
    return chain_operand(v,bad);
}
inline float gemv_update(float v, device atomic_uint *bad, ushort) {
    return bf_load(bf_store(v,bad));
}

#define BLOCK_GEMV_ADD(name, T) \
kernel void name(device const T *x [[buffer(0)]], \
                 device const uint4 *weights [[buffer(1)]], \
                 device const float *residual [[buffer(2)]], \
                 device float *state [[buffer(3)]], \
                 device atomic_uint *bad [[buffer(4)]], \
                 constant uint *d [[buffer(5)]], \
                 uint group [[threadgroup_position_in_grid]], \
                 uint lane [[thread_index_in_simdgroup]]) { \
    float4 acc[4]={}; \
    uint col=group*16; \
    block_dot16(x,weights,d[0],d[1],col,lane,d[2],acc); \
    for (uint i=0;i<4;i++) { \
        float4 v=simd_sum(acc[i]); \
        if (lane<4) { \
            float update=gemv_update(v[lane],bad,T(0)); \
            uint j=col+i*4+lane; \
            state[j]=chain_operand(residual[j]+update,bad); \
        } \
    } \
}
BLOCK_GEMV_ADD(block_gemv_add,float)
BLOCK_GEMV_ADD(block_bf_gemv_add,ushort)
#undef BLOCK_GEMV_ADD
