inline bool chain_invalid(float value, uint minimum) {
    uint bits=as_type<uint>(value)&0x7fffffffu;
    return ((bits!=0) & (bits<minimum)) | (bits>(172u<<23));
}

// Same eligibility interval as stage(). A rejected chain stays private.
// Substitute zero so later kernels can still run safely in this submission.
inline float chain_operand(float value, device atomic_uint *bad) {
    if (chain_invalid(value,87u<<23)) {
        row_reject(bad);
        return 0;
    }
    return value;
}

// Immutable weights are already checked and padded to ushort4 groups.
// Each thread reuses four adjacent weights across up to four rows. Keep
// the reduction in increasing depth order, including on partial tiles.
kernel void resident_bf16_product(device const float *x [[buffer(0)]],
                                  device const ushort4 *weights [[buffer(1)]],
                                  device float *out [[buffer(2)]],
                                  constant uint *d [[buffer(3)]],
                                  device atomic_uint *bad [[buffer(4)]],
                                  uint2 id [[thread_position_in_grid]]) {
    uint m=d[0], n=d[1], k=d[2], i=id.y*4, j=id.x*4;
    uint stride=d[4] ? 4 : (n+3)/4;
    weights+=d[4] ? id.x/4*k*4+id.x%4 : id.x;
    float4 acc[4]={};
    if (i+4<=m) {
        for (uint t=0;t<k;++t) {
            float4 w=as_type<float4>(uint4(weights[t*stride])<<16);
            for (uint r=0;r<4;++r)
                acc[r]=fma(float4(x[(i+r)*k+t]),w,acc[r]);
        }
    } else {
        for (uint t=0;t<k;++t) {
            float4 w=as_type<float4>(uint4(weights[t*stride])<<16);
            for (uint r=0;i+r<m;++r)
                acc[r]=fma(float4(x[(i+r)*k+t]),w,acc[r]);
        }
    }
    for (uint r=0;r<4 && i+r<m;++r) {
        for (uint h=0;h<4 && j+h<n;++h) {
            float v=acc[r][h];
            out[(i+r)*n+j+h]=d[3] ? chain_operand(v,bad) : v;
        }
    }
}
