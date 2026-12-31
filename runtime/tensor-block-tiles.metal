// 32 queries by 32 positions. The whole group skips keys beyond the
// latest causal prefix. Each query publishes only its own visible scores.
kernel void block_score_tile(device const float4 *q [[buffer(0)]],
                             device const float4 *keys [[buffer(1)]],
                             device float *scores [[buffer(2)]],
                             constant uint *d [[buffer(3)]],
                             uint3 g [[threadgroup_position_in_grid]],
                             uint3 lane [[thread_position_in_threadgroup]]) {
    uint ratio=d[0]/d[1], total=d[5]*ratio;
    uint row=g.y*32, col=g.x*32, width=d[2]/4;
    uint visible=d[4]+(min(total,row+32)-1)/ratio+1;
    if (col>=visible) return;

    uint tid=lane.y*8+lane.x, i=row+tid/2, j=col+tid/2;
    uint head=query_index(i,g.z,ratio,d[0]);
    threadgroup float4 left[64], right[64];
    float4 acc[4]={};
    for (uint t=0;t<width;t+=2) {
        left[tid]=i<total ? q[head*width+t+tid%2] : float4(0);
        right[tid]=j<visible ? keys[(j*d[1]+g.z)*width+t+tid%2] : float4(0);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        #pragma unroll
        for (uint x=0;x<2;++x) {
            float4 w[4];
            for (uint l=0;l<4;l++) w[l]=right[(lane.x*4+l)*2+x];
            for (uint r=0;r<4;r++) {
                float4 a=left[(lane.y*4+r)*2+x];
                for (uint l=0;l<4;l++)
                    for (uint k=0;k<4;k++)
                        acc[r][l]=fma(a[k],w[l][k],acc[r][l]);
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint r=0;r<4;r++) {
        uint index=row+lane.y*4+r;
        if (index>=total) break;
        uint dst=query_index(index,g.z,ratio,d[0])*d[3];
        for (uint l=0;l<4;l++) {
            uint pos=col+lane.x*4+l;
            if (pos<=d[4]+index/ratio) scores[dst+pos]=acc[r][l];
        }
    }
}

// 16 queries by 32 features. Only the common causal prefix is a dense
// product. The final loop reads each row's remaining visible entries.
kernel void block_value_tile(device const float *scores [[buffer(0)]],
                             device const float4 *values [[buffer(1)]],
                             device float *out [[buffer(2)]],
                             device atomic_uint *bad [[buffer(3)]],
                             constant uint *d [[buffer(4)]],
                             uint3 g [[threadgroup_position_in_grid]],
                             uint3 lane [[thread_position_in_threadgroup]]) {
    uint ratio=d[0]/d[1], total=d[5]*ratio, first=g.y*16;
    uint common=(d[4]+1+first/ratio)/8*8;
    uint col=g.x*8+lane.x, stride=d[1]*d[2]/4;
    uint id=lane.y*8+lane.x;
    values+=g.z*(d[2]/4);
    threadgroup float4 weights[32], tile[64];
    float4 acc[2]={};
    // Subtracting one maps zero to UINT_MAX. Track the smallest
    // nonzero magnitude to detect the same unsafe partial sums as block_values.
    uint4 least=uint4(0xffffffffu);
    for (uint base=0;base<common;base+=8) {
        if (id<32) {
            uint r=first+id/2;
            uint q=query_index(r,g.z,ratio,d[0]);
            auto src=reinterpret_cast<device const float4 *>(scores);
            weights[id]=r<total ? src[q*(d[3]/4)+base/4+id%2] : float4(0);
        }
        tile[id]=values[(base+lane.y)*stride+col];
        threadgroup_barrier(mem_flags::mem_threadgroup);
        #pragma unroll
        for (uint t=0;t<2;t++) {
            float4 v[4];
            for (uint j=0;j<4;j++) v[j]=tile[(4*t+j)*8+lane.x];
            for (uint i=0;i<2;i++) {
                float4 p=weights[(lane.y*2+i)*2+t];
                for (uint j=0;j<4;j++) {
                    acc[i]=fma(float4(p[j]),v[j],acc[i]);
                    least=min(least,as_type<uint4>(abs(acc[i]))-1u);
                }
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint i=0;i<2;i++) {
        uint r=first+lane.y*2+i;
        if (r>=total) break;
        uint q=query_index(r,g.z,ratio,d[0]);
        for (uint p=common;p<=d[4]+r/ratio;p++) {
            acc[i]=fma(float4(scores[q*d[3]+p]),values[p*stride+col],acc[i]);
            least=min(least,as_type<uint4>(abs(acc[i]))-1u);
        }
        for (uint j=0;j<4;++j)
            out[q*d[2]+col*4+j]=chain_operand(acc[i][j]*0x1p-64f,bad);
    }
    if (any(least<as_type<uint>(0x1p-62f)-1u)) row_reject(bad);
}
