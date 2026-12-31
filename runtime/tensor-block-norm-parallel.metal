// One row shared by four SIMD groups. The ordered mean remains the
// fallback when the integer interval spans a rounding boundary.
template<bool Add>
inline void block_norm_rows(device const float *x, device const float *gain, device float *out,
                            constant uint *d, device atomic_uint *bad, uint tid, uint lane, uint sg,
                            device const float *update, device float *state,
                            threadgroup uint *peaks, threadgroup uint4 *totals, threadgroup float &scale) {
    uint n=d[1], peak=0;
    float values[8];
    for (uint i=0;i<8;i++) {
        uint j=tid+128*i;
        float value=0;
        if (j<n) {
            value=x[j];
            if (Add) value+=update[j];
            value=chain_operand(value,bad);
            if (Add) state[j]=value;
        }
        values[i]=value;
        peak=max(peak,(as_type<uint>(values[i])>>23)&255u);
    }
    peak=simd_max(peak);
    if (!lane) peaks[sg]=peak;
    // The ordered fallback reads the complete row, including other groups.
    threadgroup_barrier(Add ? mem_flags::mem_threadgroup | mem_flags::mem_device
                            : mem_flags::mem_threadgroup);
    peak=max(max(peaks[0],peaks[1]),max(peaks[2],peaks[3]));
    ulong total=0;
    for (uint i=0;i<8;i++) {
        uint bits=as_type<uint>(values[i])&0x7fffffffu;
        ulong m=(bits&0x7fffffu)|0x800000u;
        total+=(m*m)>>min(2*(peak-(bits>>23)),48u);
    }
    uint4 parts=simd_sum(uint4(as_type<ushort4>(total)));
    if (!lane) totals[sg]=parts;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (!tid) {
        parts=totals[0]+totals[1]+totals[2]+totals[3];
        total=ulong(parts.x)+(ulong(parts.y)<<16)+(ulong(parts.z)<<32)+(ulong(parts.w)<<48);
        float mean=peak ? certified_mean(total,n,2*(int(peak)-127)) : 0;
        if (peak && !mean) mean=ordered_mean(Add ? state : x,n,bad);
        scale=checked_scale(mean,as_type<float>(d[2]),bad);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint i=0;i<8;i++) {
        uint j=tid+128*i;
        if (j>=n) break;
        float v=values[i]*scale*chain_operand(gain[j],bad);
        if (d[0]) reinterpret_cast<device ushort *>(out)[j]=bf_store(v,bad);
        else out[j]=chain_operand(v,bad);
    }
}

kernel void block_norm_parallel(device const float *x [[buffer(0)]],
                                device const float *gain [[buffer(1)]],
                                device float *out [[buffer(2)]],
                                constant uint *d [[buffer(3)]],
                                device atomic_uint *bad [[buffer(4)]],
                                uint tid [[thread_index_in_threadgroup]],
                                uint lane [[thread_index_in_simdgroup]],
                                uint sg [[simdgroup_index_in_threadgroup]],
                                uint row [[threadgroup_position_in_grid]]) {
    threadgroup uint peaks[4];
    threadgroup uint4 totals[4];
    threadgroup float scale;
    uint offset=row*d[1];
    block_norm_rows<false>(x+offset,gain,out+offset,d,bad,tid,lane,sg,
                           nullptr,nullptr,peaks,totals,scale);
}

kernel void block_add_norm(device const float *x [[buffer(0)]],
                           device const float *gain [[buffer(1)]],
                           device float *out [[buffer(2)]],
                           constant uint *d [[buffer(3)]],
                           device atomic_uint *bad [[buffer(4)]],
                           device const float *update [[buffer(5)]],
                           device float *state [[buffer(6)]],
                           uint tid [[thread_index_in_threadgroup]],
                           uint lane [[thread_index_in_simdgroup]],
                           uint sg [[simdgroup_index_in_threadgroup]],
                           uint row [[threadgroup_position_in_grid]]) {
    threadgroup uint peaks[4];
    threadgroup uint4 totals[4];
    threadgroup float scale;
    uint offset=row*d[1];
    block_norm_rows<true>(x+offset,gain,out+offset,d,bad,tid,lane,sg,
                          update+offset,state+offset,peaks,totals,scale);
}
