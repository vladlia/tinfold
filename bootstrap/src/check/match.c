#include "check.h"

static bool unknown_variant_err(CompileState *st, const char *label, Str tname, Text vname) {
    diag_set(st->diag, "UNKNOWN_VARIANT", vname.span, "%s `%.*s` has no variant `%.*s`",
             label, (int)tname.len, tname.ptr, (int)vname.text.len, vname.text.ptr);
    return false;
}

static bool parse_pat_int(const Lowerer *l, Type scrut_ty, PatLiteral lit, uint64_t *out) {
    switch (lit.kind) {
        case PAT_LIT_INT:
            return parse_integer_lit(scrut_ty, lit.u.text, out, l->st->diag);
        case PAT_LIT_BYTE:
            if (scrut_ty == TY_U8) { *out = lit.u.byte_val; return true; }
            {
                Buf b; buf_init(&b, 32);
                diag_set(l->st->diag, "TYPE_MISMATCH", lit.span, "byte literal pattern requires `u8`, found `%s`",
                         types_name_cstr(&l->st->types, scrut_ty, &b));
                buf_free(&b);
                return false;
            }
        case PAT_LIT_CHAR:
            *out = lit.u.char_val;
            return true;
        case PAT_LIT_BOOL: {
            Buf b; buf_init(&b, 32);
            diag_set(l->st->diag, "TYPE_MISMATCH", lit.span, "expected `%s` pattern, found `bool`",
                     types_name_cstr(&l->st->types, scrut_ty, &b));
            buf_free(&b);
            return false;
        }
    }
    return false;
}

static void emit_any_pat_test(Lowerer *l, Place scrut_p, Type payload_ty, bool has_bind, Text bind, Place *out_cond, PatBinding *out_bind) {
    uint64_t tag = types_any_tag(&l->st->types, payload_ty);
    Place dp = l_alloc_place(l, TY_USIZE);
    MirInst st = {.op = MIR_STORE, .sub0 = INT_USIZE};
    st.u.store.place = dp;
    st.u.store.val = tag;
    l_emit(l, st);
    Place cond = l_alloc_place(l, TY_BOOL);
    MirInst cmp = {.op = MIR_CMP, .sub0 = CMP_EQ};
    cmp.u.bin.dst = cond;
    cmp.u.bin.left = (Place){scrut_p.offset, 8};
    cmp.u.bin.right = dp;
    l_emit(l, cmp);
    *out_cond = cond;
    if (has_bind) {
        *out_bind = (PatBinding){true, bind, payload_ty, EXT_LOAD_ANY_PTR, scrut_p.offset + ANY_PTR_OFFSET, {0, 0}};
    }
}

