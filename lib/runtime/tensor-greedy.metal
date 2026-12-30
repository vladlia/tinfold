// Order stored FP32 logits by bits, including subnormals. Equal signed
// zeros tie, and every number precedes NaN as in std/tensor/select.
inline uint greedy_key(uint bits) {
    uint magnitude=bits&0x7fffffffu;
    if (magnitude>0x7f800000u) return 0;
    if (!magnitude) return 0x80000000u;
    return bits&0x80000000u ? ~bits : bits^0x80000000u;
}

inline uint2 greedy_max(uint key, uint id) {
    uint peak=simd_max(key);
    return uint2(peak,simd_min(key==peak ? id : ~0u));
}

inline float4 greedy_weight(ushort4 w) {
    return as_type<float4>(uint4(w)<<16);
}

inline float4 greedy_weight(float4 w) {
    return w;
}

// As in block_head and moe_head the vocabulary is divisible by four.
// Each SIMD group projects up to 128 columns, preserving increasing-k
// FMA order. Inactive lanes participate with an ID that loses all ties.
template<typename T>
inline uint2 greedy_projection(device const float *x, device const T *weights,
                               constant uint *d, uint col) {
    uint stride=d[1]/4;
    uint key=0, id=~0u;
    if (col<stride) {
        float4 acc=0;
        #pragma unroll 8
        for (uint k=0;k<d[2];k++)
            acc=fma(float4(x[k]),greedy_weight(weights[k*stride+col]),acc);
        uint4 bits=as_type<uint4>(acc);
        key=greedy_key(bits.x);
        id=4*col;
        #pragma unroll
        for (uint j=1;j<4;j++) {
            uint candidate=greedy_key(bits[j]);
            if (candidate>key) {
                key=candidate;
                id=4*col+j;
            }
        }
    }
    return greedy_max(key,id);
}

kernel void block_head_greedy(device const float *x [[buffer(0)]],
                              device const ushort4 *weights [[buffer(1)]],
                              device uint2 *out [[buffer(2)]],
                              constant uint *d [[buffer(3)]],
                              uint col [[thread_position_in_grid]]) {
    uint2 pair=greedy_projection(x,weights,d,col);
    if (col%32==0) out[col/32]=pair;
}

kernel void moe_head_greedy(device const float *x [[buffer(0)]],
                            device const float4 *weights [[buffer(1)]],
                            device uint2 *out [[buffer(2)]],
                            constant uint *d [[buffer(3)]],
                            uint col [[thread_position_in_grid]]) {
    uint2 pair=greedy_projection(x,weights,d,col);
    if (col%32==0) out[col/32]=pair;
}

inline void greedy_finish(uint key, uint id, uint lane, uint group,
                          threadgroup uint2 *partial, device float *out) {
    uint2 best=greedy_max(key,id);
    if (!lane) partial[group]=best;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (!group) {
        uint2 v=lane<8 ? partial[lane] : uint2(0,~0u);
        uint2 winner=greedy_max(v.x,v.y);
        if (!lane) *out=float(winner.y);
    }
}

// A single group visits the vocabulary in increasing stripes. Keep the
// first local maximum, then select the lowest ID across equal maxima.
kernel void block_greedy(device const uint *logits [[buffer(0)]],
                         device float *out [[buffer(1)]],
                         constant uint &size [[buffer(2)]],
                         uint tid [[thread_index_in_threadgroup]],
                         uint lane [[thread_index_in_simdgroup]],
                         uint group [[simdgroup_index_in_threadgroup]]) {
    threadgroup uint2 partial[8];
    uint key=0, id=~0u;
    for (uint j=tid;j<size;j+=256) {
        uint candidate=greedy_key(logits[j]);
        if (candidate>key || id==~0u) {
            id=j;
            key=candidate;
        }
    }
    greedy_finish(key,id,lane,group,partial,out);
}

// The fused head emits one pair per SIMD group in vocabulary order.
kernel void block_greedy_merge(device const uint2 *pairs [[buffer(0)]],
                               device float *out [[buffer(1)]],
                               constant uint &size [[buffer(2)]],
                               uint tid [[thread_index_in_threadgroup]],
                               uint lane [[thread_index_in_simdgroup]],
                               uint group [[simdgroup_index_in_threadgroup]]) {
    threadgroup uint2 partial[8];
    uint2 best=uint2(0,~0u);
    for (uint j=tid;j<size;j+=256) {
        uint2 v=pairs[j];
        if (v.x>best.x || (v.x==best.x && v.y<best.y)) best=v;
    }
    greedy_finish(best.x,best.y,lane,group,partial,out);
}

// A preceding greedy merge produces an exact FP32 ID. Validate before
// indexing even when the producer has already rejected this submission.
inline uint gather_id(float token, uint vocab, device atomic_uint *bad) {
    if (token>=0 && token<float(vocab)) {
        uint id=uint(token);
        if (as_type<uint>(float(id))==as_type<uint>(token)) return id;
    }
    row_reject(bad);
    return vocab;
}

// The tied projection stores tokens as adjacent columns. Its vocabulary
// is four-aligned, so the packed ushort4 groups have no trailing padding.
kernel void block_gather_bf(device const ushort *weights [[buffer(0)]],
                            device const float *token [[buffer(1)]],
                            device float *state [[buffer(2)]],
                            device atomic_uint *bad [[buffer(3)]],
                            constant uint *d [[buffer(4)]],
                            uint i [[thread_position_in_grid]]) {
    if (i>=d[0]) return;
    uint id=gather_id(*token,d[1],bad);
    float x=id<d[1] ? bf_load(weights[i*d[1]+id]) : 0.0f;
    state[i]=chain_operand(x,bad);
}

// Batched tied BF16 embedding gather for resident prefill chunks.
kernel void block_gather_bf_rows(device const ushort *weights [[buffer(0)]],
                                 device const float *tokens [[buffer(1)]],
                                 device float *state [[buffer(2)]],
                                 device atomic_uint *bad [[buffer(3)]],
                                 constant uint *d [[buffer(4)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    uint col=gid.x, row=gid.y;
    if (col>=d[0] || row>=d[2]) return;
    uint id=gather_id(tokens[row],d[1],bad);
    float x=id<d[1] ? bf_load(weights[col*d[1]+id]) : 0.0f;
    state[row*d[0]+col]=chain_operand(x,bad);
}

// Untied FP32 embeddings retain checkpoint order [token, feature].
kernel void block_gather_fp(device const float *weights [[buffer(0)]],
                            device const float *token [[buffer(1)]],
                            device float *state [[buffer(2)]],
                            device atomic_uint *bad [[buffer(3)]],
                            constant uint *d [[buffer(4)]],
                            uint i [[thread_position_in_grid]]) {
    if (i>=d[0]) return;
    uint id=gather_id(*token,d[1],bad);
    float x=id<d[1] ? weights[id*d[0]+i] : 0.0f;
    state[i]=chain_operand(x,bad);
}
