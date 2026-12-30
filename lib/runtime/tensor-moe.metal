// Each lane owns the ordered dot for one expert. Fit independent
// rows into the remaining lanes when the router is narrow.
inline float router_dot(device const float4 *x, device const float *w,
                        uint depth, uint experts) {
    float score=0;
    #pragma unroll 4
    for (uint i=0;i<depth/4;i++) {
        float4 v=x[i];
        for (uint j=0;j<4;j++) score=fma(v[j],w[(i*4+j)*experts],score);
    }
    return score;
}

template<typename T>
inline T route_max(T v, uint span) {
    for (uint mask=span/2;mask;mask/=2) v=max(v,simd_shuffle_xor(v,mask));
    return v;
}

kernel void moe_route(device const float4 *x [[buffer(0)]],
                      device const float *weights [[buffer(1)]],
                      device uint4 *routes [[buffer(2)]],
                      device atomic_uint *bad [[buffer(3)]],
                      constant uint *d [[buffer(4)]],
                      uint group [[threadgroup_position_in_grid]],
                      uint lane [[thread_index_in_simdgroup]]) {
    uint width=d[1], experts=d[3], span=d[5];
    uint col=lane%span, base=lane-col, row=group*(32/span)+lane/span;
    bool active=row<d[0] && col<experts;
    float score=0;
    if (active) {
        score=router_dot(x+row*(width/4),weights+col,width,experts);
        score=chain_operand(score,bad);
    }
    float peak=route_max(col<experts ? score : -INFINITY,span);
    float delta=score-peak;
    float mass=0;
    if (col<experts) {
        if (delta < -55.0f) row_reject(bad);
        mass=row_exp(max(delta,-55.0f));
    }
    float sum=0;
    for (uint i=0;i<experts;i++) sum+=simd_shuffle(mass,base+i);
    // Maximize the complemented ID on ties to prefer the lower expert.
    float prob=col<experts ? normal_quotient(mass,sum) : -1.0f;
    float p=route_max(prob,span);
    uint first=32-route_max(prob==p ? 32-col : 0u,span);
    float q=route_max(col!=first ? prob : -1.0f,span);
    uint second=32-route_max(col!=first && prob==q ? 32-col : 0u,span);
    if (!col && row<d[0]) {
        uint a=as_type<uint>(normal_quotient(p,p+q)), b=as_type<uint>(normal_quotient(q,p+q));
        routes[row]=first<second ? uint4(first,second,a,b) : uint4(second,first,b,a);
    }
}

// Two adjacent float4 weights share each input fetch. Keep the same
// depth partition and SIMD reduction order for each output.
template<typename T>
inline void moe_gate_rows(device const float *x,
                          device const T *gate,
                          device const T *up,
                          device const uint4 *routes,
                          device float *hidden,
                          device atomic_uint *bad,
                          constant uint *d,
                          uint2 group,
                          uint lane) {
    uint row=group.y/2, expert=routes[row][group.y%2];
    uint depth=d[1], stride=d[2]/4, col=group.x*2;
    uint pitch=d[4] ? 4 : stride;
    uint offset=d[4] ? (col/4*d[3]+expert)*depth*4+col%4 : expert*depth*stride+col;
    float4 a[2]={},b[2]={};
    for (uint k=lane;k<depth;k+=32) {
        float4 value=x[row*depth+k];
        uint base=offset+k*pitch;
        for (uint i=0;i<2;i++) {
            a[i]=fma(value,projection_load(gate[base+i]),a[i]);
            b[i]=fma(value,projection_load(up[base+i]),b[i]);
        }
    }
    for (uint i=0;i<2;i++) {
        a[i]=simd_sum(a[i]);
        b[i]=simd_sum(b[i]);
    }
    if (lane<8) {
        float v=chain_operand(a[lane/4][lane%4],bad);
        float u=chain_operand(b[lane/4][lane%4],bad);
        hidden[(group.y*stride+col)*4+lane]=chain_operand(row_swiglu(v,u,bad),bad);
    }
}

#define MOE_GATE(name, T) \
kernel void name(device const float *x [[buffer(0)]], \
                 device const T *gate [[buffer(1)]], \
                 device const T *up [[buffer(2)]], \
                 device const uint4 *routes [[buffer(3)]], \
                 device float *hidden [[buffer(4)]], \
                 device atomic_uint *bad [[buffer(5)]], \
                 constant uint *d [[buffer(6)]], \
                 uint2 group [[threadgroup_position_in_grid]], \
                 uint lane [[thread_index_in_simdgroup]]) { \
    moe_gate_rows(x,gate,up,routes,hidden,bad,d,group,lane); \
}
MOE_GATE(moe_gate,float4)
MOE_GATE(moe_bf_gate,ushort4)
#undef MOE_GATE

// Keep both reductions separate until weighting. No unweighted output
// matrix or scatter pass is required, including for batched prompts.
template<typename T>
inline void moe_down_rows(device const float *hidden,
                          device const T *down,
                          device const T *second,
                          device const uint4 *routes,
                          device float *state,
                          device atomic_uint *bad,
                          constant uint *d,
                          uint2 group,
                          uint lane) {
    uint4 route=routes[group.y];
    uint depth=d[2], stride=d[1]/4, col=group.x*2;
    uint pitch=d[4] ? 4 : stride;
    uint offset=d[4] ? col/4*d[3]*depth*4+col%4 : col;
    down+=route.x*depth*pitch+offset;
    second+=route.y*depth*pitch+offset;
    float4 a[2]={},b[2]={};
    for (uint k=lane;k<depth;k+=32) {
        uint base=group.y*2*depth+k;
        float4 x=hidden[base], y=hidden[base+depth];
        for (uint i=0;i<2;i++) {
            a[i]=fma(x,projection_load(down[k*pitch+i]),a[i]);
            b[i]=fma(y,projection_load(second[k*pitch+i]),b[i]);
        }
    }
    for (uint i=0;i<2;i++) {
        a[i]=simd_sum(a[i]);
        b[i]=simd_sum(b[i]);
    }
    // This group owns its eight residual elements. Preserve the check
    // on the weighted update before adding it to the residual in place.
    if (lane<8) {
        float v=chain_operand(a[lane/4][lane%4],bad);
        float u=chain_operand(b[lane/4][lane%4],bad);
        float update=chain_operand(v*as_type<float>(route.z)+u*as_type<float>(route.w),bad);
        uint i=(group.y*stride+col)*4+lane;
        state[i]=chain_operand(state[i]+update,bad);
    }
}

#define MOE_DOWN(name, T) \
kernel void name(device const float *hidden [[buffer(0)]], \
                 device const T *down [[buffer(1)]], \
                 device const T *second [[buffer(2)]], \
                 device const uint4 *routes [[buffer(3)]], \
                 device float *state [[buffer(4)]], \
                 device atomic_uint *bad [[buffer(5)]], \
                 constant uint *d [[buffer(6)]], \
                 uint2 group [[threadgroup_position_in_grid]], \
                 uint lane [[thread_index_in_simdgroup]]) { \
    moe_down_rows(hidden,down,second,routes,state,bad,d,group,lane); \
}
MOE_DOWN(moe_down,float4)
MOE_DOWN(moe_bf_down,ushort4)
#undef MOE_DOWN
