// One SIMD group per token. d = width, streams, epsilon bits, iterations.
// Each mixing coefficient owns a lane, so n*n must fit the SIMD group.
// Mix contains input gates, output gates and a row-major n by n matrix.
kernel void stream_repeat(device const float *x [[buffer(0)]],
                          device float *streams [[buffer(1)]],
                          constant uint *d [[buffer(2)]],
                          uint row [[threadgroup_position_in_grid]],
                          uint lane [[thread_index_in_simdgroup]],
                          uint lanes [[threads_per_simdgroup]]) {
    uint width=d[0], n=d[1];
    for (uint j=lane;j<width;j+=lanes) {
        float v=x[row*width+j];
        for (uint i=0;i<n;i++) streams[(row*n+i)*width+j]=v;
    }
}

inline float stream_sigmoid(float x, device atomic_uint *bad) {
    if (!isfinite(x) || x < -80.0f) {
        row_reject(bad);
        return 0;
    }
    if (x>32.0f) return 1;
    float e=row_exp(-abs(x));
    return normal_quotient(x<0 ? e : 1.0f,1.0f+e);
}

// Every lane visits a line in increasing order, matching streams.tin.
// Inactive lanes shadow the first entry to keep shuffle sources valid.
inline float stream_normalize(float v, uint first, uint stride, uint n, float eps) {
    float sum=0;
    for (uint i=0;i<n;i++) sum+=simd_shuffle(v,ushort(first+i*stride));
    return normal_quotient(v,sum+eps);
}

inline float stream_sinkhorn(float x, uint index, uint n, float eps,
                              uint iterations, device atomic_uint *bad) {
    uint start=index/n*n, col=index%n;
    float peak=simd_shuffle(x,ushort(start));
    for (uint j=1;j<n;j++) peak=max(peak,simd_shuffle(x,ushort(start+j)));
    float z=x-peak;
    if (!isfinite(z) || z < -80.0f) {
        row_reject(bad);
        z=0;
    }
    float v=stream_normalize(row_exp(z),start,1,n,0)+eps;
    for (uint pass=0;pass<iterations;pass++) {
        if (pass) v=stream_normalize(v,start,1,n,eps);
        v=stream_normalize(v,col,n,n,eps);
    }
    return v;
}

template<bool Full>
inline void stream_contract(device const float *streams, device float *mix,
                            device const float *scale, device const float *base,
                            device float *out, constant uint *d, device atomic_uint *bad,
                            uint row, uint lane, uint lanes) {
    uint width=d[0], n=d[1];
    float eps=as_type<float>(d[2]);
    streams+=row*width*n;
    mix+=row*(Full ? n*(n+2) : n);
    float inv=block_rms_scale(streams,n*width,eps,bad,lane,lanes);
    float gate=0;
    if (lane<n) {
        gate=stream_sigmoid(mix[lane]*inv*scale[0]+base[lane],bad)+eps;
        mix[lane]=gate;
        if (Full) {
            uint h=n+lane;
            mix[h]=2.0f*stream_sigmoid(mix[h]*inv*scale[1]+base[h],bad);
        }
    }
    if (Full) {
        uint id=lane<n*n ? lane : 0;
        uint k=2*n+id;
        float x=lane<n*n ? mix[k]*inv*scale[2]+base[k] : 0;
        float value=stream_sinkhorn(simd_shuffle(x,ushort(id)),id,n,eps,d[3],bad);
        if (lane<n*n) mix[k]=value;
    }
    // Shuffle before the feature tail so every source lane is active.
    float weights[8];
    for (uint i=0;i<n;i++) weights[i]=simd_shuffle(gate,ushort(i));
    for (uint j=lane;j<width;j+=lanes) {
        float v=0;
        for (uint i=0;i<n;i++) v+=weights[i]*streams[i*width+j];
        out[row*width+j]=chain_operand(v,bad);
    }
}

#define STREAM_CONTRACT(name, Full) \
kernel void name(device const float *streams [[buffer(0)]], \
                 device float *mix [[buffer(1)]], \
                 device const float *scale [[buffer(2)]], \
                 device const float *base [[buffer(3)]], \
                 device float *out [[buffer(4)]], \
                 constant uint *d [[buffer(5)]], \
                 device atomic_uint *bad [[buffer(6)]], \
                 uint row [[threadgroup_position_in_grid]], \
                 uint lane [[thread_index_in_simdgroup]], \
                 uint lanes [[threads_per_simdgroup]]) { \
    stream_contract<Full>(streams,mix,scale,base,out,d,bad,row,lane,lanes); \
}
STREAM_CONTRACT(stream_reduce,true)
STREAM_CONTRACT(stream_final,false)
#undef STREAM_CONTRACT

