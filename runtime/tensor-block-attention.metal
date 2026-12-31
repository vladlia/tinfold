#if !defined(TF_NO_RESIDENT) && !defined(TF_NO_PANELS) && !defined(TF_NO_CHAIN)
// d = heads, KV heads, head width, cache length including pending rows,
// committed length, active rows, FP32 attention scale bits. Cache bindings
// start at the layer base. Angle tables start at the first pending row.
inline void block_rotate(device const float *src, device float *dst,
                         uint span, float co, float si, device atomic_uint *bad) {
    float a=src[0], b=src[span];
    // Match the two separately rounded products in each split-half rotation.
    dst[0]=chain_operand(a*co-b*si,bad);
    dst[span]=chain_operand(b*co+a*si,bad);
}

kernel void block_rope(device float *q [[buffer(0)]],
                       device const float *k [[buffer(1)]],
                       device const float *v [[buffer(2)]],
                       device const float *cosine [[buffer(3)]],
                       device const float *sine [[buffer(4)]],
                       device float *keys [[buffer(5)]],
                       device float *values [[buffer(6)]],
                       device atomic_uint *bad [[buffer(7)]],
                       constant uint *d [[buffer(8)]],
                       uint i [[thread_position_in_grid]]) {
    uint span=d[2]/2, j=i%span, head=i/span;
    uint row=head/d[0], h=head%d[0], angle=row*span+j;
    float co=cosine[angle], si=sine[angle];
    device float *query=q+head*d[2]+j;
    block_rotate(query,query,span,co,si,bad);
    if (h>=d[1]) return;
    uint src=(row*d[1]+h)*d[2]+j;
    uint dst=src+d[4]*d[1]*d[2];
    block_rotate(k+src,keys+dst,span,co,si,bad);
    values[dst]=v[src];
    values[dst+span]=v[src+span];
}

kernel void block_scores(device const float *q [[buffer(0)]],
                         device const float *keys [[buffer(1)]],
                         device float *scores [[buffer(2)]],
                         constant uint *d [[buffer(3)]],
                         uint2 id [[thread_position_in_grid]]) {
    if (id.x>d[4]+id.y/d[0]) return;
    uint kv=(id.y%d[0])/(d[0]/d[1]);
    uint key=(id.x*d[1]+kv)*d[2], query=id.y*d[2];
    float acc=0;
    for (uint j=0;j<d[2];++j)
        acc=fma(q[query+j],keys[key+j],acc);
    scores[id.y*d[3]+id.x]=acc;
}

// Keep exponentials and probabilities scaled by 2^64. Metal can flush
// subnormals. One binary32 subnormal unit now equals 2^-85. Round to
// that grid once, including for quotients that would otherwise round twice.
inline float block_probability(float v, float sum) {
    if (v==0) return v;
    if (v>=sum*0x1p-62f) return normal_quotient(v,sum);
    uint x=as_type<uint>(v), y=as_type<uint>(sum);
    int shift=int(x>>23)-int(y>>23)+85;
    if (shift < -1) return 0;
    x=(x&0x7fffffu)|0x800000u;
    y=(y&0x7fffffu)|0x800000u;
    if (shift<0) return x>y ? 0x1p-85f : 0;
    ulong numerator=ulong(x)<<shift;
    uint q=uint(numerator/y);
    uint twice=uint(numerator-ulong(q)*y)*2;
    q+=uint(twice>y || (twice==y && (q&1u)));
    return float(q)*0x1p-85f;
}

inline float block_exp(float z, device atomic_uint *bad) {
    if (!isfinite(z)) { row_reject(bad); z=0; }
    float v=z<=-104.0f ? 0.0f : row_exp_scaled(z,64);
    return v<0x1p-62f ? rint(v*0x1p85f)*0x1p-85f : v;
}

