// Consecutive rows of a tile enumerate the query heads for one KV head,
// then continue with the next token. Physical rows contain all heads.
inline uint query_index(uint i, uint kv, uint ratio, uint heads) {
    return (i/ratio)*heads+kv*ratio+i%ratio;
}

// One SIMD group owns eight queries sharing a KV head. Use explicit
// stores between matrix operations and reductions so no assumption about
// the lane layout inside a matrix fragment enters the softmax.
#include <metal_simdgroup_matrix>

using OnlineTile = simdgroup_float8x8;

// A quad normalizes one row of 32 scores. Update its running maximum
// and denominator and return the scale for the old weighted value sum.
// Ignore both future positions and duplicated keys in a shifted tail load.
inline float online_weights(threadgroup float *tmp, uint lane, uint base,
                            uint last, uint length, float scale,
                            thread float &hi, thread float &sum) {
    uint col=lane%4;
    uint offset=lane/4*32+col*4;
    float4 w[2];
    float peak=hi;
    for(uint j=0;j<2;j++){
        uint x=col*4+j*16, block=base+(x/8)*8;
        uint4 pos=uint4(min(block,length-8)+x%8)+uint4(0,1,2,3);
        float4 val=*reinterpret_cast<threadgroup float4 *>(tmp+offset+j*16);
        w[j]=select(float4(-INFINITY),val*scale,(pos>=block)&(pos<=last));
        peak=max(peak,max(max(w[j].x,w[j].y),max(w[j].z,w[j].w)));
    }
    peak=max(peak,simd_shuffle_xor(peak,1));
    peak=max(peak,simd_shuffle_xor(peak,2));
    float factor=fast::exp(hi-peak);
    hi=peak;
    float4 part=0;
    for(uint j=0;j<2;j++){
        float4 z=fast::exp(w[j]-peak);
        part+=z;
        *reinterpret_cast<threadgroup float4 *>(tmp+offset+j*16)=z;
    }
    float add=part.x+part.y+part.z+part.w;
    add+=simd_shuffle_xor(add,1);
    add+=simd_shuffle_xor(add,2);
    sum=fma(sum,factor,add);
    return factor;
}

inline float online_probabilities(thread OnlineTile *scores, thread OnlineTile *prob,
                                  threadgroup float *tmp, uint lane, uint base,
                                  uint last, uint length, float scale,
                                  thread float &hi, thread float &sum) {
    for (uint i=0;i<4;++i) simdgroup_store(scores[i],tmp+i*8,32);
    simdgroup_barrier(mem_flags::mem_threadgroup);

    float factor=online_weights(tmp,lane,base,last,length,scale,hi,sum);
    simdgroup_barrier(mem_flags::mem_threadgroup);
    for (uint i=0;i<4;++i) simdgroup_load(prob[i],tmp+i*8,32);
    simdgroup_barrier(mem_flags::mem_threadgroup);
    return factor;
}