static bool emit_variant_pat_test(Lowerer *l, Place scrut_p, Type scrut_ty, Text vname, bool has_bind, Text bind, Place *out_cond, PatBinding *out_bind) {
    TypeKind k = type_kind(&l->st->types, scrut_ty);
    if (scrut_ty == TY_ANY) {
        TypeExpr te = {.kind = TE_NAMED, .span = vname.span};
        te.u.named = vname;
        Type pty = TYPE_NONE;
        if (!ct_resolve_value_type(l->st, l->module_id, &te, &pty)) return false;
        emit_any_pat_test(l, scrut_p, pty, has_bind, bind, out_cond, out_bind);
        return true;
    }
    if (k == TK_ENUM) {
        uint32_t eid = type_payload(&l->st->types, scrut_ty);
        if (!ct_ensure_enum_resolved(l->st, eid)) return false;
        const EnumDef *def = &l->st->types.enums.data[eid];
        Sym vsym = intern_str(&l->st->intern, vname.text.ptr, vname.text.len);
        int32_t vi = enum_find_variant(def, vsym);
        if (vi < 0) return unknown_variant_err(l->st, "enum", intern_get(&l->st->intern, def->name), vname);
        Type tag = def->tag_type;
        IntType repr = def->repr;
        uint64_t val = def->variants[vi].value;
        Type pty = def->variants[vi].payload;
        uint32_t poff = def->payload_offset;

        Place dp = l_alloc_place(l, tag);
        MirInst st = {.op = MIR_STORE, .sub0 = (uint8_t)repr};
        st.u.store.place = dp;
        st.u.store.val = val;
        l_emit(l, st);
        Place cond = l_alloc_place(l, TY_BOOL);
        MirInst cmp = {.op = MIR_CMP, .sub0 = CMP_EQ};
        cmp.u.bin.dst = cond;
        cmp.u.bin.left = (Place){scrut_p.offset, dp.width};
        cmp.u.bin.right = dp;
        l_emit(l, cmp);
        *out_cond = cond;
        if (has_bind && pty != TYPE_NONE) {
            *out_bind = (PatBinding){true, bind, pty, EXT_COPY_OFFSET, scrut_p.offset + poff, {0, 0}};
        }
        return true;
    }
    if (k == TK_ERROR) {
        uint32_t eid = type_payload(&l->st->types, scrut_ty);
        const ErrorDef *def = &l->st->types.errors.data[eid];
        Sym vsym = intern_str(&l->st->intern, vname.text.ptr, vname.text.len);
        int32_t vi = error_find_variant(def, vsym);
        if (vi < 0) return unknown_variant_err(l->st, "error", intern_get(&l->st->intern, def->name), vname);
        Place dp = l_alloc_place(l, TY_U16);
        MirInst st = {.op = MIR_STORE, .sub0 = INT_U16};
        st.u.store.place = dp;
        st.u.store.val = (uint64_t)vi;
        l_emit(l, st);
        Place cond = l_alloc_place(l, TY_BOOL);
        MirInst cmp = {.op = MIR_CMP, .sub0 = CMP_EQ};
        cmp.u.bin.dst = cond;
        cmp.u.bin.left = scrut_p;
        cmp.u.bin.right = dp;
        l_emit(l, cmp);
        *out_cond = cond;
        return true;
    }
    if (k == TK_OPTIONAL) {
        Type inner = type_inner(&l->st->types, scrut_ty);
        uint32_t poff = types_payload_offset(&l->st->types, scrut_ty);
        if (str_eq_cstr(vname.text, NAME_OPTIONAL_SOME)) {
            Place cond = l_alloc_place(l, TY_BOOL);
            MirInst is = {.op = MIR_IS_SOME};
            is.u.pair.dst = cond;
            is.u.pair.src = scrut_p;
            l_emit(l, is);
            *out_cond = cond;
            if (has_bind) {
                *out_bind = (PatBinding){true, bind, inner, EXT_UNWRAP_SOME, poff, scrut_p};
            }
            return true;
        }
        if (str_eq_cstr(vname.text, NAME_OPTIONAL_NONE)) {
            Place is_s = l_alloc_place(l, TY_BOOL);
            MirInst is = {.op = MIR_IS_SOME};
            is.u.pair.dst = is_s;
            is.u.pair.src = scrut_p;
            l_emit(l, is);
            Place cond = l_alloc_place(l, TY_BOOL);
            MirInst nt = {.op = MIR_NOT};
            nt.u.pair.dst = cond;
            nt.u.pair.src = is_s;
            l_emit(l, nt);
            *out_cond = cond;
            return true;
        }
        Buf b; buf_init(&b, 32);
        Str tn = str_from_cstr(types_name_cstr(&l->st->types, scrut_ty, &b));
        unknown_variant_err(l->st, "optional", tn, vname);
        buf_free(&b);
        return false;
    }
    if (k == TK_RESULT) {
        ResultDef rd = l->st->types.results.data[type_payload(&l->st->types, scrut_ty)];
        uint8_t tag_val = 0;
        Type pty = TYPE_NONE;
        if (str_eq_cstr(vname.text, NAME_RESULT_OK)) { tag_val = 0; pty = rd.ok; }
        else if (str_eq_cstr(vname.text, NAME_RESULT_ERR)) { tag_val = 1; pty = rd.err; }
        else {
            Buf b; buf_init(&b, 32);
            Str tn = str_from_cstr(types_name_cstr(&l->st->types, scrut_ty, &b));
            unknown_variant_err(l->st, "result", tn, vname);
            buf_free(&b);
            return false;
        }
        Place dp = l_alloc_place(l, TY_U8);
        MirInst st = {.op = MIR_STORE, .sub0 = INT_U8};
        st.u.store.place = dp;
        st.u.store.val = tag_val;
        l_emit(l, st);
        Place cond = l_alloc_place(l, TY_BOOL);
        MirInst cmp = {.op = MIR_CMP, .sub0 = CMP_EQ};
        cmp.u.bin.dst = cond;
        cmp.u.bin.left = (Place){scrut_p.offset, 1};
        cmp.u.bin.right = dp;
        l_emit(l, cmp);
        *out_cond = cond;
        if (has_bind && pty != TY_VOID) {
            *out_bind = (PatBinding){true, bind, pty, EXT_COPY_OFFSET, scrut_p.offset + rd.payload_offset, {0, 0}};
        }
        return true;
    }
    Buf b; buf_init(&b, 32);
    diag_set(l->st->diag, "TYPE_MISMATCH", vname.span, "cannot match on `%s`",
             types_name_cstr(&l->st->types, scrut_ty, &b));
    buf_free(&b);
    return false;
}

