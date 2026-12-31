// One 8 x 8 threadgroup computes a full 32 x 32 output tile. Each
// thread loads one vector from each operand per eight depth terms.
// Keeping K ordered preserves FP32 FMA rounding across tile boundaries.
inline float4 gemm_widen(float4 x) { return x; }
inline float4 gemm_widen(ushort4 x) { return as_type<float4>(uint4(x)<<16); }

template<typename Right>
inline void gemm_tile(device const float4 *a, device const Right *b,
                      constant uint *d, uint2 group, uint2 lane,
                      threadgroup float4 *left, threadgroup float4 *right,
                      thread float4 *acc, bool panels) {
    uint stride=d[1]/4, depth=d[2]/4;
    uint tid=lane.y*8+lane.x;
    uint row=group.y*32+tid/2, col=group.x*8+lane.x;
    uint pitch=panels ? 4 : stride;
    b+=panels ? col/4*d[2]*4+col%4 : col;
    for (uint k=0;k<depth;k+=2) {
        left[tid]=a[row*depth+k+tid%2];
        right[tid]=gemm_widen(b[(k*4+lane.y)*pitch]);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        #pragma unroll
        for (uint t=0;t<2;++t) {
            float4 w[4];
            for (uint h=0;h<4;++h)
                w[h]=right[(t*4+h)*8+lane.x];
            for (uint r=0;r<4;++r) {
                float4 x=left[(lane.y*4+r)*2+t];
                for (uint h=0;h<4;++h)
                    acc[r]=fma(float4(x[h]),w[h],acc[r]);
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
}

kernel void tiled_product(device const float4 *a [[buffer(0)]],
                          device const float4 *b [[buffer(1)]],
                          device const float *bias [[buffer(2)]],
                          device float *out [[buffer(3)]],
                          constant uint *d [[buffer(4)]],
#ifndef TF_NO_RESIDENT
                          constant uint &rejected [[buffer(5)]],
#endif
                          uint2 group [[threadgroup_position_in_grid]],
                          uint2 lane [[thread_position_in_threadgroup]]) {
#ifndef TF_NO_RESIDENT
    if (rejected) return;
#endif
    threadgroup float4 left[64],right[64];
    float4 acc[4]={};
    gemm_tile(a,b,d,group,lane,left,right,acc,false);
    uint2 base=group*32+lane*4;
    for (uint r=0;r<4;r++) for (uint h=0;h<4;h++) {
        float v=acc[r][h];
        if (d[3]) v=bias[base.x+h]+v;
        out[(base.y+r)*d[1]+base.x+h]=d[4] && v<0 ? 0:v;
    }
}

#if !defined(TF_NO_CHAIN) && !defined(TF_NO_RESIDENT) && !defined(TF_NO_PANELS)
kernel void tiled_bf16_product(device const float4 *x [[buffer(0)]],
                               device const ushort4 *weights [[buffer(1)]],
                               device float *out [[buffer(2)]],
                               constant uint *d [[buffer(3)]],
                               device atomic_uint *bad [[buffer(4)]],
                               uint2 group [[threadgroup_position_in_grid]],
                               uint2 lane [[thread_position_in_threadgroup]]) {
    threadgroup float4 left[64],right[64];
    float4 acc[4]={};
    gemm_tile(x,weights,d,group,lane,left,right,acc,d[4]);
    uint2 base=group*32+lane*4;
    for (uint r=0;r<4;r++) for (uint h=0;h<4;h++) {
        float v=acc[r][h];
        out[(base.y+r)*d[1]+base.x+h]=d[3] ? chain_operand(v,bad):v;
    }
}
#endif
