// FP32 block boundaries. The encoder owns all destinations until the
// entire stack has completed. A failed check discards the pending stack.
inline float4 hybrid_load(device const float *src, uint n) {
    if (n>=4) return float4(*reinterpret_cast<device const packed_float4 *>(src));
    float4 v=0;
    for (uint j=0;j<n;++j) v[j]=src[j];
    return v;
}

inline void hybrid_store(device float *dst, uint n, float4 v, device atomic_uint *bad) {
    if (!all(isfinite(v))) delta_reject(bad);
    if (n>=4) *reinterpret_cast<device packed_float4 *>(dst)=packed_float4(v);
    else for (uint j=0;j<n;++j) dst[j]=v[j];
}

// d = rows, width, add update. Each thread owns one complete row.
// The first layer copies the caller's input into private residual storage.
// Gain already includes any shift.
kernel void hybrid_norm(device const float *x [[buffer(0)]],
                        device const float *update [[buffer(1)]],
                        device const float *gain [[buffer(2)]],
                        device float *residual [[buffer(3)]],
                        device float *out [[buffer(4)]],
                        constant uint *d [[buffer(5)]],
                        device atomic_uint *bad [[buffer(6)]],
                        uint row [[thread_position_in_grid]]) {
    if (row>=d[0]) return;
    uint width=d[1], base=row*width;
    float4 squares=0;
    for (uint j=0;j<width;j+=4) {
        float4 v=hybrid_load(x+base+j,width-j);
        if (d[2]) v+=hybrid_load(update+base+j,width-j);
        hybrid_store(residual+base+j,width-j,v,bad);
        squares=fma(v,v,squares);
    }
    float sum=(squares.x+squares.y)+(squares.z+squares.w);
    if (!isfinite(sum)) delta_reject(bad);
    float scale=precise::rsqrt(sum/float(width)+1e-6f);
    for (uint j=0;j<width;j+=4) {
        float4 v=hybrid_load(residual+base+j,width-j)*scale;
        hybrid_store(out+base+j,width-j,v*hybrid_load(gain+j,width-j),bad);
    }
}

// d = element count. Only the last thread may see a partial vector.
kernel void hybrid_swiglu(device float *gate [[buffer(0)]],
                          device const float *up [[buffer(1)]],
                          constant uint *d [[buffer(2)]],
                          device atomic_uint *bad [[buffer(3)]],
                          uint group [[thread_position_in_grid]]) {
    uint i=group*4;
    if (i>=d[0]) return;
    uint n=d[0]-i;
    float4 v=delta_silu(hybrid_load(gate+i,n))*hybrid_load(up+i,n);
    hybrid_store(gate+i,n,v,bad);
}

kernel void hybrid_add(device const float *x [[buffer(0)]],
                       device const float *update [[buffer(1)]],
                       device float *out [[buffer(2)]],
                       constant uint *d [[buffer(3)]],
                       device atomic_uint *bad [[buffer(4)]],
                       uint group [[thread_position_in_grid]]) {
    uint i=group*4;
    if (i>=d[0]) return;
    uint n=d[0]-i;
    hybrid_store(out+i,n,hybrid_load(x+i,n)+hybrid_load(update+i,n),bad);
}