static bool emit_pat_test(Lowerer *l, Place scrut_p, Type scrut_ty, const MatchPat *pat, Place *out_cond, PatBinding *out_bind) {
    memset(out_bind, 0, sizeof(*out_bind));
    switch (pat->kind) {
        case MP_WILDCARD: {
            Place cond = l_alloc_place(l, TY_BOOL);
            MirInst sb = {.op = MIR_STORE_BOOL, .sub0 = 1};
            sb.u.store.place = cond;
            l_emit(l, sb);
            *out_cond = cond;
            return true;
        }
        case MP_LITERAL: {
            PatLiteral lit = pat->u.lit;
            if (scrut_ty == TY_BOOL) {
                if (lit.kind != PAT_LIT_BOOL) {
                    diag_set(l->st->diag, "TYPE_MISMATCH", lit.span, "expected `bool` pattern");
                    return false;
                }
                Place lp = l_alloc_place(l, TY_BOOL);
                MirInst sb = {.op = MIR_STORE_BOOL, .sub0 = lit.u.bool_val ? 1 : 0};
                sb.u.store.place = lp;
                l_emit(l, sb);
                Place cond = l_alloc_place(l, TY_BOOL);
                MirInst cmp = {.op = MIR_CMP, .sub0 = CMP_EQ};
                cmp.u.bin.dst = cond;
                cmp.u.bin.left = scrut_p;
                cmp.u.bin.right = lp;
                l_emit(l, cmp);
                *out_cond = cond;
                return true;
            }
            IntType it;
            if (!type_to_int_type(scrut_ty, &it)) {
                Buf b; buf_init(&b, 32);
                diag_set(l->st->diag, "TYPE_MISMATCH", lit.span, "cannot match literal against `%s`",
                         types_name_cstr(&l->st->types, scrut_ty, &b));
                buf_free(&b);
                return false;
            }
            uint64_t val = 0;
            if (!parse_pat_int(l, scrut_ty, lit, &val)) return false;
            Place lp = l_alloc_place(l, scrut_ty);
            MirInst st = {.op = MIR_STORE, .sub0 = (uint8_t)it};
            st.u.store.place = lp;
            st.u.store.val = val;
            l_emit(l, st);
            Place cond = l_alloc_place(l, TY_BOOL);
            MirInst cmp = {.op = MIR_CMP, .sub0 = CMP_EQ};
            cmp.u.bin.dst = cond;
            cmp.u.bin.left = scrut_p;
            cmp.u.bin.right = lp;
            l_emit(l, cmp);
            *out_cond = cond;
            return true;
        }
        case MP_RANGE: {
            IntType it;
            if (!type_to_int_type(scrut_ty, &it)) {
                Buf b; buf_init(&b, 32);
                diag_set(l->st->diag, "TYPE_MISMATCH", pat->u.range.lo.span,
                         "range pattern requires an integer type, found `%s`",
                         types_name_cstr(&l->st->types, scrut_ty, &b));
                buf_free(&b);
                return false;
            }
            uint64_t lov = 0, hiv = 0;
            if (!parse_pat_int(l, scrut_ty, pat->u.range.lo, &lov)) return false;
            if (!parse_pat_int(l, scrut_ty, pat->u.range.hi, &hiv)) return false;
            Place lop = l_alloc_place(l, scrut_ty);
            MirInst st1 = {.op = MIR_STORE, .sub0 = (uint8_t)it};
            st1.u.store.place = lop;
            st1.u.store.val = lov;
            l_emit(l, st1);
            Place gep = l_alloc_place(l, TY_BOOL);
            MirInst c1 = {.op = MIR_CMP, .sub0 = CMP_GE};
            c1.u.bin.dst = gep;
            c1.u.bin.left = scrut_p;
            c1.u.bin.right = lop;
            l_emit(l, c1);
            Place res = l_alloc_place(l, TY_BOOL);
            MirInst cp = {.op = MIR_COPY};
            cp.u.pair.dst = res;
            cp.u.pair.src = gep;
            l_emit(l, cp);
            uint32_t hi_bb = l_new_block(l);
            uint32_t done_bb = l_new_block(l);
            l_terminate(l, (Terminator){TERM_BRANCH, false, gep, hi_bb, done_bb});
            l_switch_to(l, hi_bb);
            Place hip = l_alloc_place(l, scrut_ty);
            MirInst st2 = {.op = MIR_STORE, .sub0 = (uint8_t)it};
            st2.u.store.place = hip;
            st2.u.store.val = hiv;
            l_emit(l, st2);
            MirInst c2 = {.op = MIR_CMP, .sub0 = pat->u.range.inclusive ? CMP_LE : CMP_LT};
            c2.u.bin.dst = res;
            c2.u.bin.left = scrut_p;
            c2.u.bin.right = hip;
            l_emit(l, c2);
            l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, done_bb, 0});
            l_switch_to(l, done_bb);
            *out_cond = res;
            return true;
        }
        case MP_TYPE: {
            if (scrut_ty != TY_ANY) {
                Buf b; buf_init(&b, 32);
                diag_set(l->st->diag, "TYPE_MISMATCH", pat->span, "type pattern requires `any`, found `%s`",
                         types_name_cstr(&l->st->types, scrut_ty, &b));
                buf_free(&b);
                return false;
            }
            Type pty = TYPE_NONE;
            if (!ct_resolve_value_type(l->st, l->module_id, pat->u.ty.ty, &pty)) return false;
            emit_any_pat_test(l, scrut_p, pty, pat->u.ty.has_binding, pat->u.ty.binding, out_cond, out_bind);
            return true;
        }
        case MP_VARIANT:
            return emit_variant_pat_test(l, scrut_p, scrut_ty, pat->u.variant.variant_name,
                                         pat->u.variant.has_binding, pat->u.variant.binding, out_cond, out_bind);
    }
    return false;
}

