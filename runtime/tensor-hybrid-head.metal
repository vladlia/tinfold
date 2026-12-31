// A standalone hybrid continuation can link without the decoder chain.
// Reuse the same checked gather, ordered projection and low-ID tie rule.
#ifdef TF_NO_CHAIN
inline float bf_load(ushort v) {
    return as_type<float>(uint(v)<<16);
}
#include "tensor-greedy.metal"
#endif
