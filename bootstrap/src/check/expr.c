#include "check.h"

static bool lower_none(Lowerer *l, Type expected, Span span, Place *out_p, Type *out_ty) {
    Type target = expected;
    if (target != TYPE_NONE && type_kind(&l->st->types, target) == TK_RESULT) {
        uint32_t rid = type_payload(&l->st->types, target);
        target = l->st->types.results.data[rid].ok;
    }
    if (target == TYPE_NONE || type_unwrap_optional(&l->st->types, target) == TYPE_NONE) {
        diag_set(l->st->diag, "TYPE_MISMATCH", span, "`none` requires an optional target type");
        return false;
    }
    Place place = l_alloc_place(l, target);
    MirInst inst = {0};
    inst.op = MIR_STORE_NONE;
    inst.u.store.place = place;
    l_emit(l, inst);
    return l_wrap_if_needed(l, place, target, expected, span, out_p, out_ty);
}

Type l_integer_hint(const Expr *expr, Type fallback) {
    if (expr->kind != EX_INT) return TYPE_NONE;
    Str word = expr->u.text.text;
    Type suffix = tables_integer_suffix(&word);
    return suffix == TYPE_NONE ? fallback : suffix;
}

static bool lower_integer(Lowerer *l, Text text, Type value_expected, Type expected,
                          Place *out_p, Type *out_ty) {
    Str word = text.text;
    Type suffix = tables_integer_suffix(&word);
    if (suffix != TYPE_NONE) value_expected = suffix;
    if (value_expected == TYPE_NONE) {
        diag_set(l->st->diag, "UNKNOWN_TYPE", text.span, "cannot infer integer literal type here");
        return false;
    }
    if (!type_is_integer(value_expected)) {
        Buf tb;
        buf_init(&tb, 64);
        diag_set(l->st->diag, "TYPE_MISMATCH", text.span,
                 "expected `%s`, found integer literal",
                 types_name_cstr(&l->st->types, value_expected, &tb));
        buf_free(&tb);
        return false;
    }
    uint64_t val = 0;
    if (!parse_integer_lit(value_expected, text, &val, l->st->diag)) return false;
    IntType it = INT_USIZE;
    type_to_int_type(value_expected, &it);
    Place place = l_alloc_place(l, value_expected);
    MirInst inst = {0};
    inst.op = MIR_STORE;
    inst.sub0 = (uint8_t)it;
    inst.u.store.place = place;
    inst.u.store.val = val;
    l_emit(l, inst);
    return l_wrap_if_needed(l, place, value_expected, expected, text.span, out_p, out_ty);
}

static bool lower_string(Lowerer *l, Text text, Type expected, Place *out_p, Type *out_ty) {
    uint64_t offset = (uint64_t)l->st->rodata.len;
    Buf decoded;
    buf_init(&decoded, text.text.len + 1);
    lexer_decode_string(text.text, &decoded);
    uint64_t len = (uint64_t)decoded.len;
    if (decoded.len > 0) buf_push_bytes(&l->st->rodata, decoded.data, decoded.len);
    buf_free(&decoded);
    Place place = l_alloc_place(l, TY_SLICE_U8);
    MirInst inst = {0};
    inst.op = MIR_STORE_SLICE;
    inst.u.store_slice.place = place;
    inst.u.store_slice.storage_id = 0;
    inst.u.store_slice.offset = offset;
    inst.u.store_slice.len = len;
    l_emit(l, inst);
    return l_wrap_if_needed(l, place, TY_SLICE_U8, expected, text.span, out_p, out_ty);
}

static bool lower_tuple(Lowerer *l, Expr *const *elems, uint32_t count,
                        Type value_expected, Type expected, Span span,
                        Place *out_p, Type *out_ty) {
    uint32_t pending = l_pending_start(l);
    Place *places = count > 0 ? ARENA_ARR(&l->st->scratch, Place, count) : NULL;
    Type *tys = count > 0 ? ARENA_ARR(&l->st->scratch, Type, count) : NULL;
    for (uint32_t i = 0; i < count; i++) {
        Type ety = TYPE_NONE;
        if (value_expected != TYPE_NONE && type_kind(&l->st->types, value_expected) == TK_STRUCT) {
            uint32_t sid = type_payload(&l->st->types, value_expected);
            if (i < l->st->types.structs.data[sid].field_count) {
                ety = l->st->types.structs.data[sid].fields[i].ty;
            }
        }
        if (!l_lower_take(l, elems[i], ety, &places[i], &tys[i])) return false;
        if (!l_hold_until_last(l, (Local){places[i], tys[i]}, elems[i]->span, i, count)) return false;
    }
    l_commit_pending(l, pending);
    Type tuple_ty = types_intern_tuple(&l->st->types, tys, count);
    uint32_t sid = type_payload(&l->st->types, tuple_ty);
    Place dst = l_alloc_place(l, tuple_ty);
    MirInst z = {0};
    z.op = MIR_ZERO;
    z.u.store.place = dst;
    l_emit(l, z);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t off = dst.offset + l->st->types.structs.data[sid].fields[i].offset;
        MirInst cp = {0};
        cp.op = MIR_COPY;
        cp.u.pair.dst = (Place){off, places[i].width};
        cp.u.pair.src = places[i];
        l_emit(l, cp);
    }
    return l_wrap_if_needed(l, dst, tuple_ty, expected, span, out_p, out_ty);
}

static bool lower_struct_init(Lowerer *l, Text name, TypeExpr *const *targs, uint32_t tcnt,
                              const FieldInit *fields, uint32_t fcnt,
                              Type expected, Span span, Place *out_p, Type *out_ty) {
    bool has_variant = false;
    uint32_t var_enum_id = 0, var_idx = 0, var_poff = 0;
    Type var_enum_ty = TYPE_NONE;
    /* Check Enum.Variant { ... } */
    const char *last_dot = NULL;
    for (uint32_t i = name.text.len; i > 0; i--) {
        if (name.text.ptr[i - 1] == '.') { last_dot = name.text.ptr + i - 1; break; }
    }
    if (last_dot) {
        Str path = {name.text.ptr, (uint32_t)(last_dot - name.text.ptr)};
        Str member = {last_dot + 1, (uint32_t)((name.text.ptr + name.text.len) - (last_dot + 1))};
        Type nt = types_named(&l->st->types, path);
        if (nt != TYPE_NONE && type_kind(&l->st->types, nt) == TK_ENUM) {
            uint32_t eid = type_payload(&l->st->types, nt);
            if (!ct_ensure_enum_resolved(l->st, eid)) return false;
            Sym msym = intern_str(&l->st->intern, member.ptr, member.len);
            int32_t vidx = enum_find_variant(&l->st->types.enums.data[eid], msym);
            if (vidx >= 0) {
                has_variant = true;
                var_enum_id = eid;
                var_enum_ty = nt;
                var_idx = (uint32_t)vidx;
                var_poff = l->st->types.enums.data[eid].payload_offset;
            }
        }
    }
    Type named = TYPE_NONE;
    if (has_variant) {
        named = l->st->types.enums.data[var_enum_id].variants[var_idx].payload;
    } else if (tcnt == 0) {
        named = types_named(&l->st->types, name.text);
    } else {
        if (!ct_instantiate_type(l->st, l->module_id, name, targs, tcnt, span, &named)) return false;
    }
    if (named == TYPE_NONE || type_kind(&l->st->types, named) != TK_STRUCT) {
        diag_set(l->st->diag, "UNKNOWN_TYPE", name.span,
                 "unknown struct `%.*s`", (int)name.text.len, name.text.ptr);
        return false;
    }
    uint32_t sid = type_payload(&l->st->types, named);
    if (!ct_ensure_struct_laid_out(l->st, sid)) return false;
    Place dst = l_alloc_place(l, named);
    MirInst z = {0};
    z.op = MIR_ZERO;
    z.u.store.place = dst;
    l_emit(l, z);

    uint32_t pending = l_pending_start(l);
    for (uint32_t i = 0; i < fcnt; i++) {
        Sym fsym = intern_str(&l->st->intern, fields[i].name.text.ptr, fields[i].name.text.len);
        int32_t fidx = struct_find_field(&l->st->types.structs.data[sid], fsym);
        if (fidx < 0) {
            diag_set(l->st->diag, "UNKNOWN_FIELD", fields[i].name.span,
                     "struct `%.*s` has no field `%.*s`",
                     (int)name.text.len, name.text.ptr,
                     (int)fields[i].name.text.len, fields[i].name.text.ptr);
            return false;
        }
        Type fty = l->st->types.structs.data[sid].fields[fidx].ty;
        uint32_t foff = l->st->types.structs.data[sid].fields[fidx].offset;
        Place vp;
        Type got;
        if (!l_lower_take(l, fields[i].value, fty, &vp, &got)) return false;
        StructDef *def = &l->st->types.structs.data[sid];
        if (def->bit_word) {
            l_store_bits(l, def->bit_word, def->fields[fidx], dst, false, vp);
            continue;
        }
        Place fp = {dst.offset + foff, types_width(&l->st->types, fty)};
        MirInst cp = {0};
        cp.op = MIR_COPY;
        cp.u.pair.dst = fp;
        cp.u.pair.src = vp;
        l_emit(l, cp);
        if (!l_hold_until_last(l, (Local){fp, fty}, fields[i].value->span, i, fcnt)) return false;
    }
    l_commit_pending(l, pending);
    if (has_variant) {
        Place res = l_begin_enum_ctor(l, var_enum_id, var_idx);
        MirInst cp = {0};
        cp.op = MIR_COPY;
        cp.u.pair.dst = (Place){res.offset + var_poff, dst.width};
        cp.u.pair.src = dst;
        l_emit(l, cp);
        return l_wrap_if_needed(l, res, var_enum_ty, expected, span, out_p, out_ty);
    }
    return l_wrap_if_needed(l, dst, named, expected, span, out_p, out_ty);
}

