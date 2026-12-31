#include <metal_stdlib>
using namespace metal;

// A thread owns four adjacent columns in four independent rows. Keep
// accumulators live across the full depth and never evaluate padded terms.
kernel void product(device const float *a [[buffer(0)]],
                    device const float *b [[buffer(1)]],
                    device const float *bias [[buffer(2)]],
                    device float *c [[buffer(3)]],
                    constant uint *d [[buffer(4)]],
#ifndef TF_NO_RESIDENT
                    constant uint &rejected [[buffer(5)]],
#endif
                    uint2 id [[thread_position_in_grid]]) {
#ifndef TF_NO_RESIDENT
    if (rejected) return;
#endif
    uint m = d[0], n = d[1], k = d[2], i = id.y * 4, j = id.x * 4;
    float4 x[4] = {};
    if ((n & 3) == 0 && i + 4 <= m) {
        device const float4 *right = reinterpret_cast<device const float4 *>(b);
        for (uint t = 0; t < k; ++t) {
            float4 y = right[(t * n + j) / 4];
            for (uint r = 0; r < 4; ++r)
                x[r] = fma(float4(a[(i+r)*k+t]), y, x[r]);
        }
    } else {
        for (uint t = 0; t < k; ++t) {
            float4 y = 0;
            for (uint h = 0; h < 4 && j+h < n; ++h)
                y[h] = b[t*n+j+h];
            for (uint r = 0; r < 4 && i+r < m; ++r)
                x[r] = fma(float4(a[(i+r)*k+t]), y, x[r]);
        }
    }
    for (uint r = 0; r < 4 && i+r < m; ++r) {
        for (uint h = 0; h < 4 && j+h < n; ++h) {
            float z = x[r][h];
            if (d[3]) z = bias[j+h] + z;
            c[(i+r)*n+j+h] = d[4] && z < 0 ? 0 : z;
        }
    }
}

#ifndef TF_NO_PANELS
// Convert the interchange bits without half arithmetic. In particular the
// E4M3FN subnormal codes must never be flushed during widening.
inline float panel_value(device const uchar* src,uint width,uint k,uint index,
                         uint extent,uint stride,bool lhs,bool bf16, device atomic_uint *bad) {
    if (!width) return reinterpret_cast<device const float*>(src)[lhs?index*stride+k:k*stride+index];
    uint pos=k*((extent+3)/4)*4+index;
    if (width==16 || bf16) {
        float x=bf16 ? as_type<float>(uint(reinterpret_cast<device const ushort*>(src)[pos])<<16)
                         : reinterpret_cast<device const float*>(src)[pos];
        uint bits=as_type<uint>(x)&0x7fffffff;
        if ((bits && bits<(87u<<23)) || bits>(172u<<23))
            atomic_store_explicit(bad,1u,memory_order_relaxed);
        return x;
    }
    uint h;
    if (width==8) h=reinterpret_cast<device const ushort*>(src)[pos];
    else if (width==4) {
        uint b=src[pos];
        if ((b&127)==127) atomic_store_explicit(bad,1u,memory_order_relaxed);
        h=((b&127)<<7)|((b&128)<<8);
    } else {
        uint b=src[pos/2]>>((pos%2)*4);
        h=((b&7)<<9)|((b&8)<<12);
    }
    uint e=(h>>10)&31, frac=h&1023;
    if (e==31) atomic_store_explicit(bad,1u,memory_order_relaxed);
    uint adjust=width==8?0:width==4?8:14;
    float x=e?as_type<float>(((e+112+adjust)<<23)|(frac<<13)):
              float(frac)*as_type<float>((103+adjust)<<23);
    return (h&32768)?-x:x;
}

