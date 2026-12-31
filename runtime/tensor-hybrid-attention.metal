// The resident hybrid stack can also be the only attention user.
#ifdef TF_NO_CHAIN
#include "tensor-block-online.metal"
#endif

inline float4 hybrid_rotate(float4 x,float4 gain,device const float4 *cosine,
                            device const float4 *sine,uint span,uint lane,
                            device atomic_uint *bad) {
    float sum=simd_sum(dot(x,x));
    if (!isfinite(sum)) row_reject(bad);
    float4 y=x*precise::rsqrt(sum*(1.0f/128.0f)+1e-6f)*gain;
    bool first=lane<span;
    uint other=first ? lane+span : lane-span;
    float4 partner=simd_shuffle(y,ushort(other));
    if (lane<2*span) {
        uint j=(first ? lane : other);
        y=y*cosine[j]+(first ? -partner : partner)*sine[j];
    }
    if (!all(isfinite(y))) row_reject(bad);
    return y;
}

#include "tensor-hybrid-step.metal"

// One SIMD group per 128-wide query or key head. The angle tables
// cover only the active rows. Each lane rotates four adjacent channels
// with their partners in the other half of the rotary prefix.
kernel void hybrid_prepare(device float4 *qg [[buffer(0)]],
                           device const float4 *k [[buffer(1)]],
                           device const float4 *qgain [[buffer(2)]],
                           device const float4 *kgain [[buffer(3)]],
                           device const float4 *cosine [[buffer(4)]],
                           device const float4 *sine [[buffer(5)]],
                           device float4 *keys [[buffer(6)]],
                           device atomic_uint *bad [[buffer(7)]],
                           constant uint *d [[buffer(8)]],
                           uint2 group [[threadgroup_position_in_grid]],
                           uint lane [[thread_index_in_simdgroup]]) {
    bool key=group.x>=d[0];
    uint cols=key ? d[1] : d[0];
    uint i=group.y*cols+(key ? group.x-d[0] : group.x);
    float4 x=key ? k[i*32+lane] : qg[i*64+lane];
    uint span=d[7]/4;
    float4 y=hybrid_rotate(x,key ? kgain[lane] : qgain[lane],cosine+group.y*span,
                           sine+group.y*span,span,lane,bad);
    if (key) keys[(d[4]*cols+i)*32+lane]=y;
    else qg[i*64+lane]=y;
}

// Load normalized queries in place, skipping the adjacent gate heads.
// The attention output is dense and occupies the expired K projection.
kernel void hybrid_online128(device const float *qg [[buffer(0)]],
                             device const float *k [[buffer(1)]],
                             device const float *v [[buffer(2)]],
                             device float *out [[buffer(3)]],
                             device atomic_uint *bad [[buffer(4)]],
                             constant uint *d [[buffer(5)]],
                             uint2 group [[threadgroup_position_in_grid]],
                             uint lane [[thread_index_in_simdgroup]]) {
    threadgroup float4 scratch[256];
    online_attention<128,2>(qg,k,v,out,bad,d,group,lane,
                            reinterpret_cast<threadgroup float *>(scratch));
}

// Apply the sigmoid gate interleaved with the original query, after
// attention and before the output projection.
kernel void hybrid_gate(device const float4 *qg [[buffer(0)]],
                        device float4 *out [[buffer(1)]],
                        device atomic_uint *bad [[buffer(2)]],
                        uint i [[threadgroup_position_in_grid]],
                        uint lane [[thread_index_in_simdgroup]]) {
    float4 g=qg[i*64+32+lane];
    float4 e=precise::exp(-abs(g));
    float4 value=out[i*32+lane]*(select(float4(1),e,g<0.0f)/(1+e));
    if (!all(isfinite(value))) row_reject(bad);
    out[i*32+lane]=value;
}