// One SIMD group per row. Each lane owns the same positions throughout.
// The ordered sum is the only pass that consumes another lane's values.
kernel void block_local_softmax(device float *scores [[buffer(0)]],
                                device atomic_uint *bad [[buffer(1)]],
                                constant uint *d [[buffer(2)]],
                                threadgroup float *tmp [[threadgroup(0)]],
                                uint i [[threadgroup_position_in_grid]],
                                uint lane [[thread_index_in_simdgroup]],
                                uint lanes [[threads_per_simdgroup]]) {
    device float *row=scores+i*d[3];
    uint n=d[4]+1+i/d[0];
    float scale=as_type<float>(d[6]);
    float hi=-INFINITY;
    for (uint j=lane;j<n;j+=lanes) {
        float x=row[j];
        if (x!=0 && abs(x)<0x1p-100f) row_reject(bad);
        tmp[j]=x*scale;
        hi=max(hi,tmp[j]);
    }
    hi=simd_max(hi);
    for (uint j=lane;j<n;j+=lanes) tmp[j]=block_exp(tmp[j]-hi,bad);
    simdgroup_barrier(mem_flags::mem_threadgroup);
    float sum=0;
    if (!lane) {
        uint j=0;
        for (;j+8<=n;j+=8) {
            #pragma unroll
            for (uint t=0;t<8;t++) sum+=tmp[j+t];
        }
        for (;j<n;++j) sum+=tmp[j];
    }
    sum=simd_broadcast_first(sum)*0x1p-64f;
    for (uint j=lane;j<n;j+=lanes)
        row[j]=block_probability(tmp[j],sum);
}

// Parallelize the independent exponentials and divisions. Only the sum
// must visit positions in order. Inactive causal entries remain untouched.
kernel void block_softmax(device float *scores [[buffer(0)]],
                          device atomic_uint *bad [[buffer(1)]],
                          constant uint *d [[buffer(2)]],
                          uint i [[threadgroup_position_in_grid]],
                          uint lane [[thread_index_in_threadgroup]]) {
    device float *row=scores+i*d[3];
    uint n=d[4]+1+i/d[0];
    float scale=as_type<float>(d[6]);
    threadgroup float partial[128];
    float hi=-INFINITY;
    for (uint j=lane;j<n;j+=128) {
        float x=row[j];
        if (x!=0 && abs(x)<0x1p-100f) row_reject(bad);
        hi=max(hi,x*scale);
    }
    partial[lane]=hi;
    for (uint step=64;step;step>>=1) {
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if (lane<step) partial[lane]=max(partial[lane],partial[lane+step]);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    hi=partial[0];
    for (uint j=lane;j<n;j+=128) {
        row[j]=block_exp(row[j]*scale-hi,bad);
    }
    threadgroup_barrier(mem_flags::mem_device|mem_flags::mem_threadgroup);
    if (!lane) {
        float sum=0;
        for (uint j=0;j<n;++j) sum+=row[j];
        partial[0]=sum*0x1p-64f;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint j=lane;j<n;j+=128) {
        row[j]=block_probability(row[j],partial[0]);
    }
}

kernel void block_values(device const float *scores [[buffer(0)]],
                         device const float *values [[buffer(1)]],
                         device float *out [[buffer(2)]],
                         device atomic_uint *bad [[buffer(3)]],
                         constant uint *d [[buffer(4)]],
                         uint2 id [[thread_position_in_grid]]) {
    uint kv=(id.y%d[0])/(d[0]/d[1]), stride=d[1]*d[2];
    uint col=kv*d[2]+id.x;
    float acc=0;
    bool reject=false;
    for (uint p=0;p<=d[4]+id.y/d[0];++p) {
        float w=scores[id.y*d[3]+p], v=values[p*stride+col];
        // Decline if an intermediate itself needs subnormal rounding.
        acc=fma(w,v,acc);
        reject=reject || (acc!=0 && abs(acc)<0x1p-62f);
    }
    if (reject) row_reject(bad);
    out[id.y*d[2]+id.x]=chain_operand(acc*0x1p-64f,bad);
}
#include "tensor-block-online.metal"
#include "tensor-block-tiles.metal"
#endif
