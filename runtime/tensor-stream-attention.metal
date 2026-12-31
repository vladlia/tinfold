// One SIMD group per head. Normalize the entire head before rotating its
// split-half suffix. Inverse rotation consumes attention output as-is.
// d = [heads, width, rotary pairs, epsilon bits, inverse, learned gain].
kernel void stream_rotate(device const float *src [[buffer(0)]],
                          device const float *cosine [[buffer(1)]],
                          device const float *sine [[buffer(2)]],
                          device float *dst [[buffer(3)]],
                          device atomic_uint *bad [[buffer(4)]],
                          constant uint *d [[buffer(5)]],
                          device const float *gain [[buffer(6)]],
                          uint2 group [[threadgroup_position_in_grid]],
                          uint lane [[thread_index_in_simdgroup]],
                          uint lanes [[threads_per_simdgroup]]) {
    uint width=d[1], pairs=d[2], prefix=width-2*pairs;
    uint base=(group.y*d[0]+group.x)*width;
    src+=base;
    dst+=base;
    bool inverse=d[4]!=0;
    float scale=inverse ? 1.0f :
        block_rms_scale(src,width,as_type<float>(d[3]),bad,lane,lanes);
    for (uint j=lane;j<prefix;j+=lanes) {
        float x=src[j]*scale;
        if (d[5]) x*=gain[j];
        dst[j]=chain_operand(x,bad);
    }
    for (uint j=lane;j<pairs;j+=lanes) {
        uint t=group.y*pairs+j, left=prefix+j, right=left+pairs;
        float a=src[left]*scale, b=src[right]*scale;
        if (d[5]) {
            a*=gain[left];
            b*=gain[right];
        }
        float c=cosine[t], s=inverse ? -sine[t] : sine[t];
        dst[left]=chain_operand(a*c+b*s,bad);
        dst[right]=chain_operand(b*c-a*s,bad);
    }
}

// Reuse the online causal mask and softmax with a single rotated KV cache.
// The host checks that the visible span contains at least one 8-row tile.
kernel void stream_attention96(device const float *q [[buffer(0)]],
                               device const float *kv [[buffer(1)]],
                               device float *out [[buffer(2)]],
                               device atomic_uint *bad [[buffer(3)]],
                               constant uint *d [[buffer(4)]],
                               uint2 group [[threadgroup_position_in_grid]],
                               uint lane [[thread_index_in_simdgroup]]) {
    threadgroup float4 scratch[2*96];
    online_attention<96>(q,kv,kv,out,bad,d,group,lane,
                         reinterpret_cast<threadgroup float *>(scratch));
}