static bool lower_borrow_mut(Lowerer *l, Text name, Type expected, Span span,
                             Place *out_p, Type *out_ty) {
    Local loc;
    if (!l_lookup_local_checked(l, name, &loc)) return false;
    if (expected != TYPE_NONE && type_kind(&l->st->types, expected) == TK_MUT_SLICE) {
        Type ms_elem = type_inner(&l->st->types, expected);
        if (type_kind(&l->st->types, loc.ty) == TK_BUFFER &&
            type_inner(&l->st->types, loc.ty) == ms_elem) {
            Place dst = l_alloc_place(l, expected);
            MirInst inst = {0};
            inst.op = MIR_BUFFER_AS_SLICE;
            inst.flag = 0;
            inst.u.pair.dst = dst;
            inst.u.pair.src = loc.place;
            l_emit(l, inst);
            *out_p = dst;
            *out_ty = expected;
            return true;
        }
        if (type_kind(&l->st->types, loc.ty) == TK_ARRAY) {
            uint32_t aid = type_payload(&l->st->types, loc.ty);
            if (l->st->types.arrays.data[aid].elem == ms_elem) {
                Place dst = l_alloc_place(l, expected);
                MirInst inst = {0};
                inst.op = MIR_FRAME_SLICE;
                inst.u.frame_slice.dst = dst;
                inst.u.frame_slice.offset = loc.place.offset;
                inst.u.frame_slice.len = l->st->types.arrays.data[aid].len;
                l_emit(l, inst);
                *out_p = dst;
                *out_ty = expected;
                return true;
            }
        }
    }
    Type ref_ty = types_intern_mut_ref(&l->st->types, loc.ty);
    Place dst = l_alloc_place(l, ref_ty);
    MirInst ao = {0};
    ao.op = MIR_ADDR_OF;
    ao.u.pair.dst = dst;
    ao.u.pair.src = loc.place;
    l_emit(l, ao);
    return l_wrap_if_needed(l, dst, ref_ty, expected, span, out_p, out_ty);
}

static bool lower_borrow(Lowerer *l, Text name, Type expected, Span span,
                         Place *out_p, Type *out_ty) {
    Local loc;
    if (!l_lookup_local_checked(l, name, &loc)) return false;
    if (expected != TYPE_NONE && type_kind(&l->st->types, expected) == TK_MUT_REF &&
        type_inner(&l->st->types, expected) == loc.ty) {
        return lower_borrow_mut(l, name, expected, span, out_p, out_ty);
    }
    switch (type_kind(&l->st->types, loc.ty)) {
        case TK_BUFFER: {
            Type elem_ty = type_inner(&l->st->types, loc.ty);
            Type slice_ty = types_intern_slice(&l->st->types, elem_ty);
            Place dst = l_alloc_place(l, slice_ty);
            MirInst inst = {0};
            inst.op = MIR_BUFFER_AS_SLICE;
            inst.flag = 0;
            inst.u.pair.dst = dst;
            inst.u.pair.src = loc.place;
            l_emit(l, inst);
            return l_wrap_if_needed(l, dst, slice_ty, expected, span, out_p, out_ty);
        }
        case TK_MUT_REF: {
            Type inner = type_inner(&l->st->types, loc.ty);
            if (type_kind(&l->st->types, inner) == TK_BUFFER) {
                Type elem_ty = type_inner(&l->st->types, inner);
                Place buf_tmp = l_alloc_place(l, inner);
                MirInst lp = {0};
                lp.op = MIR_LOAD_PTR;
                lp.u.unary_off.dst = buf_tmp;
                lp.u.unary_off.src = loc.place;
                lp.u.unary_off.offset = 0;
                l_emit(l, lp);
                Type slice_ty = types_intern_slice(&l->st->types, elem_ty);
                Place dst = l_alloc_place(l, slice_ty);
                MirInst bas = {0};
                bas.op = MIR_BUFFER_AS_SLICE;
                bas.flag = 0;
                bas.u.pair.dst = dst;
                bas.u.pair.src = buf_tmp;
                l_emit(l, bas);
                return l_wrap_if_needed(l, dst, slice_ty, expected, span, out_p, out_ty);
            }
            Buf tb;
            buf_init(&tb, 64);
            diag_set(l->st->diag, "TYPE_MISMATCH", span,
                     "cannot borrow `%s` as a slice here",
                     types_name_cstr(&l->st->types, loc.ty, &tb));
            buf_free(&tb);
            return false;
        }
        case TK_SLICE:
            return l_wrap_if_needed(l, loc.place, loc.ty, expected, span, out_p, out_ty);
        case TK_MUT_SLICE: {
            Type slice_ty = types_intern_slice(&l->st->types, type_inner(&l->st->types, loc.ty));
            return l_wrap_if_needed(l, loc.place, slice_ty, expected, span, out_p, out_ty);
        }
        case TK_ARRAY: {
            uint32_t aid = type_payload(&l->st->types, loc.ty);
            Type elem_ty = l->st->types.arrays.data[aid].elem;
            uint64_t len = l->st->types.arrays.data[aid].len;
            Type slice_ty = types_intern_slice(&l->st->types, elem_ty);
            Place dst = l_alloc_place(l, slice_ty);
            MirInst fs = {0};
            fs.op = MIR_FRAME_SLICE;
            fs.u.frame_slice.dst = dst;
            fs.u.frame_slice.offset = loc.place.offset;
            fs.u.frame_slice.len = len;
            l_emit(l, fs);
            return l_wrap_if_needed(l, dst, slice_ty, expected, span, out_p, out_ty);
        }
        default:
            return lower_borrow_mut(l, name, expected, span, out_p, out_ty);
    }
}

static bool find_struct_field(Lowerer *l, uint32_t struct_id, Text field,
                              StructFieldDef *out) {
    if (!ct_ensure_struct_laid_out(l->st, struct_id)) return false;
    Sym fsym = intern_str(&l->st->intern, field.text.ptr, field.text.len);
    int32_t idx = struct_find_field(&l->st->types.structs.data[struct_id], fsym);
    if (idx < 0) {
        Str sname = intern_get(&l->st->intern, l->st->types.structs.data[struct_id].name);
        diag_set(l->st->diag, "UNKNOWN_FIELD", field.span,
                 "struct `%.*s` has no field `%.*s`",
                 (int)sname.len, sname.ptr, (int)field.text.len, field.text.ptr);
        return false;
    }
    *out = l->st->types.structs.data[struct_id].fields[idx];
    return true;
}

static bool lower_borrow_field(Lowerer *l, Text base, Text field, bool is_mut,
                               Type expected, Span span, Place *out_p, Type *out_ty) {
    Local loc;
    if (!l_lookup_local_checked(l, base, &loc)) return false;
    uint32_t sid = 0;
    bool is_ptr = false;
    if (type_kind(&l->st->types, loc.ty) == TK_STRUCT) {
        sid = type_payload(&l->st->types, loc.ty);
        is_ptr = false;
    } else if (type_kind(&l->st->types, loc.ty) == TK_MUT_REF &&
               type_kind(&l->st->types, type_inner(&l->st->types, loc.ty)) == TK_STRUCT) {
        sid = type_payload(&l->st->types, type_inner(&l->st->types, loc.ty));
        is_ptr = true;
    } else {
        Type bad = (type_kind(&l->st->types, loc.ty) == TK_MUT_REF) ? type_inner(&l->st->types, loc.ty) : loc.ty;
        Buf tb;
        buf_init(&tb, 64);
        diag_set(l->st->diag, "TYPE_MISMATCH", base.span,
                 "cannot access field of `%s`", types_name_cstr(&l->st->types, bad, &tb));
        buf_free(&tb);
        return false;
    }
    StructFieldDef f;
    if (!find_struct_field(l, sid, field, &f)) return false;
    uint32_t foff = f.offset;
    Type fty = f.ty;
    if (!is_mut && type_kind(&l->st->types, fty) == TK_BUFFER) {
        Place bp;
        if (is_ptr) {
            bp = l_alloc_place(l, fty);
            MirInst lp = {0};
            lp.op = MIR_LOAD_PTR;
            lp.u.unary_off.dst = bp;
            lp.u.unary_off.src = loc.place;
            lp.u.unary_off.offset = foff;
            l_emit(l, lp);
        } else {
            bp = (Place){loc.place.offset + foff, types_width(&l->st->types, fty)};
        }
        Type slice_ty = types_intern_slice(&l->st->types, type_inner(&l->st->types, fty));
        Place dst = l_alloc_place(l, slice_ty);
        MirInst bas = {0};
        bas.op = MIR_BUFFER_AS_SLICE;
        bas.flag = 0;
        bas.u.pair.dst = dst;
        bas.u.pair.src = bp;
        l_emit(l, bas);
        return l_wrap_if_needed(l, dst, slice_ty, expected, span, out_p, out_ty);
    }
    Type ref_ty = types_intern_mut_ref(&l->st->types, fty);
    Place dst = l_alloc_place(l, ref_ty);
    if (is_ptr) {
        MirInst po = {0};
        po.op = MIR_PTR_OFFSET;
        po.u.unary_off.dst = dst;
        po.u.unary_off.src = loc.place;
        po.u.unary_off.offset = foff;
        l_emit(l, po);
    } else {
        MirInst ao = {0};
        ao.op = MIR_ADDR_OF;
        ao.u.pair.dst = dst;
        ao.u.pair.src = (Place){loc.place.offset + foff, types_width(&l->st->types, fty)};
        l_emit(l, ao);
    }
    return l_wrap_if_needed(l, dst, ref_ty, expected, span, out_p, out_ty);
}

static bool lower_slice_target(Lowerer *l, const Expr *target, Place *out_slice, Type *out_elem);

static bool lower_borrow_index(Lowerer *l, const Expr *target, const Expr *index, bool is_mut,
                               Type expected, Span span, Place *out_p, Type *out_ty) {
    Place view;
    Type elem_ty;
    if (!lower_slice_target(l, target, &view, &elem_ty)) return false;
    Place idx_p;
    Type got;
    if (!l_lower_expr(l, index, TY_USIZE, &idx_p, &got)) return false;
    uint32_t esz = types_width(&l->st->types, elem_ty);
    if (is_mut || type_kind(&l->st->types, elem_ty) != TK_BUFFER) {
        Type ref_ty = types_intern_mut_ref(&l->st->types, elem_ty);
        Place dst = l_alloc_place(l, ref_ty);
        MirInst inst = {0};
        inst.op = MIR_SLICE_ELEM_ADDR;
        inst.span = span;
        inst.u.elem_op.a = dst;
        inst.u.elem_op.b = view;
        inst.u.elem_op.c = idx_p;
        inst.u.elem_op.elem_size = esz;
        l_emit(l, inst);
        return l_wrap_if_needed(l, dst, ref_ty, expected, span, out_p, out_ty);
    }
    Place hdr = l_alloc_place(l, elem_ty);
    MirInst si = {0};
    si.op = MIR_SLICE_INDEX;
    si.span = span;
    si.u.elem_op.a = hdr;
    si.u.elem_op.b = view;
    si.u.elem_op.c = idx_p;
    si.u.elem_op.elem_size = esz;
    l_emit(l, si);
    Type slice_ty = types_intern_slice(&l->st->types, type_inner(&l->st->types, elem_ty));
    Place dst = l_alloc_place(l, slice_ty);
    MirInst bas = {0};
    bas.op = MIR_BUFFER_AS_SLICE;
    bas.flag = 0;
    bas.u.pair.dst = dst;
    bas.u.pair.src = hdr;
    l_emit(l, bas);
    return l_wrap_if_needed(l, dst, slice_ty, expected, span, out_p, out_ty);
}

