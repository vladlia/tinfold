// The route buffer is uint4[rows] followed by one (count, row indices)
// list per expert. A token can select an expert at most once. Each index
// encodes the original token * 2 plus the selected expert slot.
kernel void moe_bucket(device uint4 *routes [[buffer(0)]],
                       constant uint *d [[buffer(1)]],
                       uint expert [[threadgroup_position_in_grid]],
                       uint lane [[thread_index_in_simdgroup]]) {
    uint rows=d[0];
    device uint *list=reinterpret_cast<device uint *>(routes+rows)+expert*(rows+1);
    uint count=0;
    for (uint start=0;start<rows;start+=32) {
        uint row=start+lane;
        uint2 ids=row<rows ? routes[row].xy : uint2(d[3]);
        uint selected=uint(ids.x==expert || ids.y==expert);
        uint offset=simd_prefix_exclusive_sum(selected);
        if (selected) list[1+count+offset]=2*row+uint(ids.y==expert);
        count+=simd_sum(selected);
    }
    if (!lane) list[0]=count;
}

// One SIMD group computes an 8x16 tile, gathering only the active rows
// for this expert. Unused tiles return before any projection weight load.
// Stage a 16-deep slice in local storage to avoid a global gather copy.
template<bool Gate, typename T, bool SharedBank=false>
inline void moe_tile(device const float4 *x, device const T *w,
                     device const T *up, device const uint4 *routes,
                     device float4 *dst, device atomic_uint *bad,
                     constant uint *d, uint3 g, uint lane, threadgroup float4 *tmp) {
    device const uint *list=reinterpret_cast<device const uint *>(routes+d[0])+g.z*(d[0]+1);
    // The optional shared bank entry processes every row after the two
    // routed slots. It has no bucket and reads the original input order.
    bool shared=SharedBank && g.z==d[3];
    uint count=shared ? d[0] : list[0], start=g.y*8;
    if (start>=count) return;
    uint index=start+lane/4;
    uint slot=index>=count ? 0 : shared ? 2*d[0]+index : list[1+index];
    uint depth=Gate ? d[1] : d[2], width=Gate ? d[2] : d[1];
    uint source=Gate ? (shared ? index : slot/2) : slot;
    x+=source*(depth/4)+lane%4;
    uint base=g.z*depth*width+g.x*16, pitch=width;
    if (d[4]) {
        base=(g.x*d[3]+g.z)*depth*16;
        pitch=16;
    }
    using Tile=simdgroup_float8x8;
    Tile acc[2], aux[2];
    for (uint i=0;i<2;i++) {
        acc[i]=make_filled_simdgroup_matrix<float,8,8>(0);
        if (Gate) aux[i]=make_filled_simdgroup_matrix<float,8,8>(0);
    }
    threadgroup float *local=reinterpret_cast<threadgroup float *>(tmp);
    for (uint k=0;k<depth;k+=16) {
        tmp[lane]=x[k/4];
        simdgroup_barrier(mem_flags::mem_threadgroup);
        for (uint j=0;j<16;j+=8) {
            Tile a;
            simdgroup_load(a,local+j,16);
            Tile b[2];
            uint offset=base+(k+j)*pitch;
            projection_strip(b,w+offset,pitch,lane,tmp+32);
            for (uint i=0;i<2;i++)
                simdgroup_multiply_accumulate(acc[i],a,b[i],acc[i]);
            if (Gate) {
                projection_strip(b,up+offset,pitch,lane,tmp+32);
                for (uint i=0;i<2;i++)
                    simdgroup_multiply_accumulate(aux[i],a,b[i],aux[i]);
            }
        }
        simdgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint i=0;i<2;i++) {
        simdgroup_store(acc[i],local+i*8,16);
        if (Gate) simdgroup_store(aux[i],local+128+i*8,16);
    }
    simdgroup_barrier(mem_flags::mem_threadgroup);
    if (index>=count) return;
    float4 result=tmp[lane];
    for (uint i=0;i<4;i++) {
        result[i]=chain_operand(result[i],bad);
        if (Gate) {
            float u=chain_operand(tmp[32+lane][i],bad);
            result[i]=chain_operand(row_swiglu(result[i],u,bad),bad);
        }
    }
    dst[slot*(width/4)+g.x*4+lane%4]=result;
}

#define MOE_BATCH(name, Gate, T) \
kernel void name(device const float4 *x [[buffer(0)]], \
                 device const T *w [[buffer(1)]], \
                 device const T *up [[buffer(2)]], \
                 device const uint4 *routes [[buffer(3)]], \
                 device float4 *dst [[buffer(4)]], \
                 device atomic_uint *bad [[buffer(5)]], \
                 constant uint *d [[buffer(6)]], \
                 uint3 g [[threadgroup_position_in_grid]], \
                 uint lane [[thread_index_in_simdgroup]]) { \
    threadgroup float4 tmp[Gate || sizeof(T)==2 ? 64 : 32]; \
    moe_tile<Gate>(x,w,up,routes,dst,bad,d,g,lane,tmp); \
}
MOE_BATCH(moe_gate_batch,true,float)
MOE_BATCH(moe_down_batch,false,float)
MOE_BATCH(moe_bf_gate_batch,true,ushort)
MOE_BATCH(moe_bf_down_batch,false,ushort)
#undef MOE_BATCH

kernel void moe_combine(device const float4 *pairs [[buffer(0)]],
                        device const uint4 *routes [[buffer(1)]],
                        device float4 *dst [[buffer(2)]],
                        device atomic_uint *bad [[buffer(3)]],
                        constant uint *d [[buffer(4)]],
                        uint i [[thread_position_in_grid]]) {
    uint stride=d[1]/4, row=i/stride;
    float2 weights=as_type<float2>(routes[row].zw);
    uint base=row*stride+i;
    float4 v=pairs[base]*weights.x+pairs[base+stride]*weights.y;
    for (uint j=0;j<4;j++) v[j]=chain_operand(v[j],bad);
    dst[i]=v;
}