// Each lane owns one feature at a time. Load all streams for that
// feature before replacing them, with no cross-lane reads or writes.
kernel void stream_expand(device float *streams [[buffer(0)]],
                          device const float *mix [[buffer(1)]],
                          device const float *result [[buffer(2)]],
                          constant uint *d [[buffer(3)]],
                          device atomic_uint *bad [[buffer(4)]],
                          uint row [[threadgroup_position_in_grid]],
                          uint lane [[thread_index_in_simdgroup]],
                          uint lanes [[threads_per_simdgroup]]) {
    uint width=d[0], n=d[1];
    streams+=row*n*width;
    mix+=row*n*(n+2);
    for (uint j=lane;j<width;j+=lanes) {
        float src[8];
        for (uint i=0;i<n;i++) src[i]=streams[i*width+j];
        float residual=result[row*width+j];
        for (uint h=0;h<n;h++) {
            float v=0;
            for (uint i=0;i<n;i++) v+=mix[(2+h)*n+i]*src[i];
            streams[h*width+j]=chain_operand(v+mix[n+h]*residual,bad);
        }
    }
}

// Project two independent slices into adjacent low-rank feature rows.
// d = rows, group width, rank. Both widths must be multiples of eight.
// One SIMD group per 16 x 16 tile, with grid.z selecting the slice.
#include <metal_simdgroup_matrix>
kernel void stream_group_projection(device const float *x [[buffer(0)]],
                                    device const float *w0 [[buffer(1)]],
                                    device const float *w1 [[buffer(2)]],
                                    device float *out [[buffer(3)]],
                                    constant uint *d [[buffer(4)]],
                                    device atomic_uint *bad [[buffer(5)]],
                                    uint3 g [[threadgroup_position_in_grid]],
                                    uint lane [[thread_index_in_simdgroup]]) {
    uint row=g.y*16, col=g.x*16, depth=d[1], rank=d[2];
    uint rows=min(16u,d[0]-row), cols=min(16u,rank-col);
    uint stride=2*depth;
    x+=row*stride+g.z*depth;
    device const float *weights=(g.z ? w1 : w0)+col;
    threadgroup float scratch[256];
    using Tile=simdgroup_float8x8;
    Tile acc[2][2];
    for (uint i=0;i<2;i++) for (uint j=0;j<2;j++)
        acc[i][j]=make_filled_simdgroup_matrix<float,8,8>(0);
    for (uint k=0;k<depth;k+=8) {
        Tile lhs[2],rhs[2];
        if (rows==16) {
            for (uint i=0;i<2;i++) simdgroup_load(lhs[i],x+i*8*stride+k,stride);
        } else {
            uint r=lane/2;
            auto tmp=reinterpret_cast<threadgroup float4 *>(scratch);
            tmp[lane]=r<rows ? *reinterpret_cast<device const float4 *>(x+r*stride+k+lane%2*4)
                             : float4(0);
            simdgroup_barrier(mem_flags::mem_threadgroup);
            for (uint i=0;i<2;i++) simdgroup_load(lhs[i],scratch+i*64,8);
            simdgroup_barrier(mem_flags::mem_threadgroup);
        }
        simdgroup_load(rhs[0],weights+k*rank,rank);
        if (cols==16) simdgroup_load(rhs[1],weights+k*rank+8,rank);
        for (uint i=0;i<2;i++) {
            simdgroup_multiply_accumulate(acc[i][0],lhs[i],rhs[0],acc[i][0]);
            if (cols==16) simdgroup_multiply_accumulate(acc[i][1],lhs[i],rhs[1],acc[i][1]);
        }
    }
    for (uint i=0;i<2;i++) for (uint j=0;j<2;j++)
        simdgroup_store(acc[i][j],scratch+i*128+j*8,16);
    simdgroup_barrier(mem_flags::mem_threadgroup);
    for (uint i=lane;i<rows*16;i+=32) {
        if (i%16<cols)
            out[(row+i/16)*2*rank+g.z*rank+col+i%16]=chain_operand(scratch[i],bad);
    }
}