static bool unwrap_result_ok(Lowerer *l, Place res_place, Type ok_ty, uint32_t payload_offset,
                             Type expected, Span span, Place *out_p, Type *out_ty) {
    if (ok_ty == TY_VOID) {
        return l_wrap_if_needed(l, (Place){0, 0}, TY_VOID, expected, span, out_p, out_ty);
    }
    Place dst = l_alloc_place(l, ok_ty);
    MirInst cp = {0};
    cp.op = MIR_COPY;
    cp.u.pair.dst = dst;
    cp.u.pair.src = (Place){res_place.offset + payload_offset, types_width(&l->st->types, ok_ty)};
    l_emit(l, cp);
    return l_wrap_if_needed(l, dst, ok_ty, expected, span, out_p, out_ty);
}

static Type try_hint(Lowerer *l, const Expr *inner, Type expected) {
    if (expected == TYPE_NONE || type_kind(&l->st->types, expected) != TK_FUN) return TYPE_NONE;
    if (type_kind(&l->st->types, l->return_type) != TK_RESULT) return TYPE_NONE;
    if (inner->kind != EX_CLOSURE) return TYPE_NONE;
    uint32_t rid = type_payload(&l->st->types, l->return_type);
    Type err = l->st->types.results.data[rid].err;
    return types_intern_result(&l->st->types, expected, err);
}

static bool lower_try(Lowerer *l, const Expr *inner, Type expected, Span span,
                      Place *out_p, Type *out_ty) {
    Type hint = try_hint(l, inner, expected);
    Place res_p;
    Type res_ty;
    if (!l_lower_take(l, inner, hint, &res_p, &res_ty)) return false;
    Type opt_inner = type_unwrap_optional(&l->st->types, res_ty);
    if (opt_inner != TYPE_NONE) {
        if (type_unwrap_optional(&l->st->types, l->return_type) == TYPE_NONE) {
            diag_set(l->st->diag, "TYPE_MISMATCH", span,
                     "`?` on an optional can only be used in a function returning an optional");
            return false;
        }
        Place is_some = l_alloc_place(l, TY_BOOL);
        MirInst is = {0};
        is.op = MIR_IS_SOME;
        is.u.pair.dst = is_some;
        is.u.pair.src = res_p;
        l_emit(l, is);
        uint32_t some_bb = l_new_block(l);
        uint32_t none_bb = l_new_block(l);
        l_terminate(l, (Terminator){.kind = TERM_BRANCH, .place = is_some, .target = some_bb, .else_target = none_bb});

        l_switch_to(l, none_bb);
        Place ret_p = l_alloc_place(l, l->return_type);
        MirInst sn = {0};
        sn.op = MIR_STORE_NONE;
        sn.u.store.place = ret_p;
        l_emit(l, sn);
        if (!l_run_all_defers(l)) return false;
        l_terminate(l, (Terminator){.kind = TERM_RETURN, .has_value = true, .place = ret_p});

        l_switch_to(l, some_bb);
        Place dst = l_alloc_place(l, opt_inner);
        MirInst us = {0};
        us.op = MIR_UNWRAP_SOME;
        us.u.unary_off.dst = dst;
        us.u.unary_off.src = res_p;
        us.u.unary_off.offset = types_payload_offset(&l->st->types, res_ty);
        l_emit(l, us);
        return l_wrap_if_needed(l, dst, opt_inner, expected, span, out_p, out_ty);
    }
    if (type_kind(&l->st->types, res_ty) != TK_RESULT) {
        Buf tb;
        buf_init(&tb, 64);
        diag_set(l->st->diag, "TYPE_MISMATCH", inner->span,
                 "`?` requires a fallible result, found `%s`",
                 types_name_cstr(&l->st->types, res_ty, &tb));
        buf_free(&tb);
        return false;
    }
    uint32_t rid = type_payload(&l->st->types, res_ty);
    Type ok_ty = l->st->types.results.data[rid].ok;
    Type err_ty = l->st->types.results.data[rid].err;
    uint32_t res_poff = l->st->types.results.data[rid].payload_offset;

    if (type_kind(&l->st->types, l->return_type) != TK_RESULT) {
        diag_set(l->st->diag, "TYPE_MISMATCH", span,
                 "`?` can only be used in a function returning a fallible result");
        return false;
    }
    uint32_t fn_rid = type_payload(&l->st->types, l->return_type);
    Type fn_err_ty = l->st->types.results.data[fn_rid].err;
    uint32_t fn_poff = l->st->types.results.data[fn_rid].payload_offset;
    if (err_ty != fn_err_ty) {
        Buf b1, b2;
        buf_init(&b1, 64);
        buf_init(&b2, 64);
        diag_set(l->st->diag, "TYPE_MISMATCH", span,
                 "cannot propagate error `%s` in function returning error `%s`",
                 types_name_cstr(&l->st->types, err_ty, &b1),
                 types_name_cstr(&l->st->types, fn_err_ty, &b2));
        buf_free(&b1);
        buf_free(&b2);
        return false;
    }

    uint32_t err_bb = l_new_block(l);
    uint32_t ok_bb = l_new_block(l);
    l_terminate(l, (Terminator){.kind = TERM_BRANCH, .place = (Place){res_p.offset, 1}, .target = err_bb, .else_target = ok_bb});

    l_switch_to(l, err_bb);
    Place ret_p = l_alloc_place(l, l->return_type);
    MirInst z = {0};
    z.op = MIR_ZERO;
    z.u.store.place = ret_p;
    l_emit(l, z);
    MirInst tag = {0};
    tag.op = MIR_STORE;
    tag.sub0 = INT_U8;
    tag.u.store.place = (Place){ret_p.offset, 1};
    tag.u.store.val = 1;
    l_emit(l, tag);
    uint32_t ew = types_width(&l->st->types, err_ty);
    if (ew > 0) {
        MirInst cp = {0};
        cp.op = MIR_COPY;
        cp.u.pair.dst = (Place){ret_p.offset + fn_poff, ew};
        cp.u.pair.src = (Place){res_p.offset + res_poff, ew};
        l_emit(l, cp);
    }
    if (!l_run_all_defers(l)) return false;
    l_terminate(l, (Terminator){.kind = TERM_RETURN, .has_value = true, .place = ret_p});

    l_switch_to(l, ok_bb);
    return unwrap_result_ok(l, res_p, ok_ty, res_poff, expected, span, out_p, out_ty);
}

static bool lower_cast(Lowerer *l, const TypeExpr *ty_expr, const Expr *value,
                       Type expected, Span span, Place *out_p, Type *out_ty) {
    Type dst_ty;
    if (!ct_resolve_value_type(l->st, l->module_id, ty_expr, &dst_ty)) return false;
    if (type_kind(&l->st->types, dst_ty) == TK_STRUCT) {
        uint32_t sid = type_payload(&l->st->types, dst_ty);
        if (!ct_ensure_struct_laid_out(l->st, sid)) return false;
        Type word = l->st->types.structs.data[sid].bit_word;
        if (word) {
            Place raw;
            Type got;
            if (!l_lower_expr(l, value, word, &raw, &got)) return false;
            return l_wrap_if_needed(l, raw, dst_ty, expected, span, out_p, out_ty);
        }
    }
    IntType dst_int;
    if (!type_to_int_type(dst_ty, &dst_int)) {
        Buf tb;
        buf_init(&tb, 64);
        diag_set(l->st->diag, "TYPE_MISMATCH", ty_expr->span,
                 "`@cast` target must be an integer type, found `%s`",
                 types_name_cstr(&l->st->types, dst_ty, &tb));
        buf_free(&tb);
        return false;
    }
    Place src_p;
    Type src_ty;
    if (!l_lower_expr(l, value, TYPE_NONE, &src_p, &src_ty)) return false;
    if (type_kind(&l->st->types, src_ty) == TK_STRUCT &&
        l->st->types.structs.data[type_payload(&l->st->types, src_ty)].bit_word)
        return l_wrap_if_needed(l, src_p, dst_ty, expected, span, out_p, out_ty);
    IntType src_int;
    bool ok_src = false;
    if (type_kind(&l->st->types, src_ty) == TK_ENUM) {
        src_int = l->st->types.enums.data[type_payload(&l->st->types, src_ty)].repr;
        ok_src = true;
    } else {
        ok_src = type_to_int_type(src_ty, &src_int);
    }
    if (!ok_src) {
        Buf tb;
        buf_init(&tb, 64);
        diag_set(l->st->diag, "TYPE_MISMATCH", value->span,
                 "`@cast` source must be an integer type, found `%s`",
                 types_name_cstr(&l->st->types, src_ty, &tb));
        buf_free(&tb);
        return false;
    }
    Place dst = l_alloc_place(l, dst_ty);
    MirInst inst = {0};
    inst.op = MIR_CAST;
    inst.sub0 = (uint8_t)src_int;
    inst.sub1 = (uint8_t)dst_int;
    inst.span = span;
    inst.u.pair.dst = dst;
    inst.u.pair.src = src_p;
    l_emit(l, inst);
    return l_wrap_if_needed(l, dst, dst_ty, expected, span, out_p, out_ty);
}

bool l_generic_enum_target(Lowerer *l, const Expr *target, bool *found,
                           Text *out_name, uint32_t *out_enum_id) {
    *found = false;
    if (target->kind != EX_INDEX) return true;
    if (target->u.index.target->kind != EX_VAR || target->u.index.index->kind != EX_VAR) return true;
    Text name = target->u.index.target->u.text;
    Text arg = target->u.index.index->u.text;
    Sym nsym = intern_str(&l->st->intern, name.text.ptr, name.text.len);
    uint32_t tid = 0;
    if (l_is_local(l, nsym) || !types_resolve_template(&l->st->types, name.text, &tid)) return true;
    TypeExpr arg_te = {0};
    arg_te.kind = TE_NAMED;
    arg_te.span = arg.span;
    arg_te.u.named = arg;
    TypeExpr *arg_ptr = &arg_te;
    Type ty;
    if (!ct_instantiate_type(l->st, l->module_id, name, &arg_ptr, 1, target->span, &ty)) return false;
    if (type_kind(&l->st->types, ty) == TK_ENUM) {
        *found = true;
        *out_name = name;
        *out_enum_id = type_payload(&l->st->types, ty);
    }
    return true;
}

