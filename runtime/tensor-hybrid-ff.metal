// One threadgroup of four SIMD groups processes a normalized row.
// Plain depth-major BF16 weights, d = width (4..32), hidden, both
// multiples of four. Keep each group of four hidden values in registers.
kernel void hybrid_ff(device const float *x [[buffer(0)]],
                      device const ushort4 *gate [[buffer(1)]],
                      device const ushort4 *up [[buffer(2)]],
                      device const ushort4 *down [[buffer(3)]],
                      device float4 *out [[buffer(4)]],
                      constant uint *d [[buffer(5)]],
                      device atomic_uint *bad [[buffer(6)]],
                      uint tid [[thread_index_in_threadgroup]],
                      uint lane [[thread_index_in_simdgroup]],
                      uint group [[simdgroup_index_in_threadgroup]]) {
    uint cols=d[0]/4, groups=d[1]/4;
    float4 sums[8]={};
    for (uint j=tid;j<groups;j+=128) {
        float4 a=0,b=0;
        #pragma unroll 4
        for (uint k=0;k<d[0];k++) {
            uint at=k*groups+j;
            float4 g=as_type<float4>(uint4(gate[at])<<16);
            float4 u=as_type<float4>(uint4(up[at])<<16);
            a=fma(float4(x[k]),g,a);
            b=fma(float4(x[k]),u,b);
        }
        float4 v=delta_silu(a)*b;
        if (!all(isfinite(v))) delta_reject(bad);
        #pragma unroll
        for (uint col=0;col<8;col++) {
            if (col>=cols) continue;
            #pragma unroll
            for (uint i=0;i<4;i++) {
                uint at=(j*4+i)*cols+col;
                float4 w=as_type<float4>(uint4(down[at])<<16);
                sums[col]=fma(float4(v[i]),w,sums[col]);
            }
        }
    }

    // Each SIMD group contributes one partial row. Publish only the
    // final FP32 sums, leaving inactive columns untouched.
    threadgroup float4 partial[4][8];
    #pragma unroll
    for (uint col=0;col<8;col++) {
        if (col>=cols) continue;
        float4 sum=simd_sum(sums[col]);
        if (lane==0) partial[group][col]=sum;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (tid<cols) {
        float4 value=(partial[0][tid]+partial[1][tid])+
                     (partial[2][tid]+partial[3][tid]);
        if (!all(isfinite(value))) delta_reject(bad);
        out[tid]=value;
    }
}
