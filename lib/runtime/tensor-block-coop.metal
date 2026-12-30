#if __METAL_VERSION__ >= 400 && __has_include(<MetalPerformancePrimitives/MetalPerformancePrimitives.h>)
#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>
// Each SIMD group owns 16 consecutive rows of a single query head.
// The host requires complete 32-key blocks, including the new prefix.
// Keep row reductions, probabilities and outputs in cooperative registers.
// BF16 QK and mixed FP32 × BF16 PV can distribute rows differently.
// Remap scores once through a private 16 × 32 FP32 tile per SIMD group.
// Keep the softmax and PV input in the same layout and full precision.
template<bool Remap, typename Op, typename Q, typename K, typename Scores>
inline void cooperative_scores(thread Op &op, thread Q &query, thread K &key,
                               thread Scores &scores, threadgroup float *scratch) {
    if constexpr (Remap) {
        auto raw=op.template get_destination_cooperative_tensor<K,K,float>();
        op.run(query,key,raw);
        tensor<threadgroup float,dextents<int,2>,tensor_inline> tmp(scratch,dextents<int,2>(32,16));
        raw.store(tmp);
        simdgroup_barrier(mem_flags::mem_threadgroup);
        scores.load(tmp);
        simdgroup_barrier(mem_flags::mem_threadgroup);
    } else {
        op.run(query,key,scores);
    }
}

template<bool Shared, bool Remap, typename In, typename Out, typename Pack>
inline void cooperative_attention(device In *q, device In *k, device In *v,
                                  device Out *out, device atomic_uint *bad,
                                  constant uint *d, uint2 g, uint lane, uint sg,
                                  uint groups, threadgroup Pack *tile,
                                  threadgroup float *scratch) {
    using namespace mpp::tensor_ops;
    constexpr int M=16,N=32,D=64;
    // Compact QK always uses the stored BF16 operands. Only a relaxed
    // product may consume probabilities in the native score layout.
    constexpr bool relaxed=sizeof(In)==4;
    constexpr auto desc=matmul2d_descriptor(M,N,D,false,true,relaxed);
    constexpr auto weighted=matmul2d_descriptor(M,D,N,false,false,!Remap,
        matmul2d_descriptor::mode::multiply_accumulate);
    matmul2d<desc,execution_simdgroup> qk;
    matmul2d<weighted,execution_simdgroup> pv;
    // Launch longest causal query blocks first to avoid a tail straggler wave.
    uint gx=(d[5]/(Shared ? N : M))-1-g.x;
    // In the shared variant two SIMD groups per head cover one full
    // 32-key causal block. Both halves use the same final KV tile.
    uint first=Shared ? gx*N+(sg%2)*M : gx*M;
    uint head=Shared ? g.y*(groups/2)+sg/2 : g.y;
    uint kv=head/(d[0]/d[1]);
    using Shape=dextents<int,2>;
    tensor<device In,Shape,tensor_inline> Q(q,Shape(d[0]*D,d[5]));
    tensor<device In,Shape,tensor_inline> K(k,Shape(d[1]*D,d[3]));
    tensor<device In,Shape,tensor_inline> V(v,Shape(d[1]*D,d[3]));
    constexpr uint vectors=D/4, count=N*vectors;
    auto x=Q.slice(head*D,first);
    auto qr=qk.template get_left_input_cooperative_tensor<In,In,float>();
    qr.load(x);
    using X=decltype(x);
    using F=tensor<device float,Shape,tensor_inline>;
    using ScoreInput=conditional_t<Remap,F,X>;
    auto scores=qk.template get_destination_cooperative_tensor<ScoreInput,X,float>();
    auto peak=qk.template get_row_reduction_destination_cooperative_tensor<ScoreInput,X,float>();
    auto sum=peak, factor=peak, now=peak;
    auto acc=pv.template get_destination_cooperative_tensor<F,X,float>();
    if (!is_iterator_compatible(scores,peak) || !is_iterator_compatible(acc,peak) ||
        !pv.template is_compatible_as_left_input<float,In,float>(scores)) {
        // The layout is implementation-defined. Defined zeroes keep
        // subsequent encoders safe while the submission is rejected.
        for (uint i=lane;i<M*D;i+=32)
            out[((first+i/D)*d[0]+head)*D+i%D]=0;
        row_reject(bad);
        return;
    }
    for (ushort i=0;i<peak.get_capacity();i++) if (peak.is_valid_element(i)) { peak[i]=-INFINITY; sum[i]=0; }
    for (ushort i=0;i<acc.get_capacity();i++) if (acc.is_valid_element(i)) acc[i]=0;
    // For each visible key block, rescale the old output and denominator
    // by the same factor before accumulating P × V and the new row sums.
    uint end=d[4]+(Shared ? (gx+1)*N : first+M);
    float scale=Remap ? as_type<float>(d[6]) : as_type<float>(d[6])*1.4426950408889634f;
    for (uint b=0;b<end;b+=N) {
        if constexpr (Shared) {
            // The SIMD groups cover consecutive query heads of one KV
            // head. All see the same prefix and execute both barriers.
            for (uint i=sg*32+lane;i<count;i+=groups*32) {
                uint src=((b+i/vectors)*d[1]+kv)*vectors+i%vectors;
                tile[i]=reinterpret_cast<device Pack*>(k)[src];
                tile[count+i]=reinterpret_cast<device Pack*>(v)[src];
            }
            threadgroup_barrier(mem_flags::mem_threadgroup);
            tensor<threadgroup In,Shape,tensor_inline> key(
                reinterpret_cast<threadgroup In*>(tile),Shape(D,N));
            cooperative_scores<Remap>(qk,qr,key,scores,scratch);
        } else {
            auto key=K.slice(kv*D,b);
            cooperative_scores<Remap>(qk,qr,key,scores,scratch);
        }
        if (b+N-1<=d[4]+first) {
            for(auto it=scores.begin();it!=scores.end();it++) *it*=scale;
        } else {
            for (ushort i=0;i<scores.get_capacity();i++) {
                if(!scores.is_valid_element(i)) continue;
                auto pos=scores.get_multidimensional_index(i);
                scores[i]=b+pos[0] <= d[4]+first+pos[1] ? scores[i]*scale : -INFINITY;
            }
        }
        reduce_rows(scores,now,reduction_operation::max,-INFINITY);
        for (ushort i=0;i<peak.get_capacity();i++) {
            if (!peak.is_valid_element(i)) continue;
            now[i]=max(now[i],peak[i]);
            factor[i]=Remap ? fast::exp(peak[i]-now[i]) : fast::exp2(peak[i]-now[i]);
            peak[i]=now[i];
        }
        for(auto it=scores.begin();it!=scores.end();it++)
            *it=Remap ? fast::exp(*it-*peak.map_iterator(it)) : fast::exp2(*it-*peak.map_iterator(it));
        reduce_rows(scores,now);
        for (ushort i=0;i<peak.get_capacity();i++) if (peak.is_valid_element(i)) sum[i]=fma(sum[i],factor[i],now[i]);
        for(auto it=acc.begin();it!=acc.end();it++) *it*=*factor.map_iterator(it);
        auto p=pv.template get_left_input_cooperative_tensor<float,In,float>(scores);
        if constexpr (Shared) {
            tensor<threadgroup In,Shape,tensor_inline> value(
                reinterpret_cast<threadgroup In*>(tile+count),Shape(D,N));
            pv.run(p,value,acc);
            threadgroup_barrier(mem_flags::mem_threadgroup);
        } else {
            auto value=V.slice(kv*D,b);
            pv.run(p,value,acc);
        }
    }
    if constexpr (Remap) {
        for(auto it=acc.begin();it!=acc.end();it++) *it/=*sum.map_iterator(it);
    } else {
        for (ushort i=0;i<sum.get_capacity();i++) if (sum.is_valid_element(i)) sum[i]=1.0f/sum[i];
        for(auto it=acc.begin();it!=acc.end();it++) *it*=*sum.map_iterator(it);
    }
    for(ushort i=0;i<acc.get_capacity();i++) {
        if(!acc.is_valid_element(i)) continue;
        auto pos=acc.get_multidimensional_index(i);
        uint at=((first+pos[1])*d[0]+head)*D+pos[0];
        if constexpr (sizeof(Out)==2) out[at]=bf_store(acc[i],bad);
        else out[at]=chain_operand(acc[i],bad);
    }
}

