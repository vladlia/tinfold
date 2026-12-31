// One lane per group of four adjacent outputs. A wide projection supplies
// parallelism across columns without changing the ordered FP32 reduction.
kernel void block_head(device const float *x [[buffer(0)]],
                       device const ushort4 *weights [[buffer(1)]],
                       device float4 *out [[buffer(2)]],
                       constant uint *d [[buffer(3)]],
                       uint col [[thread_position_in_grid]]) {
    uint stride=d[1]/4;
    float4 acc=0;
    #pragma unroll 8
    for (uint k=0;k<d[2];k++) {
        float4 w=as_type<float4>(uint4(weights[k*stride+col])<<16);
        acc=fma(float4(x[k]),w,acc);
    }
    out[col]=acc;
}
