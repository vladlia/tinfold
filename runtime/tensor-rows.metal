#pragma clang fp contract(off)
// Metal division and sqrt may differ by an ulp. Round positive normal
// magnitudes with integer significands. Callers guard the exponent range.
inline float row_div(float a, float b) {
    if (a==0.0f) return a;
    uint x=as_type<uint>(abs(a)), y=as_type<uint>(b);
    int e=int(x>>23)-int(y>>23)+127;
    x=(x&0x7fffffu)|0x800000u;
    y=(y&0x7fffffu)|0x800000u;
    if (x<y) { x<<=1; --e; }
    ulong n=ulong(x)<<23;
    uint q=uint(n/y);
    uint twice=uint(n-ulong(q)*y)*2;
    q+=uint(twice>y || (twice==y && (q&1u)));
    return as_type<float>((as_type<uint>(a)&0x80000000u)|((uint(e-1)<<23)+q));
}

// Inputs and quotient are positive and normal. Estimate a 24-bit
// quotient, then certify rounding using the exact
// integer remainder. Fall back if the estimate is more than one step off.
inline float normal_quotient(float a, float b) {
    uint x=as_type<uint>(a), y=as_type<uint>(b);
    int e=int(x>>23)-int(y>>23)+127;
    x=(x&0x7fffffu)|0x800000u;
    y=(y&0x7fffffu)|0x800000u;
    if(x<y) { x<<=1; --e; }
    ulong n=ulong(x)<<23;
    uint q=uint(rint(float(x)*0x1p23f/float(y)));
    long rem=long(n)-long(q)*long(y);
    if(rem<0) { --q; rem+=y; }
    if(rem>=y) { ++q; rem-=y; }
    if(rem<0 || rem>=y) return row_div(a,b);
    uint twice=uint(rem)*2;
    q+=uint(twice>y || (twice==y && (q&1u)));
    return as_type<float>((uint(e-1)<<23)+q);
}

inline float row_root(float x) {
    uint bits=as_type<uint>(x);
    int exponent=int(bits>>23)-127;
    ulong m=ulong((bits&0x7fffffu)|0x800000u)<<(23+(exponent&1));
    uint q=0;
    for(uint bit=1u<<23;bit;bit>>=1) {
        uint trial=q|bit;
        if (ulong(trial)*trial<=m) q=trial;
    }
    q+=uint(m-ulong(q)*q>q);
    return as_type<float>((uint((exponent>>1)+126)<<23)+q);
}

// Same ordered polynomial as std/tensor/normalize.exp. For x below -32
// the result is only used in 1+exp(x) for a positive SiLU input.
inline float row_exp_scaled(float x, int shift) {
    int k=int(fma(x,1.4426950408889634f,x<0 ? -0.5f : 0.5f));
    float hi=fma(float(k),-0.6931471824645996f,x);
    float r=fma(float(k),0.000000001904654323148236f,hi);
    float v=fma(r,0.0001984126984126984f,0.001388888888888889f);
    v=fma(r,v,0.008333333333333333f);
    v=fma(r,v,0.041666666666666664f);
    v=fma(r,v,0.16666666666666666f);
    v=fma(r,v,0.5f);
    v=fma(r,v,1.0f);
    v=fma(r,v,1.0f);
    return v*as_type<float>(uint(k+127+shift)<<23);
}
inline float row_exp(float x) {
    return row_exp_scaled(x,0);
}
inline void row_softmax(device const float *x, device float *out, uint n,
                        float scale, device atomic_uint *bad) {
    float hi=x[0]*scale;
    for(uint j=1;j<n;j++) hi=max(hi,x[j]*scale);
    float sum=0;
    for(uint j=0;j<n;j++) {
        float z=x[j]*scale-hi;
        if (!isfinite(z) || z < -55.0f) { row_reject(bad); return; }
        float v=row_exp(z);
        out[j]=v;
        sum+=v;
    }
    for(uint j=0;j<n;j++) {
        float v=row_div(out[j],sum);
        out[j]=v;
    }
}

inline float row_swiglu(float v, float up, device atomic_uint *bad) {
    if (v < -55.0f) { row_reject(bad); return 0; }
    float e=v>32.0f ? 0.0f : row_exp(-abs(v));
    float z=v<0?v*e:v;
    // Preserve signed zero. Restore the sign after rounding the magnitude.
    float gate=z==0 ? z : copysign(normal_quotient(abs(z),1.0f+e),z);
    return gate*up;
}

