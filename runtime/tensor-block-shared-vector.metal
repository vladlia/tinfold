// Decode with grouped queries. Four eight-lane teams share a SIMD group.
// Each team streams one interleaved stripe of the visible prefix and
// updates all H heads from the same key and value registers.
// H divides the query-to-KV head ratio. d[7] is the number of stripes.
// Per query head the FP32 workspace holds one peak and one denominator
// per stripe, followed by feature-major float4 partial numerators.
template<uint D, uint H>
struct GroupPartial {
    float4 acc[H][(D+31)/32];
    float peak[H], sum[H];
};

template<uint D, uint H, typename T>
inline void grouped_scan(device const T *q, device const T *k, device const T *v,
                         constant uint *d, uint head, uint col, uint stripe, uint stripes,
                         thread GroupPartial<D,H>& a) {
    constexpr uint parts=(D+31)/32;
    uint kv=head/(d[0]/d[1]), stride=d[1]*(D/4);
    float scale=as_type<float>(d[6]);
    k+=kv*D+col*4;
    v+=kv*D+col*4;
    float4 query[H][parts];
    for(uint h=0;h<H;h++) {
        a.peak[h]=-INFINITY;
        for(uint i=0;i<parts;i++) if(i*32+col*4<D) query[h][i]=online_load4(q,(head+h)*(D/4)+i*8+col);
    }
    for(uint pos=stripe;pos<d[3];pos+=stripes) {
        float4 key[parts], value[parts];
        for(uint i=0;i<parts;i++) if(i*32+col*4<D) {
            key[i]=online_load4(k,pos*stride+i*8);
            value[i]=online_load4(v,pos*stride+i*8);
        }
        for(uint h=0;h<H;h++) {
            float score=0;
            for(uint i=0;i<parts;i++) if(i*32+col*4<D) score+=dot(query[h][i],key[i]);
            score+=simd_shuffle_xor(score,1);
            score+=simd_shuffle_xor(score,2);
            score+=simd_shuffle_xor(score,4);
            score*=scale;
            // The larger term has unit weight. On the first finite
            // score the previous peak is -infinity, so the factor is zero.
            float delta=score-a.peak[h];
            float adjust=fast::exp(-abs(delta));
            float factor=delta>0 ? adjust : 1.0f;
            float weight=delta>0 ? 1.0f : adjust;
            a.peak[h]=max(a.peak[h],score);
            a.sum[h]=fma(a.sum[h],factor,weight);
            for(uint i=0;i<parts;i++) if(i*32+col*4<D) a.acc[h][i]=fma(value[i],weight,a.acc[h][i]*factor);
        }
    }
}

template<uint D, uint H, typename T>
inline void split_vector(device const T *q, device const T *k, device const T *v,
                         device float *tmp, constant uint *d, uint2 group, uint lane) {
    constexpr uint parts=(D+31)/32;
    uint stripe=group.x*4+lane/8, col=lane%8, stripes=d[7];
    uint head=group.y*H;
    GroupPartial<D,H> a={};
    grouped_scan(q,k,v,d,head,col,stripe,stripes,a);
    for(uint h=0;h<H;h++) {
        auto base=tmp+(head+h)*(D+2)*stripes;
        if(!col) {
            base[stripe]=a.peak[h];
            base[stripes+stripe]=a.sum[h];
        }
        auto dst=reinterpret_cast<device float4 *>(base+2*stripes);
        for(uint i=0;i<parts;i++) if(i*32+col*4<D) dst[(8*i+col)*stripes+stripe]=a.acc[h][i];
    }
}

#define SPLIT(NAME,T,D,H) \
kernel void NAME(device const T *q [[buffer(0)]], device const T *k [[buffer(1)]], \
                 device const T *v [[buffer(2)]], device float *tmp [[buffer(3)]], \
                 constant uint *d [[buffer(5)]], uint2 group [[threadgroup_position_in_grid]], \
                 uint lane [[thread_index_in_simdgroup]]) { \
    split_vector<D,H>(q,k,v,tmp,d,group,lane); \
}
SPLIT(block_split48_2,float,48,2)
SPLIT(block_split64_2,float,64,2)
SPLIT(block_split64_3,float,64,3)
SPLIT(block_split64_4,float,64,4)
SPLIT(block_bf_split64_2,ushort,64,2)
SPLIT(block_bf_split64_3,ushort,64,3)
SPLIT(block_bf_split64_4,ushort,64,4)
#undef SPLIT

