// Decoder RMS accumulates the squares in binary64, then divides in
// binary64 before narrowing the mean to binary32. A normal FP32 square
// is exact in 48 bits. Only the positive sum needs rounding at each step.
struct BlockSum {
    ulong mantissa; // zero or [2^52, 2^53)
    int exponent;   // value = mantissa * 2^(exponent - 52)
};

inline BlockSum block_square_add(BlockSum sum, uint bits) {
    if (!bits) return sum;
    ulong m=(bits&0x7fffffu)|0x800000u;
    m*=m;
    int e=2*(int(bits>>23)-127)+int(m>>47);
    m<<=6-uint(m>>47);
    if (!sum.mantissa) return {m,e};

    bool larger=e>sum.exponent;
    ulong hi=larger ? m : sum.mantissa;
    ulong lo=larger ? sum.mantissa : m;
    uint gap=abs(e-sum.exponent);
    e=max(e,sum.exponent);
    if (gap>53) return {hi,e};

    // Keep guard and sticky bits through a possible carry.
    ulong aligned=(lo<<2)>>gap;
    ulong total=(hi<<2)+aligned;
    uint carry=uint(total>>55);
    uint shift=2+carry;
    ulong rounded=total>>shift;
    ulong tail=total&((1ul<<shift)-1);
    ulong midpoint=1ul<<(shift-1);
    bool sticky=(aligned<<gap)!=(lo<<2);
    rounded+=ulong(tail>midpoint || (tail==midpoint && (sticky || (rounded&1ul))));
    uint overflow=uint(rounded>>53);
    return {rounded>>overflow,e+int(carry+overflow)};
}

inline float block_mean(BlockSum sum, uint n) {
    if (!sum.mantissa) return 0;
    uint shift=31-clz(n);
    shift+=uint(sum.mantissa<(ulong(n)<<(52-shift)));
    // Split the numerator to avoid needing a wider than 64-bit dividend.
    ulong q=sum.mantissa/n;
    ulong low=(sum.mantissa-q*n)<<shift;
    ulong rest=low/n;
    ulong twice=(low-rest*n)*2;
    q=(q<<shift)+rest;
    q+=ulong(twice>n || (twice==n && (q&1ul)));
    uint mantissa=uint((q+0xffffffful+((q>>29)&1ul))>>29);
    return as_type<float>((uint(sum.exponent-int(shift)+126)<<23)+mantissa);
}

// One unit of total is 2^(e-46). Estimate total/n in those units
// and certify that the entire error interval rounds to one FP32 bin.
// Return zero for ambiguous results and let the ordered path decide.
inline float certified_mean(ulong total, uint n, int e) {
    uint estimate=as_type<uint>(float(total)/float(n));
    uint q=(estimate&0x7fffffu)|0x800000u;
    // 2^30 <= total/n < 2^48. The step between adjacent significands
    // in numerator units is n*2^(exponent-23), at most 2^41.
    uint shift=(estimate>>23)-127-23;
    ulong step=ulong(n)<<shift;
    // Subtract modulo 2^64 before interpreting the small signed error.
    // The product can cross 2^64 at maximum width near a power of two.
    long error=as_type<long>(total-ulong(q)*step);
    long half_step=long(step>>1);
    if (error>half_step) { ++q; error-=long(step); }
    else if (error < -half_step) { --q; error+=long(step); }
    // Discarded square fractions cost < n units. Ordered FP64 additions
    // and division together contribute <= n*(total+n)/2^52 by gamma(n).
    // The lower neighbor is closer at a power of two. Use the tighter
    // quarter-step bound there. A carry to 2^24 has a wider upper bin.
    ulong bound=ulong(n)*(3+(total>>51));
    ulong radius=step>>(q==0x800000u ? 2 : 1);
    if (q<0x800000u || q>0x1000000u || abs(error)+bound>=radius) return 0;
    return as_type<float>((uint(e+int(shift)+103)<<23)+q);
}