static bool try_lower_type_variant(Lowerer *l, Text type_name, Text field, Type expected, Span span,
                                   bool *handled, Place *out_p, Type *out_ty) {
    *handled = false;
    Type nt = types_named(&l->st->types, type_name.text);
    if (nt == TYPE_NONE) return true;
    if (type_kind(&l->st->types, nt) == TK_ENUM) {
        uint32_t eid = type_payload(&l->st->types, nt);
        if (!ct_ensure_enum_resolved(l->st, eid)) return false;
        *handled = true;
        return l_lower_enum_ctor(l, type_name.text, eid, field, NULL, 0, expected, span, out_p, out_ty);
    }
    if (type_kind(&l->st->types, nt) == TK_ERROR) {
        uint32_t err_id = type_payload(&l->st->types, nt);
        Sym fsym = intern_str(&l->st->intern, field.text.ptr, field.text.len);
        int32_t vidx = error_find_variant(&l->st->types.errors.data[err_id], fsym);
        if (vidx < 0) {
            Str ename = intern_get(&l->st->intern, l->st->types.errors.data[err_id].name);
            diag_set(l->st->diag, "UNKNOWN_VARIANT", field.span,
                     "error `%.*s` has no variant `%.*s`",
                     (int)ename.len, ename.ptr, (int)field.text.len, field.text.ptr);
            return false;
        }
        Place place = l_alloc_place(l, nt);
        MirInst st = {0};
        st.op = MIR_STORE;
        st.sub0 = INT_U8;
        st.u.store.place = place;
        st.u.store.val = (uint8_t)vidx;
        l_emit(l, st);
        *handled = true;
        return l_wrap_if_needed(l, place, nt, expected, span, out_p, out_ty);
    }
    return true;
}

typedef struct {
    bool active;
    FnId callee;
    Place root;
} TempDrop;

static bool read_struct_field(Lowerer *l, uint32_t sid, Text field, Place base, bool ptr,
                              Type expected, Span span, Place *out_p, Type *out_ty) {
    StructFieldDef f;
    if (!find_struct_field(l, sid, field, &f)) return false;
    Type word = l->st->types.structs.data[sid].bit_word;
    Place result;
    if (word) {
        result = l_read_bits(l, word, f, base, ptr);
    } else if (ptr) {
        result = l_alloc_place(l, f.ty);
        MirInst lp = {0};
        lp.op = MIR_LOAD_PTR;
        lp.u.unary_off.dst = result;
        lp.u.unary_off.src = base;
        lp.u.unary_off.offset = f.offset;
        l_emit(l, lp);
    } else {
        result = (Place){base.offset + f.offset, types_width(&l->st->types, f.ty)};
    }
    return l_wrap_if_needed(l, result, f.ty, expected, span, out_p, out_ty);
}

static bool project_field(Lowerer *l, const Expr *target, Text field, Type expected, Span span,
                          TempDrop *temporary, Place *out_p, Type *out_ty) {
    bool found_ge = false;
    Text ge_name;
    uint32_t ge_id = 0;
    if (!l_generic_enum_target(l, target, &found_ge, &ge_name, &ge_id)) return false;
    if (found_ge) {
        return l_lower_enum_ctor(l, ge_name.text, ge_id, field, NULL, 0, expected, span, out_p, out_ty);
    }
    if (target->kind == EX_VAR) {
        Text var_name = target->u.text;
        if (l->st->comptime_env.len > 0) {
            Buf cb;
            buf_init(&cb, var_name.text.len + field.text.len + 2);
            buf_push_bytes(&cb, var_name.text.ptr, var_name.text.len);
            buf_push_byte(&cb, '.');
            buf_push_bytes(&cb, field.text.ptr, field.text.len);
            Sym csym = intern_str(&l->st->intern, (const char *)cb.data, (uint32_t)cb.len);
            buf_free(&cb);
            Type cty;
            const uint8_t *bytes;
            uint32_t blen;
            if (state_lookup_comptime(l->st, csym, &cty, &bytes, &blen)) {
                Place p = l_emit_const_bytes(l, cty, bytes, blen);
                return l_wrap_if_needed(l, p, cty, expected, span, out_p, out_ty);
            }
        }
        Sym vsym = intern_str(&l->st->intern, var_name.text.ptr, var_name.text.len);
        Local loc;
        if (l_lookup_local(l, vsym, &loc)) {
            if (type_kind(&l->st->types, loc.ty) == TK_BUFFER) {
                if (!l_lookup_local_checked(l, var_name, &loc)) return false;
                uint32_t off = 0;
                if (!tables_buffer_field_offset(field.text, &off)) {
                    Buf tb;
                    buf_init(&tb, 64);
                    diag_set(l->st->diag, "UNKNOWN_FIELD", field.span,
                             "`%s` has no field `%.*s`",
                             types_name_cstr(&l->st->types, loc.ty, &tb),
                             (int)field.text.len, field.text.ptr);
                    buf_free(&tb);
                    return false;
                }
                Place dst = l_alloc_place(l, TY_USIZE);
                MirInst cp = {0};
                cp.op = MIR_COPY;
                cp.u.pair.dst = dst;
                cp.u.pair.src = (Place){loc.place.offset + off, 8};
                l_emit(l, cp);
                return l_wrap_if_needed(l, dst, TY_USIZE, expected, span, out_p, out_ty);
            }
        } else {
            bool handled = false;
            if (!try_lower_type_variant(l, var_name, field, expected, span, &handled, out_p, out_ty)) {
                return false;
            }
            if (handled) return true;
            ModuleId mid = 0;
            if (mod_find_alias(&l->st->modules.data[l->module_id], vsym, &mid)) {
                Sym fsym = intern_str(&l->st->intern, field.text.ptr, field.text.len);
                bool found_c = false;
                Type cty;
                const uint8_t *cbytes;
                uint32_t clen;
                if (!ct_resolve_const(l->st, mid, fsym, &found_c, &cty, &cbytes, &clen)) return false;
                if (found_c) {
                    Place p = l_emit_const_bytes(l, cty, cbytes, clen);
                    return l_wrap_if_needed(l, p, cty, expected, span, out_p, out_ty);
                }
                const FnSigEntry *fe = mod_find_sig(&l->st->modules.data[mid], fsym);
                if (fe && fe->is_pub) {
                    return l_lower_fun_value(l, &fe->sig, expected, span, out_p, out_ty);
                }
            }
        }
    }

    Place target_p;
    Type target_ty;
    if (target->kind == EX_FIELD) {
        if (!project_field(l, target->u.field.target, target->u.field.field, TYPE_NONE, target->span,
                           temporary, &target_p, &target_ty)) {
            return false;
        }
    } else {
        if (!l_lower_expr(l, target, TYPE_NONE, &target_p, &target_ty)) return false;
        bool has_drop = false;
        FnId drop_fn = FN_NONE;
        if (!l_temporary_drop(l, target, target_ty, &has_drop, &drop_fn)) return false;
        if (has_drop) {
            temporary->active = true;
            temporary->callee = drop_fn;
            temporary->root = target_p;
        }
    }

    switch (type_kind(&l->st->types, target_ty)) {
        case TK_SLICE:
        case TK_MUT_SLICE: {
            if (!str_eq_cstr(field.text, NAME_LEN_FIELD)) {
                Buf tb;
                buf_init(&tb, 64);
                diag_set(l->st->diag, "UNKNOWN_FIELD", field.span,
                         "`%s` has no field `%.*s`",
                         types_name_cstr(&l->st->types, target_ty, &tb),
                         (int)field.text.len, field.text.ptr);
                buf_free(&tb);
                return false;
            }
            Place dst = l_alloc_place(l, TY_USIZE);
            MirInst sl = {0};
            sl.op = MIR_SLICE_LEN;
            sl.u.pair.dst = dst;
            sl.u.pair.src = target_p;
            l_emit(l, sl);
            return l_wrap_if_needed(l, dst, TY_USIZE, expected, span, out_p, out_ty);
        }
        case TK_ARRAY: {
            if (!str_eq_cstr(field.text, NAME_LEN_FIELD)) {
                Buf tb;
                buf_init(&tb, 64);
                diag_set(l->st->diag, "UNKNOWN_FIELD", field.span,
                         "`%s` has no field `%.*s`",
                         types_name_cstr(&l->st->types, target_ty, &tb),
                         (int)field.text.len, field.text.ptr);
                buf_free(&tb);
                return false;
            }
            uint32_t aid = type_payload(&l->st->types, target_ty);
            Place dst = l_alloc_place(l, TY_USIZE);
            MirInst st = {0};
            st.op = MIR_STORE;
            st.sub0 = INT_USIZE;
            st.u.store.place = dst;
            st.u.store.val = l->st->types.arrays.data[aid].len;
            l_emit(l, st);
            return l_wrap_if_needed(l, dst, TY_USIZE, expected, span, out_p, out_ty);
        }
        case TK_STRUCT: {
            uint32_t sid = type_payload(&l->st->types, target_ty);
            return read_struct_field(l, sid, field, target_p, false, expected, span, out_p, out_ty);
        }
        case TK_MUT_REF: {
            Type inner = type_inner(&l->st->types, target_ty);
            TypeKind ik = type_kind(&l->st->types, inner);
            if (ik == TK_ARRAY) {
                if (!str_eq_cstr(field.text, NAME_LEN_FIELD)) {
                    Buf tb;
                    buf_init(&tb, 64);
                    diag_set(l->st->diag, "UNKNOWN_FIELD", field.span,
                             "`%s` has no field `%.*s`",
                             types_name_cstr(&l->st->types, target_ty, &tb),
                             (int)field.text.len, field.text.ptr);
                    buf_free(&tb);
                    return false;
                }
                uint32_t aid = type_payload(&l->st->types, inner);
                Place dst = l_alloc_place(l, TY_USIZE);
                MirInst st = {0};
                st.op = MIR_STORE;
                st.sub0 = INT_USIZE;
                st.u.store.place = dst;
                st.u.store.val = l->st->types.arrays.data[aid].len;
                l_emit(l, st);
                return l_wrap_if_needed(l, dst, TY_USIZE, expected, span, out_p, out_ty);
            }
            if (ik == TK_STRUCT) {
                uint32_t sid = type_payload(&l->st->types, inner);
                return read_struct_field(l, sid, field, target_p, true, expected, span, out_p, out_ty);
            }
            if (ik == TK_BUFFER) {
                uint32_t foff = 0;
                if (!tables_buffer_field_offset(field.text, &foff)) {
                    Buf tb;
                    buf_init(&tb, 64);
                    diag_set(l->st->diag, "UNKNOWN_FIELD", field.span,
                             "`%s` has no field `%.*s`",
                             types_name_cstr(&l->st->types, target_ty, &tb),
                             (int)field.text.len, field.text.ptr);
                    buf_free(&tb);
                    return false;
                }
                Place dst = l_alloc_place(l, TY_USIZE);
                MirInst lp = {0};
                lp.op = MIR_LOAD_PTR;
                lp.u.unary_off.dst = dst;
                lp.u.unary_off.src = target_p;
                lp.u.unary_off.offset = foff;
                l_emit(l, lp);
                return l_wrap_if_needed(l, dst, TY_USIZE, expected, span, out_p, out_ty);
            }
            break;
        }
        default:
            break;
    }
    Buf tb;
    buf_init(&tb, 64);
    diag_set(l->st->diag, "TYPE_MISMATCH", target->span,
             "type `%s` has no field `%.*s`",
             types_name_cstr(&l->st->types, target_ty, &tb),
             (int)field.text.len, field.text.ptr);
    buf_free(&tb);
    return false;
}