// A group shares both decoded panels across 32 x 32 outputs.
kernel void panel_product(device const uchar *a [[buffer(0)]],
                          device const uchar *b [[buffer(1)]],
                          device const float *bias [[buffer(2)]],
                          device float *c [[buffer(3)]],
                          constant uint *d [[buffer(4)]],
                          device atomic_uint *bad [[buffer(5)]],
                          uint2 group [[threadgroup_position_in_grid]],
                          uint2 lane [[thread_position_in_threadgroup]]) {
    threadgroup float4 left[64],right[64];
    uint m=d[0],n=d[1],depth=d[2],row=group.y*32,col=group.x*32;
    float4 acc[4]={};
    for(uint start=0;start<depth;start+=d[7]) {
        uint k=start+lane.y;
        float4 x=0,y=0;
        for(uint r=0;r<4 && lane.y<d[7] && k<depth;r++) {
            uint i=row+lane.x*4+r,j=col+lane.x*4+r;
            if(i<m) x[r]=panel_value(a,d[5],k,i,m,depth,true,false,bad);
            if(j<n) y[r]=panel_value(b,d[6],k,j,n,n,false,d[8]!=0,bad);
        }
        left[lane.y*8+lane.x]=x;
        right[lane.y*8+lane.x]=y;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for(uint t=0;t<d[7] && start+t<depth;t++) {
            float4 u=left[t*8+lane.y], v=right[t*8+lane.x];
            for(uint r=0;r<4;r++) acc[r]=fma(float4(u[r]),v,acc[r]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for(uint r=0;r<4;r++) for(uint l=0;l<4;l++) {
        uint i=row+lane.y*4+r,j=col+lane.x*4+l;
        if(i<m && j<n) {
            float z=acc[r][l];
            if(d[3]) z=bias[j]+z;
            c[i*n+j]=d[4] && z<0 ? 0:z;
        }
    }
}

#endif
#ifndef TF_NO_CHAIN
kernel void scale_bias_relu(device const float *x [[buffer(0)]],
                            device const float *b [[buffer(1)]],
                            device float *out [[buffer(2)]],
                            constant float &scale [[buffer(3)]],
                            uint i [[thread_position_in_grid]]) {
    float scaled=x[i]*scale;
    float z=scaled+b[i];
    out[i]=z<0?0:z;
}

#endif
#ifndef TF_NO_RESIDENT
// The next product may read this intermediate only if it meets the same
// conservative FP32 contract as a host operand.
kernel void check_intermediate(device const float *x [[buffer(0)]],
                                device atomic_uint *bad [[buffer(1)]],
                                uint i [[thread_position_in_grid]]) {
    uint bits=as_type<uint>(x[i])&0x7fffffff;
    if ((bits && bits<(87u<<23)) || bits>(172u<<23))
        atomic_store_explicit(bad,1u,memory_order_relaxed);
}
#endif

#ifndef TF_NO_CHAIN
// One thread shares each KV load across up to eight independent query heads.
// Dispatch y indexes the query row, KV head and tile within that group.
struct HeadTile {
    uint row, kv, first, count;
};
inline HeadTile head_tile(uint y, constant uint *d) {
    uint group=d[0]/d[1], tiles=(group+7)/8;
    uint g=(y/tiles)%d[1], offset=(y%tiles)*8;
    return HeadTile{y/tiles/d[1],g,g*group+offset,min(8u,group-offset)};
}
kernel void attention_scores(device const float *q [[buffer(0)]],
                             device const float *keys [[buffer(1)]],
                             device float *scores [[buffer(2)]],
                             constant uint *d [[buffer(3)]],
                             uint2 id [[thread_position_in_grid]]) {
    HeadTile t=head_tile(id.y,d);
    if (id.x>d[4]+t.row) return;
    uint key=(id.x*d[1]+t.kv)*d[2];
    uint first=t.row*d[0]+t.first;
    float acc[8]={};
    for (uint j=0;j<d[2];++j) {
        float k=keys[key+j];
        for (uint i=0;i<t.count;++i)
            acc[i]=fma(q[(d[5]*d[0]+first+i)*d[2]+j],k,acc[i]);
    }
    for (uint i=0;i<t.count;++i) scores[(first+i)*d[3]+id.x]=acc[i];
}

kernel void attention_values(device const float *scores [[buffer(0)]],
                             device const float *values [[buffer(1)]],
                             device float *out [[buffer(2)]],
                             constant uint *d [[buffer(3)]],
                             uint2 id [[thread_position_in_grid]]) {
    HeadTile t=head_tile(id.y,d);
    uint first=t.row*d[0]+t.first;
    float acc[8]={};
    for (uint p=0;p<=d[4]+t.row;++p) {
        float v=values[(p*d[1]+t.kv)*d[2]+id.x];
        for (uint i=0;i<t.count;++i)
            acc[i]=fma(scores[(first+i)*d[3]+p],v,acc[i]);
    }
    for (uint i=0;i<t.count;++i)
        out[(d[5]*d[0]+first+i)*d[2]+id.x]=acc[i];
}
#endif

#if !defined(TF_NO_CHAIN) || (!defined(TF_NO_RESIDENT) && !defined(TF_NO_PANELS))
inline void row_reject(device atomic_uint *bad) {
    atomic_store_explicit(bad,1u,memory_order_relaxed);
}
#endif

#if !defined(TF_NO_RESIDENT) && !defined(TF_NO_PANELS)
#include "tensor-resident-product.metal"
#endif
#ifndef TF_NO_CHAIN
#include "tensor-rows.metal"
#endif

#if !defined(TF_NO_CHAIN) && !defined(TF_NO_RESIDENT) && !defined(TF_NO_PANELS)
#include "tensor-block-norm.metal"
#include "tensor-block-bfloat.metal"
#include "tensor-block-norm-parallel.metal"
#include "tensor-block-attention.metal"
#include "tensor-block-gemv.metal"
#include "tensor-block-head.metal"
#include "tensor-greedy.metal"
#include "tensor-moe-projection.metal"
#include "tensor-moe.metal"
#include "tensor-moe-batch.metal"
#include "tensor-block-vector.metal"
#include "tensor-block-shared-vector.metal"
#include "tensor-block-mma.metal"
#include "tensor-block-ops.metal"
#include "tensor-block-qkv.metal"
#include "tensor-block-coop.metal"
#include "tensor-stream-mix.metal"
#include "tensor-stream-attention.metal"
#include "tensor-stream-experts.metal"
#include "tensor-stream-project.metal"

// The down projection supplies the minimum safe magnitude for a
// nonzero FP32 intermediate, based on the BF16 weight exponent.
kernel void block_swiglu(device const float *gate [[buffer(0)]],
                         device const float *up [[buffer(1)]],
                         device float *out [[buffer(2)]],
                         device atomic_uint *bad [[buffer(3)]],
                         constant uint &minimum [[buffer(4)]],
                         uint i [[thread_position_in_grid]]) {
    out[i]=block_swiglu_value(gate[i],up[i],minimum,bad);
}

kernel void block_add(device const float *x [[buffer(0)]],
                      device const float *update [[buffer(1)]],
                      device float *out [[buffer(2)]],
                      device atomic_uint *bad [[buffer(3)]],
                      uint i [[thread_position_in_grid]]) {
    out[i]=chain_operand(x[i]+update[i],bad);
}
#endif

#ifndef TF_NO_RESIDENT
#include "tensor-delta.metal"
#ifndef TF_NO_PANELS
#include "tensor-hybrid.metal"
#include "tensor-hybrid-attention.metal"
#include "tensor-hybrid-ff.metal"
#include "tensor-hybrid-head.metal"
#endif
#endif

#include "tensor-gemm.metal"
#include "tensor-quant.metal"
#include "tensor-q4.metal"
#include "gguf.metal"
#include "gguf-prefill.metal"