// Eight SIMD groups cover up to 64 features, two float4 vectors per group.
// At width 48 only the first four groups have a second vector.
// Merge stripes against a common maximum before rounding the output.
template<uint D, uint stripes, typename T>
inline void merge_vector(device const float *tmp, device T *out, device atomic_uint *bad,
                         constant uint *d, uint head, uint sg, uint lane) {
    uint width=d[2];
    tmp+=head*stripes*(width+2);
    float peak=-INFINITY;
    // Keep the one to four stripe peaks per lane across the SIMD max.
    float peaks[stripes/32];
    for(uint i=0;i<stripes/32;i++) {
        peaks[i]=tmp[lane+32*i];
        peak=max(peak,peaks[i]);
    }
    peak=simd_max(peak);
    float sum=0;
    float4 acc[2]={};
    auto src=reinterpret_cast<device const float4 *>(tmp+2*stripes);
    for(uint stripe=0;stripe<stripes/32;stripe++) {
        uint j=lane+32*stripe;
        float adjust=fast::exp(peaks[stripe]-peak);
        sum+=tmp[stripes+j]*adjust;
        for(uint i=0;i<2;i++) if (sg+8*i<D/4) acc[i]+=src[(sg+8*i)*stripes+j]*adjust;
    }
    float denom=simd_sum(sum);
    for(uint i=0;i<2;i++) if (sg+8*i<D/4) {
        float4 result=simd_sum(acc[i]);
        if(!lane) for(uint j=0;j<4;j++)
            online_store(out+head*width+4*(sg+8*i)+j,result[j]/denom,bad);
    }
}
#define MERGE(NAME,T,D) \
kernel void NAME(device const float *tmp [[buffer(0)]], device T *out [[buffer(1)]], \
                 device atomic_uint *bad [[buffer(2)]], constant uint *d [[buffer(3)]], \
                 uint head [[threadgroup_position_in_grid]], uint sg [[simdgroup_index_in_threadgroup]], \
                 uint lane [[thread_index_in_simdgroup]]) { \
    if (d[7]==32) merge_vector<D,32>(tmp,out,bad,d,head,sg,lane); \
    else if (d[7]==64) merge_vector<D,64>(tmp,out,bad,d,head,sg,lane); \
    else if (d[7]==128) merge_vector<D,128>(tmp,out,bad,d,head,sg,lane); \
    else if (!sg && !lane) row_reject(bad); \
}
MERGE(block_merge48,float,48)
MERGE(block_merge_vector,float,64)
MERGE(block_bf_merge_vector,ushort,64)
#undef MERGE

// Keep the 32-stripe vector reduction inside one threadgroup. The
// feature-major transpose gives each SIMD group a contiguous reduction
// across stripes. No partials enter device memory.
template<uint D>
inline void paired_vector(device const float *q, device const float *k, device const float *v,
                           device float *out, device atomic_uint *bad, constant uint *d,
                           uint head, uint sg, uint lane, threadgroup float4 *tmp) {
    constexpr uint H=2, stride=(D+2)*8;
    uint stripe=sg*4+lane/8, col=lane%8;
    GroupPartial<D,H> a={};
    grouped_scan(q,k,v,d,head,col,stripe,32,a);
    for(uint h=0;h<H;h++) {
        auto base=tmp+h*stride;
        if(!col) reinterpret_cast<threadgroup float2 *>(base)[stripe]=float2(a.peak[h],a.sum[h]);
        for(uint i=0;i<(D+31)/32;i++) if(i*32+col*4<D)
            base[16+(8*i+col)*32+stripe]=a.acc[h][i];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for(uint h=0;h<H;h++) {
        auto base=tmp+h*stride;
        float2 stats=reinterpret_cast<threadgroup float2 *>(base)[lane];
        float adjust=fast::exp(stats.x-simd_max(stats.x));
        float denom=simd_sum(stats.y*adjust);
        for(uint i=sg;i<D/4;i+=8) {
            float4 result=simd_sum(base[16+i*32+lane]*adjust);
            if(!lane) for(uint j=0;j<4;j++)
                online_store(out+(head+h)*D+4*i+j,result[j]/denom,bad);
        }
    }
}

#define GROUPED_VECTOR(NAME,D) \
kernel void NAME(device const float *q [[buffer(0)]], device const float *k [[buffer(1)]], \
                 device const float *v [[buffer(2)]], device float *out [[buffer(3)]], \
                 device atomic_uint *bad [[buffer(4)]], constant uint *d [[buffer(5)]], \
                 uint group [[threadgroup_position_in_grid]], uint sg [[simdgroup_index_in_threadgroup]], \
                 uint lane [[thread_index_in_simdgroup]]) { \
    threadgroup float4 tmp[2*(D+2)*8]; \
    paired_vector<D>(q,k,v,out,bad,d,group*2,sg,lane,tmp); \
}
GROUPED_VECTOR(block_group48_2,48)
GROUPED_VECTOR(block_group64_2,64)
#undef GROUPED_VECTOR
