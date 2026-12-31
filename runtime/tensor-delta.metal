// Gated delta, D=128, four causal taps. d = rows, key heads, value heads.
// One 32-lane SIMD group per threadgroup. State is [value head,value,key].
// Keep candidate history and state private until all three kernels succeed.
inline void delta_reject(device atomic_uint *bad) {
    atomic_store_explicit(bad,1u,memory_order_relaxed);
}

inline float4 delta_silu(float4 x) {
    float4 e=precise::exp(-abs(x));
    return x*(select(float4(1),e,x<0.0f)/(1.0f+e));
}

// Index the concatenation of three saved samples and the incoming rows.
inline float delta_sample(device const float *x, device const float *history,
                          uint row, uint stride, uint c) {
    return row<3 ? history[c*3+row] : x[(row-3)*stride+c];
}

inline float2 delta_gates(float a, float b, float log_a, float bias,
                          device atomic_uint *bad) {
    float t=a+bias, e=precise::exp(-abs(t)), y=1.0f+e;
    float softplus=max(t,0.0f)+(precise::log(y)+(e-(y-1.0f))/y);
    float rate=precise::exp(log_a)*softplus;
    float u=precise::exp(-abs(b));
    float2 gates=float2(precise::exp(-rate),(b<0 ? u : 1.0f)/(1.0f+u));
    if (!isfinite(t) || !isfinite(b) || !isfinite(log_a) ||
        !all(isfinite(gates))) delta_reject(bad);
    return gates;
}

// Filter Q/K/V, normalize Q and K, and append a [row,head] gate pair
// table to the scratch buffer. The scan reuses each pair across 128 rows.
kernel void delta_conv(device const float *x [[buffer(0)]],
                       device const float *history [[buffer(1)]],
                       device const float4 *weights [[buffer(2)]],
                       device float4 *filtered [[buffer(3)]],
                       device const float *a [[buffer(4)]],
                       device const float *b [[buffer(5)]],
                       device const float *log_a [[buffer(6)]],
                       device const float *bias [[buffer(7)]],
                       constant uint *d [[buffer(8)]],
                       device atomic_uint *bad [[buffer(9)]],
                       uint2 g [[threadgroup_position_in_grid]],
                       uint lane [[thread_index_in_simdgroup]]) {
    uint width=(2*d[1]+d[2])*128, start=g.x*128+lane*4;
    float4 v;
    for (uint i=0;i<4;i++) {
        uint c=start+i;
        float4 w=weights[c];
        v[i]=delta_sample(x,history,g.y,width,c)*w.x
            +delta_sample(x,history,g.y+1,width,c)*w.y
            +delta_sample(x,history,g.y+2,width,c)*w.z
            +x[g.y*width+c]*w.w;
    }
    v=delta_silu(v);
    if (g.x<2*d[1]) {
        float sum=simd_sum(dot(v,v));
        if (!isfinite(sum)) delta_reject(bad);
        float scale=precise::rsqrt(sum+1e-6f);
        if (g.x<d[1]) scale*=0.08838834764831845f;
        v*=scale;
    }
    if (!all(isfinite(v))) delta_reject(bad);
    filtered[(g.y*width+start)/4]=v;
    if (lane==0 && g.x<d[2]) {
        uint i=g.y*d[2]+g.x;
        float2 gates=delta_gates(a[i],b[i],log_a[g.x],bias[g.x],bad);
        auto table=reinterpret_cast<device float2 *>(filtered+d[0]*(width/4));
        table[i]=gates;
    }
}

// Each lane keeps four consecutive key components in registers across
// the entire sequence. Only the scalar prediction and readout are reduced.
kernel void delta_scan(device const float4 *filtered [[buffer(0)]],
                       device const float4 *initial [[buffer(1)]],
                       device float4 *next [[buffer(2)]],
                       device float *result [[buffer(3)]],
                       constant uint *d [[buffer(4)]],
                       device atomic_uint *bad [[buffer(5)]],
                       uint2 g [[threadgroup_position_in_grid]],
                       uint lane [[thread_index_in_simdgroup]]) {
    uint stride=(2*d[1]+d[2])*32, head=g.y/(d[2]/d[1]);
    uint col=g.y*128+g.x, index=col*32+lane;
    auto table=reinterpret_cast<device const float2 *>(filtered+d[0]*stride);
    auto values=reinterpret_cast<device const float *>(filtered+2*d[1]*32);
    float4 state=initial[index];
    for (uint i=0;i<d[0];i++) {
        uint at=i*stride+head*32+lane;
        float2 gates=table[i*d[2]+g.y];
        float4 key=filtered[at+d[1]*32], query=filtered[at];
        float value=values[i*stride*4+col];
        state*=gates.x;
        float delta=(value-simd_sum(dot(state,key)))*gates.y;
        state=fma(key,float4(delta),state);
        float out=simd_sum(dot(state,query));
        if (lane==0) result[i*d[2]*128+col]=out;
    }
    if (!all(isfinite(state))) delta_reject(bad);
    next[index]=state;
}