#define COOP_ARGS(In, Out) \
    device In *q [[buffer(0)]], device In *k [[buffer(1)]], \
    device In *v [[buffer(2)]], device Out *out [[buffer(3)]], \
    device atomic_uint *bad [[buffer(4)]], constant uint *d [[buffer(5)]], \
    uint2 g [[threadgroup_position_in_grid]], uint lane [[thread_index_in_simdgroup]]
#define COOP_GROUPS \
    uint sg [[simdgroup_index_in_threadgroup]], uint groups [[simdgroups_per_threadgroup]]

kernel void block_coop64(COOP_ARGS(float,float)) {
    cooperative_attention<false,false,float,float,float4>(q,k,v,out,bad,d,g,lane,0,1,nullptr,nullptr);
}

kernel void block_coop_shared64(COOP_ARGS(float,float), COOP_GROUPS) {
    threadgroup float4 tile[2*32*64/4];
    cooperative_attention<true,false>(q,k,v,out,bad,d,g,lane,sg,groups,tile,nullptr);
}

kernel void block_coop_bf64(COOP_ARGS(bfloat,ushort)) {
    threadgroup float scratch[16*32];
    cooperative_attention<false,true,bfloat,ushort,bfloat4>(q,k,v,out,bad,d,g,lane,0,1,nullptr,scratch);
}

kernel void block_coop_bf_shared64(COOP_ARGS(bfloat,ushort), COOP_GROUPS,
                                   threadgroup float *scratch [[threadgroup(0)]]) {
    threadgroup bfloat4 tile[2*32*64/4];
    cooperative_attention<true,true>(q,k,v,out,bad,d,g,lane,sg,groups,tile,scratch+sg*16*32);
}
kernel void block_coop_bf_relaxed64(COOP_ARGS(bfloat,ushort)) {
    cooperative_attention<false,false,bfloat,ushort,bfloat4>(q,k,v,out,bad,d,g,lane,0,1,nullptr,nullptr);
}

kernel void block_coop_bf_relaxed_shared64(COOP_ARGS(bfloat,ushort), COOP_GROUPS) {
    threadgroup bfloat4 tile[2*32*64/4];
    cooperative_attention<true,false>(q,k,v,out,bad,d,g,lane,sg,groups,tile,nullptr);
}
#undef COOP_GROUPS
#undef COOP_ARGS
#endif
