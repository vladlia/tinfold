// BF16 is a storage format only. Keep accumulation and residuals in FP32.
inline float bf_load(ushort v) {
    return as_type<float>(uint(v)<<16);
}

// Callers validate the finite FP32 operand before rounding to nearest even.
inline ushort bf_round(float v) {
    uint bits=as_type<uint>(v);
    return ushort((bits+0x7fffu+((bits>>16)&1u))>>16);
}

inline ushort bf_store(float v, device atomic_uint *bad) {
    return bf_round(chain_operand(v,bad));
}

inline void block_bf_rotate(device const ushort *src, device ushort *dst,
                            uint span, float co, float si, device atomic_uint *bad) {
    float a=bf_load(src[0]), b=bf_load(src[span]);
    // Match the two separately rounded products in each split-half rotation.
    dst[0]=bf_store(a*co-b*si,bad);
    dst[span]=bf_store(b*co+a*si,bad);
}

kernel void block_bf_rope(device ushort *q [[buffer(0)]],
                          device const ushort *k [[buffer(1)]],
                          device const ushort *v [[buffer(2)]],
                          device const float *cosine [[buffer(3)]],
                          device const float *sine [[buffer(4)]],
                          device ushort *keys [[buffer(5)]],
                          device ushort *values [[buffer(6)]],
                          device atomic_uint *bad [[buffer(7)]],
                          constant uint *d [[buffer(8)]],
                          uint i [[thread_position_in_grid]]) {
    uint span=d[2]/2, j=i%span, head=i/span;
    uint row=head/d[0], h=head%d[0], angle=row*span+j;
    float co=cosine[angle], si=sine[angle];
    device ushort *query=q+head*d[2]+j;
    block_bf_rotate(query,query,span,co,si,bad);
    if (h>=d[1]) return;
    uint src=(row*d[1]+h)*d[2]+j;
    uint dst=src+d[4]*d[1]*d[2];
    block_bf_rotate(k+src,keys+dst,span,co,si,bad);
    values[dst]=v[src];
    values[dst+span]=v[src+span];
}

// Apply the same conservative product guard as FP32 before rounding.
// A nonzero accepted value cannot round below the power-of-two bound.
kernel void block_bf_swiglu(device const ushort *gate [[buffer(0)]],
                            device const ushort *up [[buffer(1)]],
                            device ushort *out [[buffer(2)]],
                            device atomic_uint *bad [[buffer(3)]],
                            constant uint &minimum [[buffer(4)]],
                            uint i [[thread_position_in_grid]]) {
    float v=row_swiglu(bf_load(gate[i]),bf_load(up[i]),bad);
    uint bits=as_type<uint>(v)&0x7fffffffu;
    if ((bits && bits<minimum) || bits>(172u<<23)) {
        row_reject(bad);
        v=0;
    }
    out[i]=bf_round(v);
}

kernel void block_bf_add(device const float *x [[buffer(0)]],
                         device const ushort *update [[buffer(1)]],
                         device float *out [[buffer(2)]],
                         device atomic_uint *bad [[buffer(3)]],
                         uint i [[thread_position_in_grid]]) {
    out[i]=chain_operand(x[i]+bf_load(update[i]),bad);
}

// One full SIMD group per row. The host uses threadExecutionWidth.
kernel void block_bf_norm(device const float *x [[buffer(0)]],
                          device const float *gain [[buffer(1)]],
                          device ushort *out [[buffer(2)]],
                          constant uint *d [[buffer(3)]],
                          device atomic_uint *bad [[buffer(4)]],
                          uint row [[threadgroup_position_in_grid]],
                          uint lane [[thread_index_in_simdgroup]],
                          uint lanes [[threads_per_simdgroup]]) {
    if (row>=d[0]) return;
    uint n=d[1], base=row*n;
    float scale=block_rms_scale(x+base,n,as_type<float>(d[2]),bad,lane,lanes);
    for (uint j=lane;j<n;j+=lanes) {
        float v=chain_operand(x[base+j],bad)*scale;
        out[base+j]=bf_store(v*chain_operand(gain[j],bad),bad);
    }
}