bool l_lower_field(Lowerer *l, const Expr *target, Text field, Type expected, Span span,
                   Place *out_p, Type *out_ty) {
    TempDrop temporary = {0};
    if (!project_field(l, target, field, expected, span, &temporary, out_p, out_ty)) return false;
    if (temporary.active) {
        l_call_drop(l, temporary.callee, temporary.root, span);
    }
    return true;
}

static bool buffer_view(Lowerer *l, Place buf, Type ty, Place *out_slice, Type *out_elem) {
    *out_elem = type_inner(&l->st->types, ty);
    *out_slice = l_alloc_place(l, types_intern_slice(&l->st->types, *out_elem));
    MirInst bas = {0};
    bas.op = MIR_BUFFER_AS_SLICE;
    bas.u.pair.dst = *out_slice;
    bas.u.pair.src = buf;
    l_emit(l, bas);
    return true;
}

static bool lower_slice_target(Lowerer *l, const Expr *target, Place *out_slice, Type *out_elem) {
    Place tp;
    Type tty;
    if (!l_lower_expr(l, target, TYPE_NONE, &tp, &tty)) return false;
    switch (type_kind(&l->st->types, tty)) {
        case TK_BUFFER:
            return buffer_view(l, tp, tty, out_slice, out_elem);
        case TK_SLICE:
        case TK_MUT_SLICE:
            *out_slice = tp;
            *out_elem = type_inner(&l->st->types, tty);
            return true;
        case TK_ARRAY: {
            uint32_t aid = type_payload(&l->st->types, tty);
            Type elem = l->st->types.arrays.data[aid].elem;
            Type slice_ty = types_intern_slice(&l->st->types, elem);
            Place tmp = l_alloc_place(l, slice_ty);
            MirInst fs = {0};
            fs.op = MIR_FRAME_SLICE;
            fs.u.frame_slice.dst = tmp;
            fs.u.frame_slice.offset = tp.offset;
            fs.u.frame_slice.len = l->st->types.arrays.data[aid].len;
            l_emit(l, fs);
            *out_slice = tmp;
            *out_elem = elem;
            return true;
        }
        case TK_MUT_REF: {
            Type inner = type_inner(&l->st->types, tty);
            TypeKind kind = type_kind(&l->st->types, inner);
            if (kind == TK_BUFFER || kind == TK_SLICE || kind == TK_MUT_SLICE) {
                Place header = l_alloc_place(l, inner);
                MirInst lp = {0};
                lp.op = MIR_LOAD_PTR;
                lp.u.unary_off.dst = header;
                lp.u.unary_off.src = tp;
                l_emit(l, lp);
                if (kind == TK_BUFFER) return buffer_view(l, header, inner, out_slice, out_elem);
                *out_elem = type_inner(&l->st->types, inner);
                *out_slice = header;
                return true;
            }
            if (kind == TK_ARRAY) {
                uint32_t aid = type_payload(&l->st->types, inner);
                Type elem = l->st->types.arrays.data[aid].elem;
                Type slice_ty = types_intern_slice(&l->st->types, elem);
                Place slice_tmp = l_alloc_place(l, slice_ty);
                MirInst ps = {0};
                ps.op = MIR_PTR_SLICE;
                ps.u.ptr_slice.dst = slice_tmp;
                ps.u.ptr_slice.ptr = tp;
                ps.u.ptr_slice.len = l->st->types.arrays.data[aid].len;
                l_emit(l, ps);
                *out_slice = slice_tmp;
                *out_elem = elem;
                return true;
            }
            break;
        }
        default:
            break;
    }
    Buf tb;
    buf_init(&tb, 64);
    diag_set(l->st->diag, "TYPE_MISMATCH", target->span,
             "cannot index into `%s`", types_name_cstr(&l->st->types, tty, &tb));
    buf_free(&tb);
    return false;
}

static bool lower_index(Lowerer *l, const Expr *target, const Expr *index,
                        Type expected, Span span, Place *out_p, Type *out_ty) {
    Place sp;
    Type elem_ty;
    if (!lower_slice_target(l, target, &sp, &elem_ty)) return false;
    Place idx_p;
    Type got;
    if (!l_lower_expr(l, index, TY_USIZE, &idx_p, &got)) return false;
    Place dst = l_alloc_place(l, elem_ty);
    MirInst inst = {0};
    inst.op = MIR_SLICE_INDEX;
    inst.span = span;
    inst.u.elem_op.a = dst;
    inst.u.elem_op.b = sp;
    inst.u.elem_op.c = idx_p;
    inst.u.elem_op.elem_size = types_width(&l->st->types, elem_ty);
    l_emit(l, inst);
    return l_wrap_if_needed(l, dst, elem_ty, expected, span, out_p, out_ty);
}

static bool lower_slice(Lowerer *l, const Expr *target, const Expr *start, const Expr *end,
                        bool is_mut, Type expected, Span span, Place *out_p, Type *out_ty) {
    Place sp;
    Type elem_ty;
    if (!lower_slice_target(l, target, &sp, &elem_ty)) return false;
    Type slice_ty = is_mut ? types_intern_mut_slice(&l->st->types, elem_ty)
                           : types_intern_slice(&l->st->types, elem_ty);
    uint32_t esz = types_width(&l->st->types, elem_ty);
    Place start_p;
    if (start) {
        Type got;
        if (!l_lower_expr(l, start, TY_USIZE, &start_p, &got)) return false;
    } else {
        start_p = l_alloc_place(l, TY_USIZE);
        MirInst st = {0};
        st.op = MIR_STORE;
        st.sub0 = INT_USIZE;
        st.u.store.place = start_p;
        st.u.store.val = 0;
        l_emit(l, st);
    }
    Place end_p;
    if (end) {
        Type got;
        if (!l_lower_expr(l, end, TY_USIZE, &end_p, &got)) return false;
    } else {
        end_p = l_alloc_place(l, TY_USIZE);
        MirInst sl = {0};
        sl.op = MIR_SLICE_LEN;
        sl.u.pair.dst = end_p;
        sl.u.pair.src = sp;
        l_emit(l, sl);
    }
    Place dst = l_alloc_place(l, slice_ty);
    MirInst inst = {0};
    inst.op = MIR_SUB_SLICE;
    inst.span = span;
    inst.u.sub_slice.dst = dst;
    inst.u.sub_slice.slice = sp;
    inst.u.sub_slice.start = start_p;
    inst.u.sub_slice.end = end_p;
    inst.u.sub_slice.elem_size = esz;
    l_emit(l, inst);
    return l_wrap_if_needed(l, dst, slice_ty, expected, span, out_p, out_ty);
}

static bool lower_diverging_fallback(Lowerer *l, Stmt *const *fb, uint32_t fcnt,
                                     bool has_bind, Text bind_name, Type err_ty, uint32_t src_off) {
    l_push_scope(l);
    if (has_bind) {
        Place ep = l_alloc_place(l, err_ty);
        MirInst cp = {0};
        cp.op = MIR_COPY;
        cp.u.pair.dst = ep;
        cp.u.pair.src = (Place){src_off, types_width(&l->st->types, err_ty)};
        l_emit(l, cp);
        if (!l_define_local(l, bind_name, (Local){ep, err_ty})) return false;
    }
    if (!l_lower_block(l, fb, fcnt)) return false;
    return l_pop_scope(l);
}

static bool lower_or_block(Lowerer *l, const Expr *inner, bool has_bind, Text bind,
                           Stmt *const *fb, uint32_t fcnt, Type expected, Span span,
                           Place *out_p, Type *out_ty) {
    Place vp;
    Type vty;
    if (!l_lower_take(l, inner, TYPE_NONE, &vp, &vty)) return false;
    Type opt_inner = type_unwrap_optional(&l->st->types, vty);
    if (opt_inner != TYPE_NONE) {
        Place is_some = l_alloc_place(l, TY_BOOL);
        MirInst is = {0};
        is.op = MIR_IS_SOME;
        is.u.pair.dst = is_some;
        is.u.pair.src = vp;
        l_emit(l, is);
        uint32_t some_bb = l_new_block(l);
        uint32_t none_bb = l_new_block(l);
        l_terminate(l, (Terminator){.kind = TERM_BRANCH, .place = is_some, .target = some_bb, .else_target = none_bb});
        l_switch_to(l, none_bb);
        if (!lower_diverging_fallback(l, fb, fcnt, false, bind, TYPE_NONE, 0)) return false;
        l_switch_to(l, some_bb);
        Place dst = l_alloc_place(l, opt_inner);
        MirInst us = {0};
        us.op = MIR_UNWRAP_SOME;
        us.u.unary_off.dst = dst;
        us.u.unary_off.src = vp;
        us.u.unary_off.offset = types_payload_offset(&l->st->types, vty);
        l_emit(l, us);
        return l_wrap_if_needed(l, dst, opt_inner, expected, span, out_p, out_ty);
    }
    if (type_kind(&l->st->types, vty) == TK_RESULT) {
        uint32_t rid = type_payload(&l->st->types, vty);
        Type ok_ty = l->st->types.results.data[rid].ok;
        Type err_ty = l->st->types.results.data[rid].err;
        uint32_t poff = l->st->types.results.data[rid].payload_offset;
        uint32_t err_bb = l_new_block(l);
        uint32_t ok_bb = l_new_block(l);
        l_terminate(l, (Terminator){.kind = TERM_BRANCH, .place = (Place){vp.offset, 1}, .target = err_bb, .else_target = ok_bb});
        l_switch_to(l, err_bb);
        if (!lower_diverging_fallback(l, fb, fcnt, has_bind, bind, err_ty, vp.offset + poff)) return false;
        l_switch_to(l, ok_bb);
        return unwrap_result_ok(l, vp, ok_ty, poff, expected, span, out_p, out_ty);
    }
    Buf tb;
    buf_init(&tb, 64);
    diag_set(l->st->diag, "TYPE_MISMATCH", inner->span,
             "`or` requires an optional or fallible value, found `%s`",
             types_name_cstr(&l->st->types, vty, &tb));
    buf_free(&tb);
    return false;
}

