// d = rows, width, hidden, routed expert count, panel layout (0), scale bits.
// The final weight bank entry is shared. Only the preceding entries compete
// for two slots in the same route table and bucket lists as moe_bucket.
inline float stream_mass(float x, device atomic_uint *bad) {
    // log1p(exp(-abs(x))) with the rounding error of 1+e restored.
    // Metal has no FP64. Keep the small tail even when 1+e rounds to 1.
    if (x < -80.0f) { row_reject(bad); return 0; }
    float e=x>32.0f ? 0.0f : row_exp(-abs(x));
    float y=1.0f+e;
    float tail=precise::log(y)+(e-(y-1.0f))/y;
    return row_root(max(x,0.0f)+tail);
}

kernel void stream_route(device const float4 *x [[buffer(0)]],
                         device const float *router [[buffer(1)]],
                         device const float *bias [[buffer(2)]],
                         device uint4 *routes [[buffer(3)]],
                         device atomic_uint *bad [[buffer(4)]],
                         constant uint *d [[buffer(5)]],
                         uint row [[thread_position_in_grid]]) {
    if (row>=d[0]) return;
    uint first=0, second=0;
    float a=0, b=0;
    for (uint i=0;i<d[3];++i) {
        float v=router_dot(x+row*(d[1]/4),router+i,d[1],d[3]);
        float score=stream_mass(chain_operand(v,bad),bad);
        // Strict comparison breaks ties by lower ID. Bias affects selection only.
        if (!i || score+bias[i]>a+bias[first]) {
            second=first; b=a;
            first=i; a=score;
        } else if (i==1 || score+bias[i]>b+bias[second]) {
            second=i; b=score;
        }
    }
    float sum=a+b+1e-20f, scale=as_type<float>(d[5]);
    uint wa=as_type<uint>(row_div(a,sum)*scale);
    uint wb=as_type<uint>(row_div(b,sum)*scale);
    routes[row]=first<second ? uint4(first,second,wa,wb) : uint4(second,first,wb,wa);
}

#define STREAM_PROJECT(name, Gate) \
kernel void name(device const float4 *x [[buffer(0)]], \
                 device const float *w [[buffer(1)]], \
                 device const float *up [[buffer(2)]], \
                 device const uint4 *routes [[buffer(3)]], \
                 device float4 *out [[buffer(4)]], \
                 device atomic_uint *bad [[buffer(5)]], \
                 constant uint *d [[buffer(6)]], \
                 uint3 group [[threadgroup_position_in_grid]], \
                 uint lane [[thread_index_in_simdgroup]]) { \
    threadgroup float4 tmp[64]; \
    moe_tile<Gate,float,true>(x,w,up,routes,out,bad,d,group,lane,tmp); \
}
STREAM_PROJECT(stream_gate,true)
STREAM_PROJECT(stream_down,false)
#undef STREAM_PROJECT

kernel void stream_combine(device const float4 *products [[buffer(0)]],
                           device const uint4 *routes [[buffer(1)]],
                           device float4 *out [[buffer(2)]],
                           device atomic_uint *bad [[buffer(3)]],
                           constant uint *d [[buffer(4)]],
                           uint i [[thread_position_in_grid]]) {
    uint stride=d[1]/4, row=i/stride;
    if (row>=d[0]) return;
    float2 weights=as_type<float2>(routes[row].zw);
    uint base=row*stride+i;
    float4 v=products[base]*weights.x+products[base+stride]*weights.y;
    v+=products[2*d[0]*stride+i];
    for (uint j=0;j<4;j++) v[j]=chain_operand(v[j],bad);
    out[i]=v;
}
