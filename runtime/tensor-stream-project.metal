// Narrow coefficient projections, including the final single-row mix.
// Each SIMD group reduces one coefficient in contiguous depth strips.
kernel void stream_coefficients(device const float *x [[buffer(0)]],
                                device const float *w [[buffer(1)]],
                                device float *y [[buffer(2)]],
                                constant uint *d [[buffer(3)]],
                                device atomic_uint *bad [[buffer(4)]],
                                uint2 group [[threadgroup_position_in_grid]],
                                uint lane [[thread_index_in_simdgroup]]) {
    float acc=0;
    for (uint i=lane;i<d[2];i+=32)
        acc=fma(x[group.y*d[2]+i],w[i*d[1]+group.x],acc);
    float v=simd_sum(acc);
    if (!lane) y[group.y*d[1]+group.x]=chain_operand(v,bad);
}

// Two rows of fragments share one depth strip of mixing weights.
// The host only selects this path for complete 16 x 24 tiles.
kernel void stream_mix_product(device const float *x [[buffer(0)]],
                               device const float *w [[buffer(1)]],
                               device float *y [[buffer(2)]],
                               constant uint *d [[buffer(3)]],
                               device atomic_uint *bad [[buffer(4)]],
                               uint g [[threadgroup_position_in_grid]],
                               uint lane [[thread_index_in_simdgroup]]) {
    using Tile=simdgroup_float8x8;
    Tile acc[2][3];
    for(uint i=0;i<2;i++) for(uint j=0;j<3;j++)
        acc[i][j]=make_filled_simdgroup_matrix<float,8,8>(0);
    x+=g*16*d[2];
    for(uint k=0;k<d[2];k+=8) {
        Tile a[2];
        for(uint i=0;i<2;i++) simdgroup_load(a[i],x+i*8*d[2]+k,d[2]);
        for(uint j=0;j<3;j++) {
            Tile b;
            simdgroup_load(b,w+k*24+j*8,24);
            for(uint i=0;i<2;i++)
                simdgroup_multiply_accumulate(acc[i][j],a[i],b,acc[i][j]);
        }
    }
    threadgroup float tmp[16*24];
    for(uint i=0;i<2;i++) for(uint j=0;j<3;j++)
        simdgroup_store(acc[i][j],tmp+i*8*24+j*8,24);
    simdgroup_barrier(mem_flags::mem_threadgroup);
    for(uint i=lane;i<16*24;i+=32) y[g*16*24+i]=chain_operand(tmp[i],bad);
}