static bool lower_or_value(Lowerer *l, const Expr *inner, bool has_bind, Text bind,
                           const Expr *fb, Type expected, Span span, Place *out_p, Type *out_ty) {
    Place vp;
    Type vty;
    if (!l_lower_take(l, inner, TYPE_NONE, &vp, &vty)) return false;
    Type opt_inner = type_unwrap_optional(&l->st->types, vty);
    if (opt_inner != TYPE_NONE) {
        Place dst = l_alloc_place(l, opt_inner);
        Place is_some = l_alloc_place(l, TY_BOOL);
        MirInst is = {0};
        is.op = MIR_IS_SOME;
        is.u.pair.dst = is_some;
        is.u.pair.src = vp;
        l_emit(l, is);
        uint32_t some_bb = l_new_block(l);
        uint32_t none_bb = l_new_block(l);
        uint32_t join_bb = l_new_block(l);
        l_terminate(l, (Terminator){.kind = TERM_BRANCH, .place = is_some, .target = some_bb, .else_target = none_bb});

        l_switch_to(l, some_bb);
        MirInst us = {0};
        us.op = MIR_UNWRAP_SOME;
        us.u.unary_off.dst = dst;
        us.u.unary_off.src = vp;
        us.u.unary_off.offset = types_payload_offset(&l->st->types, vty);
        l_emit(l, us);
        l_terminate(l, (Terminator){.kind = TERM_GOTO, .target = join_bb});

        l_switch_to(l, none_bb);
        Place fbp;
        Type got;
        if (!l_lower_take(l, fb, opt_inner, &fbp, &got)) return false;
        if (dst.width > 0) {
            MirInst cp = {0};
            cp.op = MIR_COPY;
            cp.u.pair.dst = dst;
            cp.u.pair.src = fbp;
            l_emit(l, cp);
        }
        if (!l->terminated) l_terminate(l, (Terminator){.kind = TERM_GOTO, .target = join_bb});

        l_switch_to(l, join_bb);
        return l_wrap_if_needed(l, dst, opt_inner, expected, span, out_p, out_ty);
    }
    if (type_kind(&l->st->types, vty) == TK_RESULT) {
        uint32_t rid = type_payload(&l->st->types, vty);
        Type ok_ty = l->st->types.results.data[rid].ok;
        Type err_ty = l->st->types.results.data[rid].err;
        uint32_t poff = l->st->types.results.data[rid].payload_offset;
        Place dst = l_alloc_place(l, ok_ty);
        uint32_t err_bb = l_new_block(l);
        uint32_t ok_bb = l_new_block(l);
        uint32_t join_bb = l_new_block(l);
        l_terminate(l, (Terminator){.kind = TERM_BRANCH, .place = (Place){vp.offset, 1}, .target = err_bb, .else_target = ok_bb});

        l_switch_to(l, ok_bb);
        if (ok_ty != TY_VOID) {
            MirInst cp = {0};
            cp.op = MIR_COPY;
            cp.u.pair.dst = dst;
            cp.u.pair.src = (Place){vp.offset + poff, types_width(&l->st->types, ok_ty)};
            l_emit(l, cp);
        }
        l_terminate(l, (Terminator){.kind = TERM_GOTO, .target = join_bb});

        l_switch_to(l, err_bb);
        l_push_scope(l);
        if (has_bind) {
            Place ep = l_alloc_place(l, err_ty);
            MirInst cp = {0};
            cp.op = MIR_COPY;
            cp.u.pair.dst = ep;
            cp.u.pair.src = (Place){vp.offset + poff, types_width(&l->st->types, err_ty)};
            l_emit(l, cp);
            if (!l_define_local(l, bind, (Local){ep, err_ty})) return false;
        }
        Place fbp;
        Type got;
        if (!l_lower_take(l, fb, ok_ty, &fbp, &got)) return false;
        if (ok_ty != TY_VOID && !l->terminated) {
            MirInst cp = {0};
            cp.op = MIR_COPY;
            cp.u.pair.dst = dst;
            cp.u.pair.src = fbp;
            l_emit(l, cp);
        }
        if (!l_pop_scope(l)) return false;
        if (!l->terminated) l_terminate(l, (Terminator){.kind = TERM_GOTO, .target = join_bb});

        l_switch_to(l, join_bb);
        return l_wrap_if_needed(l, dst, ok_ty, expected, span, out_p, out_ty);
    }
    Buf tb;
    buf_init(&tb, 64);
    diag_set(l->st->diag, "TYPE_MISMATCH", inner->span,
             "`or` requires an optional or fallible value, found `%s`",
             types_name_cstr(&l->st->types, vty, &tb));
    buf_free(&tb);
    return false;
}

static bool lower_is(Lowerer *l, const Expr *scrut, const MatchPat *pats, uint32_t pcnt,
                     Type expected, Span span, Place *out_p, Type *out_ty) {
    Place sp;
    Type sty;
    if (!l_lower_expr(l, scrut, TYPE_NONE, &sp, &sty)) return false;
    Place cond;
    PatBinding bind = {0};
    if (!l_emit_pats_test(l, sp, sty, pats, pcnt, &cond, &bind)) return false;
    bool has_drop = false;
    FnId drop_fn = FN_NONE;
    if (!l_temporary_drop(l, scrut, sty, &has_drop, &drop_fn)) return false;
    if (has_drop) l_call_drop(l, drop_fn, sp, scrut->span);
    return l_wrap_if_needed(l, cond, TY_BOOL, expected, span, out_p, out_ty);
}

static bool lower_must(Lowerer *l, const Expr *expr, Type expected, Span span,
                       Place *out_p, Type *out_ty) {
    Place place;
    Type ty;
    if (!l_lower_take(l, expr, TYPE_NONE, &place, &ty)) return false;
    Type val_ty = TYPE_NONE;
    uint32_t poff = 0;
    if (type_kind(&l->st->types, ty) == TK_RESULT) {
        uint32_t rid = type_payload(&l->st->types, ty);
        val_ty = l->st->types.results.data[rid].ok;
        poff = l->st->types.results.data[rid].payload_offset;
    } else if (type_kind(&l->st->types, ty) == TK_OPTIONAL) {
        val_ty = type_inner(&l->st->types, ty);
        poff = types_payload_offset(&l->st->types, ty);
    } else {
        diag_set(l->st->diag, "TYPE_MISMATCH", span, "expected an optional or result");
        return false;
    }
    return unwrap_result_ok(l, place, val_ty, poff, expected, span, out_p, out_ty);
}

static bool lower_short_circuit(Lowerer *l, ExprBinOp op, const Expr *left, const Expr *right,
                                Type expected, Span span, Place *out_p, Type *out_ty) {
    Place lp;
    Type got;
    if (!l_lower_expr(l, left, TY_BOOL, &lp, &got)) return false;
    Place res = l_alloc_place(l, TY_BOOL);
    MirInst cp1 = {0};
    cp1.op = MIR_COPY;
    cp1.u.pair.dst = res;
    cp1.u.pair.src = lp;
    l_emit(l, cp1);
    uint32_t rhs_bb = l_new_block(l);
    uint32_t join_bb = l_new_block(l);
    uint32_t then_bb = (op == EB_AND) ? rhs_bb : join_bb;
    uint32_t else_bb = (op == EB_AND) ? join_bb : rhs_bb;
    l_terminate(l, (Terminator){.kind = TERM_BRANCH, .place = lp, .target = then_bb, .else_target = else_bb});
    l_switch_to(l, rhs_bb);
    Place rp;
    if (!l_lower_expr(l, right, TY_BOOL, &rp, &got)) return false;
    MirInst cp2 = {0};
    cp2.op = MIR_COPY;
    cp2.u.pair.dst = res;
    cp2.u.pair.src = rp;
    l_emit(l, cp2);
    l_terminate(l, (Terminator){.kind = TERM_GOTO, .target = join_bb});
    l_switch_to(l, join_bb);
    return l_wrap_if_needed(l, res, TY_BOOL, expected, span, out_p, out_ty);
}

/* Only scan literal arithmetic, stopping at the first type or nonliteral. */
static Type literal_hint(const Expr *expr, bool *only_literals) {
    if (expr->kind == EX_INT) return l_integer_hint(expr, TYPE_NONE);
    if (expr->kind != EX_BINARY || expr->u.binary.op >= EB_EQ) {
        *only_literals = false;
        return TYPE_NONE;
    }
    Type ty = literal_hint(expr->u.binary.left, only_literals);
    if (ty != TYPE_NONE || !*only_literals) return ty;
    return literal_hint(expr->u.binary.right, only_literals);
}

static Type operand_hint(const Expr *left, const Expr *right) {
    bool literals = true;
    Type ty = literal_hint(left, &literals);
    if (ty != TYPE_NONE || !literals) return ty;
    return literal_hint(right, &literals);
}

