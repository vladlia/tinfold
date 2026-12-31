// One SIMD group computes a whole 128-channel projection. Query gates
// occupy the odd groups in the interleaved Q matrix. K and V append to
// the pending prefix, so no temporary KV or repeated head is required.
kernel void hybrid_step_qkv(device const float *x [[buffer(0)]],
                            device const ushort4 *wq [[buffer(1)]],
                            device const ushort4 *wk [[buffer(2)]],
                            device const ushort4 *wv [[buffer(3)]],
                            device const float4 *qgain [[buffer(4)]],
                            device const float4 *kgain [[buffer(5)]],
                            device const float4 *co [[buffer(6)]],
                            device const float4 *si [[buffer(7)]],
                            device float4 *query [[buffer(8)]],
                            device float4 *gate [[buffer(9)]],
                            device float4 *keys [[buffer(10)]],
                            device float4 *values [[buffer(11)]],
                            device atomic_uint *bad [[buffer(12)]],
                            constant uint *d [[buffer(13)]],
                            uint g [[threadgroup_position_in_grid]],
                            uint lane [[thread_index_in_simdgroup]]) {
    uint heads=d[0], kv=d[1], depth=d[2], start=d[4];
    bool q=g<2*heads, value=g>=2*heads+kv;
    uint i=(q ? g : g-2*heads-(value ? kv : 0))*32+lane;
    auto w=q ? wq : (value ? wv : wk);
    bool panel=d[q ? 8 : (value ? 10 : 9)];
    uint stride=panel ? 4 : (q ? 2*heads : kv)*32;
    w+=panel ? i/4*depth*4+i%4 : i;
    float4 y=0;
    for (uint t=0;t<depth;t++)
        y=fma(float4(x[t]),as_type<float4>(uint4(w[t*stride])<<16),y);
    if (!all(isfinite(y))) row_reject(bad);
    if (value) { values[start*kv*32+i]=y; return; }
    if (q && g%2) { gate[g/2*32+lane]=y; return; }
    float4 gain=q ? qgain[lane] : kgain[lane];
    y=hybrid_rotate(y,gain,co,si,d[7]/4,lane,bad);
    if (q) query[g/2*32+lane]=y;
    else keys[start*kv*32+i]=y;
}

// Keep a float4 per lane and share K/V across adjacent query heads.
// Each independent stripe scans the visible prefix in register storage.
template<uint H>
inline void hybrid_partial(device const float4 *q, device const float4 *k,
                           device const float4 *v, device float *tmp,
                           device const float4 *pk, device const float4 *pv,
                           constant uint *d, uint2 g, uint lane) {
    uint head=g.y*H, stripes=d[5], stride=d[1]*32;
    uint offset=head/(d[0]/d[1])*32+lane;
    float4 query[H], acc[H]={};
    float peak[H], mass[H]={};
    for(uint h=0;h<H;h++) {
        query[h]=q[(head+h)*32+lane];
        peak[h]=-INFINITY;
    }
    for(uint pos=g.x;pos<d[3];pos+=stripes) {
        bool saved=pos<d[11];
        uint i=(saved ? pos : pos-d[11])*stride+offset;
        float4 key=saved ? pk[i] : k[i], value=saved ? pv[i] : v[i];
        for(uint h=0;h<H;h++) {
            float score=simd_sum(dot(query[h],key))*0.08838834764831845f;
            float diff=score-peak[h], adjust=fast::exp(-abs(diff));
            float factor=diff>0 ? adjust : 1.0f;
            float weight=diff>0 ? 1.0f : adjust;
            peak[h]=max(peak[h],score);
            mass[h]=fma(mass[h],factor,weight);
            acc[h]=fma(value,weight,acc[h]*factor);
        }
    }
    for(uint h=0;h<H;h++) {
        auto base=tmp+(head+h)*130*stripes;
        if(!lane) {
            base[g.x]=peak[h];
            base[stripes+g.x]=mass[h];
        }
        auto partial=reinterpret_cast<device float4 *>(base+2*stripes);
        partial[lane*stripes+g.x]=acc[h];
    }
}

kernel void hybrid_step_partial(device const float4 *q [[buffer(0)]],
                                device const float4 *k [[buffer(1)]],
                                device const float4 *v [[buffer(2)]],
                                device float *tmp [[buffer(3)]],
                                device const float4 *pk [[buffer(4)]],
                                device const float4 *pv [[buffer(5)]],
                                constant uint *d [[buffer(6)]],
                                uint2 g [[threadgroup_position_in_grid]],
                                uint lane [[thread_index_in_simdgroup]]) {
    if (d[6]==2) hybrid_partial<2>(q,k,v,tmp,pk,pv,d,g,lane);
    else hybrid_partial<1>(q,k,v,tmp,pk,pv,d,g,lane);
}

// Each SIMD group merges the partials for one float4. Empty stripes
// have zero mass and a peak of -infinity.
kernel void hybrid_step_merge(device const float *tmp [[buffer(0)]],
                              device const float4 *gate [[buffer(1)]],
                              device float4 *out [[buffer(2)]],
                              device atomic_uint *bad [[buffer(3)]],
                              constant uint *d [[buffer(4)]],
                              uint2 g [[threadgroup_position_in_grid]],
                              uint lane [[thread_index_in_simdgroup]]) {
    uint stripes=d[5];
    auto base=tmp+g.y*130*stripes;
    float peak=base[lane];
    if(stripes==64) peak=max(peak,base[lane+32]);
    peak=simd_max(peak);
    auto partial=reinterpret_cast<device const float4 *>(base+2*stripes);
    float mass=0;
    float4 acc=0;
    for(uint i=lane;i<stripes;i+=32) {
        float scale=fast::exp(base[i]-peak);
        mass+=base[stripes+i]*scale;
        acc+=partial[g.x*stripes+i]*scale;
    }
    float4 result=simd_sum(acc)/simd_sum(mass);
    if (!lane) {
        uint index=g.y*32+g.x;
        float4 a=gate[index], e=precise::exp(-abs(a));
        float4 gated=result*(select(float4(1),e,a<0.0f)/(1+e));
        if (!all(isfinite(gated))) row_reject(bad);
        out[index]=gated;
    }
}
