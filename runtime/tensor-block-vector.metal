// Decode: one group per query head. Each eight-lane team streams every
// 32nd key and keeps its own online softmax in registers. Merge the 32
// partial numerators and denominators once, without storing scores.
template<uint D, typename T>
inline void vector_attention(device const T *q, device const T *k,
                             device const T *v, device T *out,
                             device atomic_uint *bad, constant uint *d,
                             uint head, uint sg, uint lane, threadgroup float *tmp) {
    constexpr uint parts=(D+31)/32;
    uint stripe=sg*4+lane/8, col=lane%8;
    uint stride=d[1]*(D/4), kv=head/(d[0]/d[1]);
    float scale=as_type<float>(d[6]);
    k+=kv*D+col*4;
    v+=kv*D+col*4;
    float4 query[parts], acc[parts]={};
    for (uint i=0;i<parts;i++) if (i*32+col*4<D) query[i]=online_load4(q,head*(D/4)+i*8+col);
    float peak=-INFINITY, sum=0;
    for (uint pos=stripe;pos<d[3];pos+=32) {
        float score=0;
        for (uint i=0;i<parts;i++) if (i*32+col*4<D) score+=dot(query[i],online_load4(k,pos*stride+i*8));
        score+=simd_shuffle_xor(score,1);
        score+=simd_shuffle_xor(score,2);
        score+=simd_shuffle_xor(score,4);
        score*=scale;
        float hi=max(peak,score);
        float factor=fast::exp(peak-hi), weight=fast::exp(score-hi);
        peak=hi;
        sum=fma(sum,factor,weight);
        for (uint i=0;i<parts;i++)
            if (i*32+col*4<D) acc[i]=fma(online_load4(v,pos*stride+i*8),weight,acc[i]*factor);
    }
    // Feature-major scratch lets each SIMD group read a contiguous
    // row and reduce it across stripes. Empty stripes have zero mass.
    if (col==0) {
        tmp[stripe]=peak;
        tmp[32+stripe]=sum;
    }
    for (uint i=0;i<parts;i++)
        for (uint j=0;j<4;j++)
            if (i*32+col*4<D) tmp[(2+32*i+4*col+j)*32+stripe]=acc[i][j];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    float high=tmp[lane];
    float adjust=fast::exp(high-simd_max(high));
    float denom=simd_sum(tmp[32+lane]*adjust);
    for (uint i=sg;i<D;i+=8) {
        float value=simd_sum(tmp[(2+i)*32+lane]*adjust);
        if (!lane) online_store(out+head*D+i,value/denom,bad);
    }
}

#define VECTOR_ATTENTION(NAME,T,D) \
kernel void NAME(device const T *q [[buffer(0)]], \
                             device const T *k [[buffer(1)]], \
                             device const T *v [[buffer(2)]], \
                             device T *out [[buffer(3)]], \
                             device atomic_uint *bad [[buffer(4)]], \
                             constant uint *d [[buffer(5)]], \
                             uint head [[threadgroup_position_in_grid]], \
                             uint sg [[simdgroup_index_in_threadgroup]], \
                             uint lane [[thread_index_in_simdgroup]]) { \
    threadgroup float tmp[(D+2)*32]; \
    vector_attention<D>(q,k,v,out,bad,d,head,sg,lane,tmp); \
}
VECTOR_ATTENTION(block_vector32,float,32)
VECTOR_ATTENTION(block_vector48,float,48)
VECTOR_ATTENTION(block_bf_vector32,ushort,32)
VECTOR_ATTENTION(block_vector64,float,64)
VECTOR_ATTENTION(block_bf_vector64,ushort,64)
VECTOR_ATTENTION(block_vector128,float,128)
VECTOR_ATTENTION(block_bf_vector128,ushort,128)
#undef VECTOR_ATTENTION