static bool lower_comparison(Lowerer *l, ExprBinOp op, const Expr *left, const Expr *right,
                             Type expected, Span span, Place *out_p, Type *out_ty) {
    Place lp;
    Type ty;
    Type hint = operand_hint(left, right);
    if (!l_lower_expr(l, left, hint, &lp, &ty)) return false;
    bool comparable = type_is_integer(ty) || ty == TY_BOOL || type_kind(&l->st->types, ty) == TK_ENUM;
    if (type_kind(&l->st->types, ty) == TK_STRUCT && (op == EB_EQ || op == EB_NE))
        comparable = l->st->types.structs.data[type_payload(&l->st->types, ty)].bit_word != TYPE_NONE;
    if (!comparable) {
        Buf tb;
        buf_init(&tb, 64);
        diag_set(l->st->diag, "TYPE_MISMATCH", left->span,
                 "cannot compare values of type `%s`", types_name_cstr(&l->st->types, ty, &tb));
        buf_free(&tb);
        return false;
    }
    Place rp;
    Type got;
    if (!l_lower_expr(l, right, ty, &rp, &got)) return false;
    Place dst = l_alloc_place(l, TY_BOOL);
    CmpOp cop = CMP_EQ;
    switch (op) {
        case EB_EQ: cop = CMP_EQ; break;
        case EB_NE: cop = CMP_NE; break;
        case EB_LT: cop = CMP_LT; break;
        case EB_LE: cop = CMP_LE; break;
        case EB_GT: cop = CMP_GT; break;
        case EB_GE: cop = CMP_GE; break;
        default: break;
    }
    MirInst cmp = {0};
    cmp.op = MIR_CMP;
    cmp.sub0 = (uint8_t)cop;
    cmp.u.bin.dst = dst;
    cmp.u.bin.left = lp;
    cmp.u.bin.right = rp;
    l_emit(l, cmp);
    return l_wrap_if_needed(l, dst, TY_BOOL, expected, span, out_p, out_ty);
}

bool l_lower_int_binary(Lowerer *l, BinOp op, const Expr *left, const Expr *right,
                        Type value_expected, Type expected, Span span, Place *out_p, Type *out_ty) {
    Type operand_ty = TYPE_NONE;
    if (value_expected != TYPE_NONE) {
        if (type_is_integer(value_expected)) {
            operand_ty = value_expected;
        } else {
            Buf tb;
            buf_init(&tb, 64);
            diag_set(l->st->diag, "TYPE_MISMATCH", span,
                     "expected `%s`, found arithmetic expression",
                     types_name_cstr(&l->st->types, value_expected, &tb));
            buf_free(&tb);
            return false;
        }
    }
    Place lp;
    Type ty;
    if (operand_ty == TYPE_NONE) operand_ty = operand_hint(left, right);
    if (!l_lower_expr(l, left, operand_ty, &lp, &ty)) return false;
    if (!type_is_integer(ty)) {
        Buf tb;
        buf_init(&tb, 64);
        diag_set(l->st->diag, "TYPE_MISMATCH", left->span,
                 "arithmetic requires integer operands, found `%s`",
                 types_name_cstr(&l->st->types, ty, &tb));
        buf_free(&tb);
        return false;
    }
    Place rp;
    Type got;
    if (!l_lower_expr(l, right, ty, &rp, &got)) return false;
    Place dst = l_alloc_place(l, ty);
    MirInst bi = {0};
    bi.op = MIR_BINARY;
    bi.sub0 = (uint8_t)op;
    bi.span = span;
    bi.u.bin.dst = dst;
    bi.u.bin.left = lp;
    bi.u.bin.right = rp;
    l_emit(l, bi);
    return l_wrap_if_needed(l, dst, ty, expected, span, out_p, out_ty);
}

/* The seed trusts the initializer length. This also covers [T; _]. */
static bool sequence_type(Lowerer *l, const TypeExpr *annotation, uint32_t count, Type *ty) {
    if (!annotation) return true;
    if (annotation->kind != TE_ARRAY)
        return ct_resolve_value_type(l->st, l->module_id, annotation, ty);
    Type elem;
    if (!ct_resolve_value_type(l->st, l->module_id, annotation->u.array.elem, &elem)) return false;
    *ty = types_intern_array(&l->st->types, elem, count);
    return true;
}

static bool lower_array_lit(Lowerer *l, Expr *const *elems, uint32_t count,
                            Type value_expected, Type expected, Span span,
                            Place *out_p, Type *out_ty) {
    Type elem_ty = TYPE_NONE;
    if (value_expected != TYPE_NONE) {
        TypeKind k = type_kind(&l->st->types, value_expected);
        if (k == TK_SLICE || k == TK_MUT_SLICE) elem_ty = type_inner(&l->st->types, value_expected);
        else if (k == TK_ARRAY) elem_ty = l->st->types.arrays.data[type_payload(&l->st->types, value_expected)].elem;
    }
    Place *vals = count > 0 ? ARENA_ARR(&l->st->scratch, Place, count) : NULL;
    for (uint32_t i = 0; i < count; i++) {
        if (elem_ty == TYPE_NONE) elem_ty = l_integer_hint(elems[i], TY_USIZE);
        Type got;
        if (!l_lower_take(l, elems[i], elem_ty, &vals[i], &got)) return false;
        if (elem_ty == TYPE_NONE) elem_ty = got;
    }
    if (elem_ty == TYPE_NONE) {
        diag_set(l->st->diag, "TYPE_MISMATCH", span,
                 "an empty array literal needs an expected slice type");
        return false;
    }
    uint32_t width = types_width(&l->st->types, elem_ty);
    if (value_expected != TYPE_NONE && type_kind(&l->st->types, value_expected) == TK_ARRAY) {
        Place dst = l_alloc_place(l, value_expected);
        for (uint32_t i = 0; i < count; i++) {
            if (width > 0) {
                MirInst cp = {0};
                cp.op = MIR_COPY;
                cp.u.pair.dst = (Place){dst.offset + i * width, width};
                cp.u.pair.src = vals[i];
                l_emit(l, cp);
            }
        }
        return l_wrap_if_needed(l, dst, value_expected, expected, span, out_p, out_ty);
    }
    uint32_t base = l_alloc_array(l, elem_ty, count);
    for (uint32_t i = 0; i < count; i++) {
        if (width > 0) {
            MirInst cp = {0};
            cp.op = MIR_COPY;
            cp.u.pair.dst = (Place){base + i * width, width};
            cp.u.pair.src = vals[i];
            l_emit(l, cp);
        }
    }
    Type slice_ty = (value_expected != TYPE_NONE && type_kind(&l->st->types, value_expected) == TK_MUT_SLICE)
                        ? types_intern_mut_slice(&l->st->types, elem_ty)
                        : types_intern_slice(&l->st->types, elem_ty);
    Place dst = l_alloc_place(l, slice_ty);
    MirInst fs = {0};
    fs.op = MIR_FRAME_SLICE;
    fs.u.frame_slice.dst = dst;
    fs.u.frame_slice.offset = base;
    fs.u.frame_slice.len = count;
    l_emit(l, fs);
    return l_wrap_if_needed(l, dst, slice_ty, expected, span, out_p, out_ty);
}

static bool lower_array_repeat(Lowerer *l, const Expr *expr,
                               Type value_expected, Type expected, Span span,
                               Place *out_p, Type *out_ty) {
    uint64_t count64 = 0;
    const Expr *value = expr->u.array_repeat.value;
    if (!ct_eval_usize(l->st, l->module_id, expr->u.array_repeat.len, &count64)) return false;
    uint32_t count = (uint32_t)count64;
    if (!sequence_type(l, expr->u.array_repeat.annotation, count, &value_expected)) return false;
    Type elem_ty = TYPE_NONE;
    if (value_expected != TYPE_NONE) {
        TypeKind k = type_kind(&l->st->types, value_expected);
        if (k == TK_SLICE || k == TK_MUT_SLICE) elem_ty = type_inner(&l->st->types, value_expected);
        else if (k == TK_ARRAY) elem_ty = l->st->types.arrays.data[type_payload(&l->st->types, value_expected)].elem;
    }
    if (elem_ty == TYPE_NONE) elem_ty = l_integer_hint(value, TY_USIZE);
    Place vp;
    if (!l_lower_take(l, value, elem_ty, &vp, &elem_ty)) return false;
    uint32_t width = types_width(&l->st->types, elem_ty);
    if (value_expected != TYPE_NONE &&
        (type_kind(&l->st->types, value_expected) == TK_SLICE ||
         type_kind(&l->st->types, value_expected) == TK_MUT_SLICE)) {
        uint32_t base = l_alloc_array(l, elem_ty, count);
        for (uint32_t i = 0; i < count; i++) {
            if (width > 0) {
                MirInst cp = {0};
                cp.op = MIR_COPY;
                cp.u.pair.dst = (Place){base + i * width, width};
                cp.u.pair.src = vp;
                l_emit(l, cp);
            }
        }
        Type slice_ty = (type_kind(&l->st->types, value_expected) == TK_MUT_SLICE)
                            ? types_intern_mut_slice(&l->st->types, elem_ty)
                            : types_intern_slice(&l->st->types, elem_ty);
        Place dst = l_alloc_place(l, slice_ty);
        MirInst fs = {0};
        fs.op = MIR_FRAME_SLICE;
        fs.u.frame_slice.dst = dst;
        fs.u.frame_slice.offset = base;
        fs.u.frame_slice.len = count;
        l_emit(l, fs);
        return l_wrap_if_needed(l, dst, slice_ty, expected, span, out_p, out_ty);
    }
    Type arr_ty = types_intern_array(&l->st->types, elem_ty, count);
    Place dst = l_alloc_place(l, arr_ty);
    for (uint32_t i = 0; i < count; i++) {
        if (width > 0) {
            MirInst cp = {0};
            cp.op = MIR_COPY;
            cp.u.pair.dst = (Place){dst.offset + i * width, width};
            cp.u.pair.src = vp;
            l_emit(l, cp);
        }
    }
    return l_wrap_if_needed(l, dst, arr_ty, expected, span, out_p, out_ty);
}