bool l_emit_pats_test(Lowerer *l, Place scrut_p, Type scrut_ty, const MatchPat *pats, uint32_t pat_count, Place *out_cond, PatBinding *out_bind) {
    if (pat_count == 1) return emit_pat_test(l, scrut_p, scrut_ty, &pats[0], out_cond, out_bind);
    memset(out_bind, 0, sizeof(*out_bind));
    Place res = l_alloc_place(l, TY_BOOL);
    uint32_t done_bb = l_new_block(l);
    for (uint32_t i = 0; i < pat_count; i++) {
        Place pc;
        PatBinding dummy;
        if (!emit_pat_test(l, scrut_p, scrut_ty, &pats[i], &pc, &dummy)) return false;
        MirInst cp = {.op = MIR_COPY};
        cp.u.pair.dst = res;
        cp.u.pair.src = pc;
        l_emit(l, cp);
        if (i + 1 == pat_count) {
            l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, done_bb, 0});
        } else {
            uint32_t next_bb = l_new_block(l);
            l_terminate(l, (Terminator){TERM_BRANCH, false, pc, done_bb, next_bb});
            l_switch_to(l, next_bb);
        }
    }
    l_switch_to(l, done_bb);
    *out_cond = res;
    return true;
}

static bool resolve_pat_binding(Lowerer *l, Place scrut_p, Type scrut_ty, const MatchPat *pat, PatBinding *out) {
    memset(out, 0, sizeof(*out));
    if (pat->kind == MP_TYPE) {
        Type pty = TYPE_NONE;
        if (!ct_resolve_value_type(l->st, l->module_id, pat->u.ty.ty, &pty)) return false;
        if (pat->u.ty.has_binding) {
            *out = (PatBinding){true, pat->u.ty.binding, pty, EXT_LOAD_ANY_PTR, scrut_p.offset + ANY_PTR_OFFSET, {0, 0}};
        }
        return true;
    }
    if (pat->kind != MP_VARIANT || !pat->u.variant.has_binding) return true;
    Text vname = pat->u.variant.variant_name;
    Text bind = pat->u.variant.binding;
    TypeKind k = type_kind(&l->st->types, scrut_ty);
    if (scrut_ty == TY_ANY) {
        TypeExpr te = {.kind = TE_NAMED, .span = vname.span};
        te.u.named = vname;
        Type pty = TYPE_NONE;
        if (!ct_resolve_value_type(l->st, l->module_id, &te, &pty)) return false;
        *out = (PatBinding){true, bind, pty, EXT_LOAD_ANY_PTR, scrut_p.offset + ANY_PTR_OFFSET, {0, 0}};
        return true;
    }
    if (k == TK_ENUM) {
        uint32_t eid = type_payload(&l->st->types, scrut_ty);
        const EnumDef *def = &l->st->types.enums.data[eid];
        Sym vsym = intern_str(&l->st->intern, vname.text.ptr, vname.text.len);
        int32_t vi = enum_find_variant(def, vsym);
        if (vi >= 0 && def->variants[vi].payload != TYPE_NONE) {
            *out = (PatBinding){true, bind, def->variants[vi].payload, EXT_COPY_OFFSET, scrut_p.offset + def->payload_offset, {0, 0}};
        }
        return true;
    }
    if (k == TK_OPTIONAL && str_eq_cstr(vname.text, NAME_OPTIONAL_SOME)) {
        Type inner = type_inner(&l->st->types, scrut_ty);
        uint32_t poff = types_payload_offset(&l->st->types, scrut_ty);
        *out = (PatBinding){true, bind, inner, EXT_UNWRAP_SOME, poff, scrut_p};
        return true;
    }
    if (k == TK_RESULT) {
        ResultDef rd = l->st->types.results.data[type_payload(&l->st->types, scrut_ty)];
        Type pty = str_eq_cstr(vname.text, NAME_RESULT_OK) ? rd.ok
                 : str_eq_cstr(vname.text, NAME_RESULT_ERR) ? rd.err : TY_VOID;
        if (pty != TY_VOID) {
            *out = (PatBinding){true, bind, pty, EXT_COPY_OFFSET, scrut_p.offset + rd.payload_offset, {0, 0}};
        }
        return true;
    }
    return true;
}