kernel void delta_finish(device const float4 *result [[buffer(0)]],
                         device const float4 *z [[buffer(1)]],
                         device const float4 *gain [[buffer(2)]],
                         device float4 *out [[buffer(3)]],
                         device const float *x [[buffer(4)]],
                         device const float *history [[buffer(5)]],
                         device float *next [[buffer(6)]],
                         constant uint *d [[buffer(7)]],
                         device atomic_uint *bad [[buffer(8)]],
                         uint2 g [[threadgroup_position_in_grid]],
                         uint lane [[thread_index_in_simdgroup]]) {
    uint i=(g.y*d[2]+g.x)*32+lane;
    float4 v=result[i];
    float sum=simd_sum(dot(v,v));
    float4 gated=v*precise::rsqrt(sum/128.0f+1e-6f)*gain[lane]*delta_silu(z[i]);
    if (!isfinite(sum) || !all(isfinite(gated))) delta_reject(bad);
    out[i]=gated;

    // A short chunk retains the tail of the previous history.
    uint width=(2*d[1]+d[2])*128;
    for (uint c=i;c<width;c+=d[0]*d[2]*32) {
        for (uint j=0;j<3;j++) {
            float sample=delta_sample(x,history,d[0]+j,width,c);
            if (!isfinite(sample)) delta_reject(bad);
            next[c*3+j]=sample;
        }
    }
}

#ifndef TF_NO_PANELS
// A single row needs no inter-token barrier for convolution. Assign
// each QKV or Z head to one SIMD group. Extra groups compute A and B
// together, with one lane per value head and no padded output reads.
inline float4 delta_dot4(device const float *x, device const ushort4 *w,
                         uint col, uint width, uint depth, uint panel) {
    w+=panel ? col/4*depth*4+col%4 : col;
    uint stride=panel ? 4 : width/4;
    float4 acc=0;
    for (uint i=0;i<depth;i++) {
        float4 v=as_type<float4>(uint4(w[i*stride])<<16);
        acc=fma(float4(x[i]),v,acc);
    }
    return acc;
}

kernel void delta_step_input(device const float *x [[buffer(0)]],
                             device const ushort4 *qkv [[buffer(1)]],
                             device const ushort4 *z [[buffer(2)]],
                             device const ushort *a [[buffer(3)]],
                             device const ushort *b [[buffer(4)]],
                             device const float4 *conv [[buffer(5)]],
                             device const float *log_a [[buffer(6)]],
                             device const float *bias [[buffer(7)]],
                             device const float *old [[buffer(8)]],
                             device float *next [[buffer(9)]],
                             device float4 *filtered [[buffer(10)]],
                             device float4 *gate [[buffer(11)]],
                             constant uint *d [[buffer(12)]],
                             device atomic_uint *bad [[buffer(13)]],
                             uint g [[threadgroup_position_in_grid]],
                             uint lane [[thread_index_in_simdgroup]]) {
    uint depth=d[0], hk=d[1], hv=d[2], heads=2*hk+hv;
    if (g>=heads+hv) {
        uint h=(g-heads-hv)*32+lane;
        if (h>=hv) return;
        uint stride=(hv+3)&~3u;
        float2 pair=0;
        for (uint k=0;k<depth;k++) {
            uint ia=d[5] ? (h/16*depth+k)*16+h%16 : k*stride+h;
            uint ib=d[6] ? (h/16*depth+k)*16+h%16 : k*stride+h;
            pair=fma(float2(x[k]),as_type<float2>(uint2(a[ia],b[ib])<<16),pair);
        }
        auto table=reinterpret_cast<device float2 *>(filtered+heads*32);
        table[h]=delta_gates(pair.x,pair.y,log_a[h],bias[h],bad);
        return;
    }
    if (g>=heads) {
        uint col=(g-heads)*32+lane;
        float4 v=delta_dot4(x,z,col,hv*128,depth,d[4]);
        if (!all(isfinite(v))) delta_reject(bad);
        gate[col]=v;
        return;
    }
    uint col=g*32+lane;
    float4 v=delta_dot4(x,qkv,col,heads*128,depth,d[3]);
    if (!all(isfinite(v))) delta_reject(bad);
    // One lane owns all taps of a channel. Load all three before
    // shifting in place on later steps of the same private command.
    for (uint i=0;i<4;i++) {
        uint c=col*4+i, base=c*3;
        device const float *src=d[7] ? next : old;
        float4 taps=float4(src[base],src[base+1],src[base+2],v[i]);
        next[base]=taps.y;
        next[base+1]=taps.z;
        next[base+2]=taps.w;
        float4 w=conv[c];
        v[i]=taps.x*w.x+taps.y*w.y+taps.z*w.z+taps.w*w.w;
    }
    v=delta_silu(v);
    if (g<2*hk) {
        float sum=simd_sum(dot(v,v));
        if (!isfinite(sum)) delta_reject(bad);
        float scale=precise::rsqrt(sum+1e-6f);
        if (g<hk) scale*=0.08838834764831845f;
        v*=scale;
    }
    if (!all(isfinite(v))) delta_reject(bad);
    filtered[col]=v;
}