bool l_lower_expr(Lowerer *l, const Expr *expr, Type expected, Place *out_p, Type *out_ty) {
    if (expected == TY_ANY) {
        Type hint = l_integer_hint(expr, TY_USIZE);
        Place p;
        Type ty;
        if (!l_lower_expr(l, expr, hint, &p, &ty)) return false;
        return l_wrap_if_needed(l, p, ty, expected, expr->span, out_p, out_ty);
    }
    Type value_expected = expected;
    if (expected != TYPE_NONE) {
        Type opt_in = type_unwrap_optional(&l->st->types, expected);
        if (opt_in != TYPE_NONE) {
            value_expected = opt_in;
        } else if (type_kind(&l->st->types, expected) == TK_RESULT) {
            value_expected = l->st->types.results.data[type_payload(&l->st->types, expected)].ok;
        }
    }

    switch (expr->kind) {
        case EX_NONE:
            return lower_none(l, expected, expr->span, out_p, out_ty);
        case EX_BOOL: {
            Place p = l_alloc_place(l, TY_BOOL);
            MirInst inst = {0};
            inst.op = MIR_STORE_BOOL;
            inst.sub0 = expr->u.bool_val ? 1u : 0u;
            inst.u.store.place = p;
            l_emit(l, inst);
            return l_wrap_if_needed(l, p, TY_BOOL, expected, expr->span, out_p, out_ty);
        }
        case EX_BYTE: {
            Place p = l_alloc_place(l, TY_U8);
            MirInst inst = {0};
            inst.op = MIR_STORE;
            inst.sub0 = INT_U8;
            inst.u.store.place = p;
            inst.u.store.val = expr->u.byte_val;
            l_emit(l, inst);
            return l_wrap_if_needed(l, p, TY_U8, expected, expr->span, out_p, out_ty);
        }
        case EX_CHAR: {
            Place p = l_alloc_place(l, TY_U32);
            MirInst inst = {0};
            inst.op = MIR_STORE;
            inst.sub0 = INT_U32;
            inst.u.store.place = p;
            inst.u.store.val = expr->u.char_val;
            l_emit(l, inst);
            return l_wrap_if_needed(l, p, TY_U32, expected, expr->span, out_p, out_ty);
        }
        case EX_TUPLE:
            return lower_tuple(l, expr->u.list.elems, expr->u.list.count, value_expected, expected,
                               expr->span, out_p, out_ty);
        case EX_INT:
            return lower_integer(l, expr->u.text, value_expected, expected, out_p, out_ty);
        case EX_STRING:
            return lower_string(l, expr->u.text, expected, out_p, out_ty);
        case EX_VAR: {
            Text name = expr->u.text;
            Sym nsym = intern_str(&l->st->intern, name.text.ptr, name.text.len);
            Local loc;
            if (!l_lookup_local(l, nsym, &loc)) {
                Type cty;
                const uint8_t *bytes;
                uint32_t blen;
                if (state_lookup_comptime(l->st, nsym, &cty, &bytes, &blen)) {
                    Place p = l_emit_const_bytes(l, cty, bytes, blen);
                    return l_wrap_if_needed(l, p, cty, expected, name.span, out_p, out_ty);
                }
                bool found_c = false;
                if (!ct_resolve_const(l->st, l->module_id, nsym, &found_c, &cty, &bytes, &blen)) {
                    return false;
                }
                if (found_c) {
                    Place p = l_emit_const_bytes(l, cty, bytes, blen);
                    return l_wrap_if_needed(l, p, cty, expected, name.span, out_p, out_ty);
                }
                const FnSigEntry *fe = mod_find_sig(&l->st->modules.data[l->module_id], nsym);
                if (fe) {
                    return l_lower_fun_value(l, &fe->sig, expected, name.span, out_p, out_ty);
                }
            }
            if (!l_lookup_local_checked(l, name, &loc)) return false;
            return l_wrap_if_needed(l, loc.place, loc.ty, expected, name.span, out_p, out_ty);
        }
        case EX_STRUCT_INIT:
            return lower_struct_init(l, expr->u.struct_init.name, expr->u.struct_init.type_args,
                                     expr->u.struct_init.type_arg_count, expr->u.struct_init.fields,
                                     expr->u.struct_init.field_count, expected, expr->span, out_p, out_ty);
        case EX_ARRAY_LIT:
            if (!sequence_type(l, expr->u.list.annotation, expr->u.list.count, &value_expected)) return false;
            return lower_array_lit(l, expr->u.list.elems, expr->u.list.count, value_expected,
                                   expected, expr->span, out_p, out_ty);
        case EX_ARRAY_REPEAT:
            return lower_array_repeat(l, expr, value_expected, expected, expr->span, out_p, out_ty);
        case EX_COMPTIME: {
            Type cty;
            Buf bytes;
            buf_init(&bytes, 64);
            bool ok = ct_eval_expr(l->st, l->module_id, expr->u.unary, value_expected, &cty, &bytes);
            if (!ok) { buf_free(&bytes); return false; }
            Place p = l_emit_const_bytes(l, cty, bytes.data, (uint32_t)bytes.len);
            buf_free(&bytes);
            return l_wrap_if_needed(l, p, cty, expected, expr->span, out_p, out_ty);
        }
        case EX_NOT: {
            Place src;
            Type got;
            if (!l_lower_expr(l, expr->u.unary, TY_BOOL, &src, &got)) return false;
            Place dst = l_alloc_place(l, TY_BOOL);
            MirInst inst = {0};
            inst.op = MIR_NOT;
            inst.u.pair.dst = dst;
            inst.u.pair.src = src;
            l_emit(l, inst);
            return l_wrap_if_needed(l, dst, TY_BOOL, expected, expr->span, out_p, out_ty);
        }
        case EX_DEREF: {
            Place ptr;
            Type ty;
            if (!l_lower_expr(l, expr->u.unary, TYPE_NONE, &ptr, &ty)) return false;
            if (type_kind(&l->st->types, ty) != TK_MUT_REF) {
                diag_set(l->st->diag, "TYPE_MISMATCH", expr->span, "cannot dereference non-reference");
                return false;
            }
            Type inner = type_inner(&l->st->types, ty);
            Place dst = l_alloc_place(l, inner);
            MirInst lp = {0};
            lp.op = MIR_LOAD_PTR;
            lp.u.unary_off.dst = dst;
            lp.u.unary_off.src = ptr;
            lp.u.unary_off.offset = 0;
            l_emit(l, lp);
            return l_wrap_if_needed(l, dst, inner, expected, expr->span, out_p, out_ty);
        }
        case EX_BORROW:
            return lower_borrow(l, expr->u.text, expected, expr->span, out_p, out_ty);
        case EX_BORROW_MUT:
            return lower_borrow_mut(l, expr->u.text, expected, expr->span, out_p, out_ty);
        case EX_BORROW_FIELD:
            return lower_borrow_field(l, expr->u.borrow_field.base, expr->u.borrow_field.field,
                                      expr->u.borrow_field.is_mut, expected, expr->span, out_p, out_ty);
        case EX_BORROW_INDEX:
            return lower_borrow_index(l, expr->u.borrow_index.target, expr->u.borrow_index.index,
                                      expr->u.borrow_index.is_mut, expected, expr->span, out_p, out_ty);
        case EX_MUST:
            return lower_must(l, expr->u.unary, expected, expr->span, out_p, out_ty);
        case EX_TRY:
            return lower_try(l, expr->u.unary, expected, expr->span, out_p, out_ty);
        case EX_CAST:
            return lower_cast(l, expr->u.cast.ty, expr->u.cast.value, expected, expr->span, out_p, out_ty);
        case EX_FIELD:
            return l_lower_field(l, expr->u.field.target, expr->u.field.field, expected, expr->span, out_p, out_ty);
        case EX_QUAL_CALL:
            return l_lower_qualified_call(l, expr->u.qual_call.target, expr->u.qual_call.member,
                                          expr->u.qual_call.type_args, expr->u.qual_call.type_arg_count,
                                          expr->u.qual_call.args, expr->u.qual_call.arg_count,
                                          expected, expr->span, out_p, out_ty);
        case EX_INDEX:
            return lower_index(l, expr->u.index.target, expr->u.index.index, expected, expr->span, out_p, out_ty);
        case EX_SLICE:
            return lower_slice(l, expr->u.slice.target, expr->u.slice.start, expr->u.slice.end,
                               expr->u.slice.is_mut, expected, expr->span, out_p, out_ty);
        case EX_OR_BLOCK:
            return lower_or_block(l, expr->u.or_block.expr, expr->u.or_block.has_binding,
                                  expr->u.or_block.binding, expr->u.or_block.stmts,
                                  expr->u.or_block.stmt_count, expected, expr->span, out_p, out_ty);
        case EX_OR_VALUE:
            return lower_or_value(l, expr->u.or_value.expr, expr->u.or_value.has_binding,
                                  expr->u.or_value.binding, expr->u.or_value.fallback,
                                  expected, expr->span, out_p, out_ty);
        case EX_IS:
            return lower_is(l, expr->u.is_expr.scrutinee, expr->u.is_expr.pats,
                            expr->u.is_expr.pat_count, expected, expr->span, out_p, out_ty);
        case EX_BINARY: {
            ExprBinOp op = expr->u.binary.op;
            if (op == EB_AND || op == EB_OR) {
                return lower_short_circuit(l, op, expr->u.binary.left, expr->u.binary.right,
                                           expected, expr->span, out_p, out_ty);
            }
            if (op >= EB_EQ && op <= EB_GE) {
                return lower_comparison(l, op, expr->u.binary.left, expr->u.binary.right,
                                        expected, expr->span, out_p, out_ty);
            }
            BinOp bop = BIN_ADD;
            switch (op) {
                case EB_ADD: bop = BIN_ADD; break;
                case EB_SUB: bop = BIN_SUB; break;
                case EB_MUL: bop = BIN_MUL; break;
                case EB_DIV: bop = BIN_DIV; break;
                case EB_REM: bop = BIN_REM; break;
                case EB_BITAND: bop = BIN_BITAND; break;
                case EB_BITXOR: bop = BIN_BITXOR; break;
                case EB_BITOR: bop = BIN_BITOR; break;
                case EB_SHL: bop = BIN_SHL; break;
                case EB_SHR: bop = BIN_SHR; break;
                default: break;
            }
            return l_lower_int_binary(l, bop, expr->u.binary.left, expr->u.binary.right,
                                      value_expected, expected, expr->span, out_p, out_ty);
        }
        case EX_CALL:
            return l_lower_expr_call(l, expr->u.call.callee, expr->u.call.type_args,
                                     expr->u.call.type_arg_count, expr->u.call.args,
                                     expr->u.call.arg_count, value_expected, expected,
                                     expr->span, out_p, out_ty);
        case EX_CLOSURE:
            return l_lower_closure(l, expr->u.closure.params, expr->u.closure.param_count,
                                   expr->u.closure.ret, expr->u.closure.is_block,
                                   expr->u.closure.body_expr, expr->u.closure.body_stmts,
                                   expr->u.closure.body_stmt_count, expected, expr->span, out_p, out_ty);
        case EX_VALUE_CALL:
            return l_lower_value_call(l, expr->u.value_call.callee, expr->u.value_call.args,
                                      expr->u.value_call.arg_count, expected, expr->span, out_p, out_ty);
    }
    return false;
}
