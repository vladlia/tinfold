#include "check.h"

/* The seed only executes valid writes. Reuse the ordinary integer MIR. */
static IntType repr(Type ty) {
    IntType it = INT_U8;
    type_to_int_type(ty, &it);
    return it;
}

static Place constant(Lowerer *l, Type ty, uint64_t n) {
    Place p = l_alloc_place(l, ty);
    l_emit(l, (MirInst){.op = MIR_STORE, .sub0 = repr(ty), .u.store = {p, n}});
    return p;
}

static Place convert(Lowerer *l, Place p, Type from, Type to) {
    if (p.width == types_width(&l->st->types, to)) return p;
    Place dst = l_alloc_place(l, to);
    l_emit(l, (MirInst){.op = MIR_CAST, .sub0 = repr(from), .sub1 = repr(to), .u.pair = {dst, p}});
    return dst;
}

static Place binary(Lowerer *l, Type ty, BinOp op, Place a, Place b) {
    Place dst = l_alloc_place(l, ty);
    l_emit(l, (MirInst){.op = MIR_BINARY, .sub0 = op, .u.bin = {dst, a, b, 0}});
    return dst;
}

static Place load(Lowerer *l, Type word, Place target, bool ptr) {
    if (!ptr) return target;
    Place dst = l_alloc_place(l, word);
    l_emit(l, (MirInst){.op = MIR_LOAD_PTR, .u.unary_off = {dst, target, 0}});
    return dst;
}

Place l_read_bits(Lowerer *l, Type word, StructFieldDef f, Place target, bool ptr) {
    Place p = load(l, word, target, ptr);
    p = binary(l, word, BIN_SHR, p, constant(l, word, f.bit_shift));
    p = binary(l, word, BIN_BITAND, p, constant(l, word, UINT64_MAX >> (64 - f.bit_width)));
    return convert(l, p, word, f.ty);
}

void l_store_bits(Lowerer *l, Type word, StructFieldDef f, Place target, bool ptr, Place value) {
    Place p = load(l, word, target, ptr);
    uint64_t mask = (UINT64_MAX >> (64 - f.bit_width)) << f.bit_shift;
    Place rest = binary(l, word, BIN_BITAND, p, constant(l, word, ~mask));
    value = convert(l, value, f.ty, word);
    value = binary(l, word, BIN_SHL, value, constant(l, word, f.bit_shift));
    value = binary(l, word, BIN_BITOR, rest, value);
    if (ptr) l_emit(l, (MirInst){.op = MIR_STORE_PTR, .u.unary_off = {target, value, 0}});
    else l_emit(l, (MirInst){.op = MIR_COPY, .u.pair = {target, value}});
}