kernel void delta_step_scan(device const float4 *filtered [[buffer(0)]],
                            device const float4 *old [[buffer(1)]],
                            device float4 *next [[buffer(2)]],
                            device float *result [[buffer(3)]],
                            constant uint *d [[buffer(4)]],
                            device atomic_uint *bad [[buffer(5)]],
                            uint2 g [[threadgroup_position_in_grid]],
                            uint lane [[thread_index_in_simdgroup]]) {
    uint hk=d[1], hv=d[2], col=g.y*128+g.x, i=col*32+lane;
    uint at=g.y/(hv/hk)*32+lane;
    auto table=reinterpret_cast<device const float2 *>(filtered+(2*hk+hv)*32);
    float2 gates=table[g.y];
    float4 state=(d[0] ? old[i] : next[i])*gates.x;
    float4 key=filtered[at+hk*32];
    float value=filtered[2*hk*32+col/4][col%4];
    float error=(value-simd_sum(dot(state,key)))*gates.y;
    state=fma(key,float4(error),state);
    if (!all(isfinite(state))) delta_reject(bad);
    next[i]=state;
    float out=simd_sum(dot(state,filtered[at]));
    if (!lane) result[col]=out;
}

kernel void delta_step_finish(device const float4 *result [[buffer(0)]],
                              device const float4 *z [[buffer(1)]],
                              device const float4 *gain [[buffer(2)]],
                              device float4 *out [[buffer(3)]],
                              constant uint *d [[buffer(4)]],
                              device atomic_uint *bad [[buffer(5)]],
                              uint head [[threadgroup_position_in_grid]],
                              uint lane [[thread_index_in_simdgroup]]) {
    uint i=head*32+lane;
    float4 v=result[i];
    float sum=simd_sum(dot(v,v));
    float4 gated=v*precise::rsqrt(sum/128.0f+1e-6f)*gain[lane]*delta_silu(z[i]);
    if (!isfinite(sum) || !all(isfinite(gated))) delta_reject(bad);
    out[i]=gated;
}

// Project the scan's gated values back to a narrow residual stream.
// One SIMD group reduces four output columns of one row. As in the
// recurrent readout the FP32 sum can round differently from ordered FMA.
// d = rows, outputs, depth, reserved, panel layout.
kernel void delta_project_out(device const float *x [[buffer(0)]],
                              device const ushort4 *weights [[buffer(1)]],
                              device float *out [[buffer(2)]],
                              constant uint *d [[buffer(3)]],
                              device atomic_uint *bad [[buffer(4)]],
                              uint2 g [[threadgroup_position_in_grid]],
                              uint lane [[thread_index_in_simdgroup]]) {
    uint width=d[1], depth=d[2], stride=d[4] ? 4 : (width+3)/4;
    weights+=d[4] ? g.x/4*depth*4+g.x%4 : g.x;
    x+=g.y*depth;
    float4 acc=0;
    #pragma unroll 4
    for (uint k=lane;k<depth;k+=32) {
        float4 w=as_type<float4>(uint4(weights[k*stride])<<16);
        acc=fma(float4(x[k]),w,acc);
    }
    float4 result=simd_sum(acc);
    uint col=g.x*4+lane;
    if (lane<4 && col<width) {
        float value=result[lane];
        if (!isfinite(value)) delta_reject(bad);
        out[g.y*width+col]=value;
    }
}
#endif