bool l_bind_pattern_fields(Lowerer *l, Place place, Type ty, const MatchPat *pats, uint32_t pat_count) {
    if (pat_count != 1 || pats[0].kind != MP_VARIANT || pats[0].u.variant.field_count == 0) return true;
    uint32_t eid = type_payload(&l->st->types, ty);
    const EnumDef *def = &l->st->types.enums.data[eid];
    Sym vsym = intern_str(&l->st->intern, pats[0].u.variant.variant_name.text.ptr,
                          pats[0].u.variant.variant_name.text.len);
    int32_t vi = enum_find_variant(def, vsym);
    Type pty = def->variants[vi].payload;
    uint32_t sid = type_payload(&l->st->types, pty);
    uint32_t base = place.offset + def->payload_offset;
    for (uint32_t i = 0; i < pats[0].u.variant.field_count; i++) {
        NamePair np = pats[0].u.variant.fields[i];
        Sym fsym = intern_str(&l->st->intern, np.field.text.ptr, np.field.text.len);
        int32_t fi = struct_find_field(&l->st->types.structs.data[sid], fsym);
        StructFieldDef f = l->st->types.structs.data[sid].fields[fi];
        PatBinding b = {true, np.binding, f.ty, EXT_COPY_OFFSET, base + f.offset, {0, 0}};
        if (!l_emit_bind_payload(l, b)) return false;
    }
    return true;
}