template<uint D, uint QueryStride = 1>
inline void online_attention(device const float *q, device const float *k,
                             device const float *v, device float *out,
                             device atomic_uint *bad, constant uint *d,
                             uint2 group, uint lane, threadgroup float *tmp) {
    uint first=group.x*8, kv=group.y, ratio=d[0]/d[1];
    uint total=d[5]*ratio, stride=d[1]*D;
    uint end=d[4]+1+(min(first+8,total)-1)/ratio;
    uint r=first+lane/4, col=lane%4;
    uint idx=query_index(r,kv,ratio,d[0])*D;
    float scale=as_type<float>(d[6]);
    k+=kv*D;
    v+=kv*D;
    // Pack the query fragment once. Each quad owns one row.
    for (uint j=col;j<D;j+=4)
        tmp[lane/4*D+j]=r<total ? q[idx*QueryStride+j] : 0;
    simdgroup_barrier(mem_flags::mem_threadgroup);
    OnlineTile query[D/8];
    for (uint t=0;t<D/8;t++) simdgroup_load(query[t],tmp+t*8,D);
    simdgroup_barrier(mem_flags::mem_threadgroup);

    float acc[D/4]={};
    float hi=-INFINITY, sum=0;
    for (uint base=0;base<end;base+=32) {
        OnlineTile scores[4];
        #pragma unroll
        for (uint i=0;i<4;++i) scores[i]=make_filled_simdgroup_matrix<float,8,8>(0);
        for (uint i=0;i<4;++i) {
            uint p=base+i*8;
            // Load a complete fragment even at the edge by overlapping
            // the preceding tile. The reduction masks the extra positions.
            uint start=min(p,d[3]-8);
            for (uint t=0;t<D/8;t++) {
                OnlineTile key;
                simdgroup_load(key,k+start*stride+t*8,stride,ulong2(0),true);
                simdgroup_multiply_accumulate(scores[i],query[t],key,scores[i]);
            }
        }
        OnlineTile prob[4];
        float factor=online_probabilities(scores,prob,tmp,lane,base,d[4]+r/ratio,d[3],scale,hi,sum);
        for (uint t=0;t<D/8;t++) {
            OnlineTile block=make_filled_simdgroup_matrix<float,8,8>(0);
            for (uint i=0;i<4;i++) {
                OnlineTile value;
                uint start=min(base+i*8,d[3]-8);
                simdgroup_load(value,v+start*stride+t*8,stride);
                simdgroup_multiply_accumulate(block,prob[i],value,block);
            }
            simdgroup_store(block,tmp+t*8,D);
        }
        simdgroup_barrier(mem_flags::mem_threadgroup);
        for (uint j=0;j<D/4;j++)
            acc[j]=fma(acc[j],factor,tmp[lane/4*D+j*4+col]);
        simdgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (r<total)
        for (uint j=0;j<D/4;j++)
            out[idx+j*4+col]=chain_operand(acc[j]/sum,bad);
}

#define ONLINE(D) \
kernel void block_online##D(device const float *q [[buffer(0)]], \
                             device const float *k [[buffer(1)]], \
                             device const float *v [[buffer(2)]], \
                             device float *out [[buffer(3)]], \
                             device atomic_uint *bad [[buffer(4)]], \
                             constant uint *d [[buffer(5)]], \
                             uint2 group [[threadgroup_position_in_grid]], \
                             uint lane [[thread_index_in_simdgroup]]) { \
    threadgroup float4 scratch[2*D]; \
    online_attention<D>(q,k,v,out,bad,d,group,lane,reinterpret_cast<threadgroup float *>(scratch)); \
}
#ifndef TF_NO_CHAIN
ONLINE(32)
ONLINE(48)
ONLINE(64)
#endif
ONLINE(128)
#undef ONLINE

#ifndef TF_NO_CHAIN
inline float online_load(float x) { return x; }
inline float online_load(ushort x) { return bf_load(x); }
inline float4 online_load4(device const float *p, uint i) {
    return reinterpret_cast<device const float4 *>(p)[i];
}
inline float4 online_load4(device const ushort *p, uint i) {
    ushort4 x=reinterpret_cast<device const ushort4 *>(p)[i];
    return as_type<float4>(uint4(x)<<16);
}
inline void online_store(device float *out, float x, device atomic_uint *bad) {
    *out=chain_operand(x,bad);
}
inline void online_store(device ushort *out, float x, device atomic_uint *bad) {
    *out=bf_store(x,bad);
}

// Lay out each 8x8 fragment contiguously, widening BF16 once on load.
// Shift the final load exactly as in online_weights to keep reads in bounds.
template<uint D, uint G, typename T>
inline void online_stage(uint base, uint length, uint stride, uint sg, uint lane,
                         threadgroup float4 *tile, device const T *srcbuf,
                         threadgroup float4 *valbuf=nullptr, device const T *v=nullptr) {
    for (uint j=sg*32+lane;j<32*D/4;j+=G*32) {
        uint row=j/(D/4), x=j%(D/4);
        uint src=(min(base+(row/8)*8,length-8)+row%8)*(stride/4)+x;
        uint pos=((row/8)*(D/8)+x/2)*16+(row%8)*2+x%2;
        tile[pos]=online_load4(srcbuf,src);
        if (G>1) valbuf[pos]=online_load4(v,src);
    }
}