inline float ordered_mean(device const float *x, uint n, device atomic_uint *bad) {
    BlockSum sum={0,0};
    for (uint j=0;j<n;j++) {
        float v=chain_operand(x[j],bad);
        sum=block_square_add(sum,as_type<uint>(v)&0x7fffffffu);
    }
    return block_mean(sum,n);
}

inline float block_rms_mean(device const float *x, uint n, device atomic_uint *bad,
                            uint lane, uint lanes) {
    if (n<=65536) {
        uint peak=0;
        for (uint j=lane;j<n;j+=lanes) {
            float v=chain_operand(x[j],bad);
            peak=max(peak,(as_type<uint>(v)>>23)&255u);
        }
        peak=simd_max(peak);
        if (!peak) return 0;
        ulong total=0;
        for (uint j=lane;j<n;j+=lanes) {
            uint bits=as_type<uint>(x[j])&0x7fffffffu;
            ulong m=(bits&0x7fffffu)|0x800000u;
            total+=(m*m)>>min(2*(peak-(bits>>23)),48u);
        }
        // Reduce in 16-bit limbs so every partial count fits a uint.
        uint4 parts=simd_sum(uint4(as_type<ushort4>(total)));
        total=ulong(parts.x)+(ulong(parts.y)<<16)+(ulong(parts.z)<<32)+(ulong(parts.w)<<48);
        float mean=certified_mean(total,n,2*(int(peak)-127));
        if (mean) return mean;
    }
    return ordered_mean(x,n,bad);
}

// For positive normal x, the scaled radicand m is an integer in
// [2^46,2^48). Its nearest integer square root q is characterized by
// q*q-q < m <= q*q+q because the squared half-way points end in .25.
// Use hardware sqrt only as an estimate and verify after one correction.
inline float certified_root(float x) {
    uint bits=as_type<uint>(x);
    int exponent=int(bits>>23)-127;
    ulong m=ulong((bits&0x7fffffu)|0x800000u)<<(23+(exponent&1));
    uint q=uint(rint(sqrt(float(m))));
    ulong square=ulong(q)*q;
    if (m<=square-q) --q;
    else if (m>square+q) ++q;
    square=ulong(q)*q;
    if (m<=square-q || m>square+q) return row_root(x);
    return as_type<float>((uint((exponent>>1)+126)<<23)+q);
}

inline float checked_scale(float mean, float eps, device atomic_uint *bad) {
    // Accepted magnitudes are zero or in [2^-40,2^45]. Adding bounded
    // epsilon keeps the radicand in [2^-80,2^91] and the reciprocal normal.
    if (!(eps>=0x1p-80f && eps<=0x1p90f)) {
        row_reject(bad);
        eps=1;
    }
    return normal_quotient(1.0f,certified_root(mean+eps));
}

inline float block_rms_scale(device const float *x, uint n, float eps,
                             device atomic_uint *bad, uint lane, uint lanes) {
    return checked_scale(block_rms_mean(x,n,bad,lane,lanes),eps,bad);
}

// One full SIMD group per row. The host uses threadExecutionWidth.
kernel void block_norm(device const float *x [[buffer(0)]],
                       device const float *gain [[buffer(1)]],
                       device float *out [[buffer(2)]],
                       constant uint *d [[buffer(3)]],
                       device atomic_uint *bad [[buffer(4)]],
                       uint row [[threadgroup_position_in_grid]],
                       uint lane [[thread_index_in_simdgroup]],
                       uint lanes [[threads_per_simdgroup]]) {
    if (row>=d[0]) return;
    uint n=d[1], base=row*n;
    float scale=block_rms_scale(x+base,n,as_type<float>(d[2]),bad,lane,lanes);
    for (uint j=lane;j<n;j+=lanes) {
        float v=chain_operand(x[base+j],bad)*scale;
        out[base+j]=chain_operand(v*chain_operand(gain[j],bad),bad);
    }
}