bool l_emit_bind_payload(Lowerer *l, PatBinding bind) {
    Place bp = l_alloc_place(l, bind.payload_ty);
    switch (bind.kind) {
        case EXT_COPY_OFFSET: {
            uint32_t w = types_width(&l->st->types, bind.payload_ty);
            if (w > 0) {
                MirInst ci = {.op = MIR_COPY};
                ci.u.pair.dst = bp;
                ci.u.pair.src = (Place){bind.offset, w};
                l_emit(l, ci);
            }
            break;
        }
        case EXT_UNWRAP_SOME: {
            MirInst uw = {.op = MIR_UNWRAP_SOME};
            uw.u.unary_off.dst = bp;
            uw.u.unary_off.src = bind.opt_place;
            uw.u.unary_off.offset = bind.offset;
            l_emit(l, uw);
            break;
        }
        case EXT_LOAD_ANY_PTR: {
            MirInst lp = {.op = MIR_LOAD_PTR};
            lp.u.unary_off.dst = bp;
            lp.u.unary_off.src = (Place){bind.offset, ANY_WIDTH - ANY_PTR_OFFSET};
            lp.u.unary_off.offset = 0;
            l_emit(l, lp);
            break;
        }
    }
    return l_define_local(l, bind.name, (Local){bp, bind.payload_ty});
}

bool l_lower_match(Lowerer *l, const Expr *scrut, const MatchArm *arms, uint32_t arm_count) {
    Place sp;
    Type sty;
    if (!l_lower_take(l, scrut, TYPE_NONE, &sp, &sty)) return false;
    SLIST_DECL(uint32_t, arm_ends, 16);
    bool ok = true;
    for (uint32_t i = 0; i < arm_count; i++) {
        const MatchArm *arm = &arms[i];
        bool is_last = (i + 1 == arm_count);
        bool is_wild = (arm->pat_count == 1 && arm->pats[0].kind == MP_WILDCARD);
        if (is_wild && !is_last) {
            diag_set(l->st->diag, "WILDCARD_NOT_LAST", arm->span, "a wildcard arm must be the last arm");
            ok = false; break;
        }
        uint32_t arm_bb = l_new_block(l);
        uint32_t next_bb = is_last ? 0 : l_new_block(l);
        PatBinding bind = {0};
        if (is_wild || is_last) {
            if (!is_wild && arm->pat_count == 1) {
                if (!resolve_pat_binding(l, sp, sty, &arm->pats[0], &bind)) { ok = false; break; }
            }
            l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, arm_bb, 0});
        } else {
            Place cond;
            if (!l_emit_pats_test(l, sp, sty, arm->pats, arm->pat_count, &cond, &bind)) { ok = false; break; }
            l_terminate(l, (Terminator){TERM_BRANCH, false, cond, arm_bb, next_bb});
        }
        l_switch_to(l, arm_bb);
        l_push_scope(l);
        if (!l_bind_pattern_fields(l, sp, sty, arm->pats, arm->pat_count)) { ok = false; break; }
        if (bind.active && !l_emit_bind_payload(l, bind)) { ok = false; break; }
        if (!l_lower_block(l, arm->body, arm->body_count)) { ok = false; break; }
        if (!l_pop_scope(l)) { ok = false; break; }
        if (!l->terminated) SLIST_PUSH(arm_ends, l->cur_block);
        if (!is_last) l_switch_to(l, next_bb);
    }
    if (ok) {
        if (arm_ends_len == 0) {
            l->terminated = true;
        } else {
            uint32_t join_bb = l_new_block(l);
            for (uint32_t i = 0; i < arm_ends_len; i++) {
                l->blocks[arm_ends_buf[i]].term = (Terminator){TERM_GOTO, false, {0, 0}, join_bb, 0};
            }
            l_switch_to(l, join_bb);
        }
    }
    SLIST_FREE(arm_ends);
    return ok;
}