// 276..279 match std/tensor/batch.
kernel void decoder_rows(device const float *x [[buffer(0)]],
                         device const float *b [[buffer(1)]],
                         device const float *c [[buffer(2)]],
                         device float *out [[buffer(3)]],
                         device atomic_uint *bad [[buffer(4)]],
                         constant uint *d [[buffer(5)]],
                         uint i [[thread_position_in_grid]]) {
    uint op=d[0], n=d[1];
    if (op==276) {
        float sum=0;
        for(uint j=0;j<n;j++) sum=fma(x[i*n+j],x[i*n+j],sum);
        float scale=row_div(1.0f,row_root(row_div(sum,float(n))+as_type<float>(d[4])));
        for(uint j=0;j<n;j++) {
            float a=x[i*n+j]*scale;
            if (a!=0 && abs(a)<0x1p-86f) row_reject(bad);
            out[i*n+j]=a*b[j];
        }
    } else if (op==277) {
        row_softmax(x+i*n,out+i*n,n,1.0f,bad);
    } else if (op==279) {
        uint j=i%n, start=d[2], width=d[3];
        if (j<start || j>=start+2*width) { out[i]=x[i]; return; }
        bool right=j>=start+width;
        uint index=(d[5]+i/n)*width+j-start-(right?width:0);
        float u=x[i]*b[index], v=x[right?i-width:i+width]*c[index];
        out[i]=right?u+v:u-v;
    } else {
        out[i]=row_swiglu(x[i],b[i],bad);
    }
}

#ifndef TF_NO_RESIDENT
kernel void publish_rows(device const float *src [[buffer(0)]],
                         device float *dst [[buffer(1)]],
                         device const uint *bad [[buffer(2)]],
                         uint i [[thread_position_in_grid]]) {
    if (!bad[0]) dst[i]=src[i];
}
#endif
#ifndef TF_NO_RESIDENT
kernel void attention_normalize(device float *scores [[buffer(0)]],
                                device atomic_uint *bad [[buffer(1)]],
                                constant uint *d [[buffer(2)]],
                                uint i [[threadgroup_position_in_grid]],
                                uint lane [[thread_index_in_threadgroup]]) {
    device float *row=scores+i*d[0];
    uint n=d[1]+i/d[2];
    float scale=as_type<float>(d[3]);
    threadgroup float partial[128];
    float hi=-INFINITY;
    for(uint j=lane;j<n;j+=128) hi=max(hi,row[j]*scale);
    partial[lane]=hi;
    for(uint step=64;step;step>>=1) {
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if(lane<step) partial[lane]=max(partial[lane],partial[lane+step]);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    hi=partial[0];
    for(uint j=lane;j<n;j+=128) {
        float z=fma(row[j],scale,0.0f)-hi;
        if (!isfinite(z) || z < -55.0f) { row_reject(bad); z=0; }
        row[j]=row_exp(z);
    }
    threadgroup_barrier(mem_flags::mem_device|mem_flags::mem_threadgroup);
    if (!lane) {
        float sum=0;
        for(uint j=0;j<n;j++) sum+=row[j];
        partial[0]=sum;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for(uint j=lane;j<n;j+=128) {
        float v=row_div(row[j],partial[0]);
        if (v<0x1p-40f) row_reject(bad);
        row[j]=v;
    }
}
#endif

#ifndef TF_NO_RESIDENT
// A decode row has few output columns. Split heads across threads so a
// long ordered reduction can use several independent groups of lanes.
kernel void resident_values(device const float *scores [[buffer(0)]],
                            device const float *values [[buffer(1)]],
                            device float *out [[buffer(2)]],
                            constant uint *d [[buffer(3)]],
                            uint2 id [[thread_position_in_grid]]) {
    uint row=id.y/d[0], head=id.y%d[0], group=head/(d[0]/d[1]);
    uint start=group*d[2]+id.x, stride=d[1]*d[2];
    float acc=0;
    for (uint p=0;p<=d[4]+row;++p)
        acc=fma(scores[id.y*d[3]+p],values[p*stride+start],acc);
    out[(d[5]*d[0]+id.y)*d[2]+id.x]=acc;
}
#endif

#if !defined(TF_NO_RESIDENT) && !defined(TF_NO_PANELS)
kernel void resident_bf16_swiglu(device const float *gate [[buffer(0)]],
                                 device const float *up [[buffer(1)]],
                                 device float *out [[buffer(2)]],
                                 device atomic_uint *bad [[buffer(3)]],
                                 uint i [[thread_position_in_grid]]) {
    out[i]=chain_operand(row_swiglu(gate[i],up[i],bad),bad);
}
#endif