// Each SIMD group owns a private 8x32 workspace for matrix exchange.
// Four or eight groups share both tiles, including barriers for inactive groups.
// One group reuses the key tile for values to bound scratch at large D.
template<uint D, uint G, typename T>
inline void staged_attention(device const T *q, device const T *k, device const T *v,
                             device T *out, device atomic_uint *bad, constant uint *d,
                             uint2 group, uint lane, uint sg, threadgroup float4 *scratch,
                             threadgroup float4 *keybuf, threadgroup float4 *valbuf) {
    auto tmp=reinterpret_cast<threadgroup float *>(scratch+64*sg);
    auto keys=reinterpret_cast<threadgroup float *>(keybuf);
    auto values=reinterpret_cast<threadgroup float *>(valbuf);
    uint first=group.x*8*G+sg*8, kv=group.y, ratio=d[0]/d[1];
    uint total=d[5]*ratio, stride=d[1]*D;
    uint end=d[4]+1+(min(group.x*8*G+8*G,total)-1)/ratio;
    uint r=first+lane/4, col=lane%4;
    uint idx=query_index(r,kv,ratio,d[0])*D;
    float scale=as_type<float>(d[6]);
    k+=kv*D;
    v+=kv*D;
    OnlineTile query[D/8];
    // Pack the query fragment once. Each quad owns one row.
    for (uint b=0;b<D/32;b++) {
        for (uint j=col;j<32;j+=4)
            tmp[lane/4*32+j]=r<total ? online_load(q[idx+j+32*b]) : 0;
        simdgroup_barrier(mem_flags::mem_threadgroup);
        for (uint t=0;t<4;t++) simdgroup_load(query[t+b*4],tmp+t*8,32);
        simdgroup_barrier(mem_flags::mem_threadgroup);
    }
    float acc[D/4]={};
    float hi=-INFINITY, sum=0;
    for (uint base=0;base<end;base+=32) {
        online_stage<D,G>(base,d[3],stride,sg,lane,keybuf,k,valbuf,v);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        OnlineTile scores[4];
        #pragma unroll
        for (uint i=0;i<4;++i) scores[i]=make_filled_simdgroup_matrix<float,8,8>(0);
        for (uint i=0;i<4;++i) {
            for (uint t=0;t<D/8;t++) {
                OnlineTile key;
                simdgroup_load(key,keys+i*8*D+t*64,8,ulong2(0),true);
                simdgroup_multiply_accumulate(scores[i],query[t],key,scores[i]);
            }
        }
        OnlineTile prob[4];
        float factor=online_probabilities(scores,prob,tmp,lane,base,d[4]+r/ratio,d[3],scale,hi,sum);
        if (G==1) {
            simdgroup_barrier(mem_flags::mem_threadgroup);
            online_stage<D,G>(base,d[3],stride,sg,lane,valbuf,v);
            simdgroup_barrier(mem_flags::mem_threadgroup);
        }
        for (uint b=0;b<D/32;b++) {
            for (uint t=b*4;t<b*4+4;t++) {
                OnlineTile block=make_filled_simdgroup_matrix<float,8,8>(0);
                for (uint i=0;i<4;i++) {
                    OnlineTile value;
                    simdgroup_load(value,values+i*8*D+t*64,8);
                    simdgroup_multiply_accumulate(block,prob[i],value,block);
                }
                simdgroup_store(block,tmp+(t%4)*8,32);
            }
            simdgroup_barrier(mem_flags::mem_threadgroup);
            for (uint j=0;j<8;j++)
                acc[j+b*8]=fma(acc[j+b*8],factor,tmp[lane/4*32+j*4+col]);
            simdgroup_barrier(mem_flags::mem_threadgroup);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (r<total)
        for (uint j=0;j<D/4;j++)
            online_store(out+idx+j*4+col,acc[j]/sum,bad);
}

#define STAGED_ONLINE(NAME,T,D,G) \
kernel void NAME(device const T *q [[buffer(0)]], \
                 device const T *k [[buffer(1)]], \
                 device const T *v [[buffer(2)]], \
                 device T *out [[buffer(3)]], \
                 device atomic_uint *bad [[buffer(4)]], \
                 constant uint *d [[buffer(5)]], \
                 uint2 group [[threadgroup_position_in_grid]], \
                 uint lane [[thread_index_in_simdgroup]], \
                 uint sg [[simdgroup_index_in_threadgroup]]) { \
    threadgroup float4 scratch[G*64],tiles[(G==1?8:16)*D]; \
    staged_attention<D,G>(q,k,v,out,bad,d,group,lane,sg,scratch,tiles,tiles+(G==1?0:8*D)); \
}
STAGED_ONLINE(block_shared64,float,64,8)
STAGED_ONLINE(block_shared64_half,float,64,4)
STAGED_ONLINE(block_bf_shared64_half,ushort,64,4)
STAGED_ONLINE(block_bf_shared64,ushort,64,8)
STAGED_ONLINE(block_bf_online32,ushort,32,1)
STAGED_ONLINE(block_bf_online64,ushort,64,1)
STAGED_ONLINE(block_bf_online128,ushort,128,1)
#undef STAGED_ONLINE
#endif
