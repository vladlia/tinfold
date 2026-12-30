#include "check.h"

void l_call_drop(Lowerer *l, FnId callee, Place place, Span span) {
    uint32_t astart = l_push_args(l, &place, 1);
    MirInst ci = {.op = MIR_CALL, .sub1 = 0, .span = span};
    ci.u.call.callee = callee;
    ci.u.call.args_start = astart;
    ci.u.call.args_len = 1;
    l_emit(l, ci);
}

static void drop_cache_ensure(CompileState *st, Type ty) {
    if (ty >= st->drops.len) {
        uint32_t old = st->drops.len;
        VEC_RESERVE(&st->drops, ty + 1);
        memset(st->drops.data + old, 0, (ty + 1 - old) * sizeof(DropEntry));
        st->drops.len = ty + 1;
    }
}

static void drop_elements(Lowerer *l, Place buf, Type ty, Type elem, FnId drop_fn, Span span) {
    Type ptr_ty = types_intern_mut_ref(&l->st->types, ty);
    Place buf_ptr = l_alloc_place(l, ptr_ty);
    MirInst ao = {.op = MIR_ADDR_OF};
    ao.u.pair.dst = buf_ptr;
    ao.u.pair.src = buf;
    l_emit(l, ao);

    Type opt = types_intern_optional(&l->st->types, elem);
    Place dst = l_alloc_place(l, opt);
    uint32_t elem_size = types_width(&l->st->types, elem);
    uint32_t poff = types_payload_offset(&l->st->types, opt);

    uint32_t target = l_new_block(l);
    uint32_t then_bb = l_new_block(l);
    uint32_t else_bb = l_new_block(l);
    l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, target, 0});
    l_switch_to(l, target);

    MirInst hp = {.op = MIR_HEAP_POP};
    hp.u.elem_op.a = dst;
    hp.u.elem_op.b = buf_ptr;
    hp.u.elem_op.elem_size = elem_size;
    hp.u.elem_op.payload_offset = poff;
    l_emit(l, hp);

    Place cond = l_alloc_place(l, TY_BOOL);
    MirInst is = {.op = MIR_IS_SOME};
    is.u.pair.dst = cond;
    is.u.pair.src = dst;
    l_emit(l, is);

    l_terminate(l, (Terminator){TERM_BRANCH, false, cond, then_bb, else_bb});
    l_switch_to(l, then_bb);
    l_call_drop(l, drop_fn, (Place){dst.offset + poff, elem_size}, span);
    l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, target, 0});
    l_switch_to(l, else_bb);
}

static bool drop_payload(Lowerer *l, Place place, Type ty, Span span, bool *out_any) {
    TypeTable *tt = &l->st->types;
    TypeKind k = type_kind(tt, ty);
    Type tag_ty = TY_U8;
    IntType tag_repr = INT_U8;
    uint32_t poff = 0;

    typedef struct { uint64_t val; Type payload; } VarDrop;
    SLIST_DECL(VarDrop, vars, 16);

    if (k == TK_OPTIONAL) {
        tag_ty = TY_U8;
        tag_repr = INT_U8;
        poff = types_payload_offset(tt, ty);
        VarDrop vd = {1, type_inner(tt, ty)};
        SLIST_PUSH(vars, vd);
    } else if (k == TK_RESULT) {
        const ResultDef *r = &tt->results.data[type_payload(tt, ty)];
        tag_ty = TY_U8;
        tag_repr = INT_U8;
        poff = r->payload_offset;
        VarDrop v0 = {0, r->ok}, v1 = {1, r->err};
        SLIST_PUSH(vars, v0);
        SLIST_PUSH(vars, v1);
    } else {
        const EnumDef *e = &tt->enums.data[type_payload(tt, ty)];
        tag_ty = e->tag_type;
        tag_repr = e->repr;
        poff = e->payload_offset;
        for (uint32_t i = 0; i < e->variant_count; i++) {
            if (e->variants[i].payload != TYPE_NONE) {
                VarDrop vd = {e->variants[i].value, e->variants[i].payload};
                SLIST_PUSH(vars, vd);
            }
        }
    }

    bool any = false;
    bool ok = true;
    for (uint32_t i = 0; i < vars_len; i++) {
        bool has_d = false;
        FnId drop_fn = 0;
        if (!l_destructor(l, vars_buf[i].payload, span, &has_d, &drop_fn)) { ok = false; break; }
        if (!has_d) continue;
        any = true;
        Place right = l_alloc_place(l, tag_ty);
        Place left = {place.offset, right.width};
        Place cond = l_alloc_place(l, TY_BOOL);

        MirInst st = {.op = MIR_STORE, .sub0 = (uint8_t)tag_repr};
        st.u.store.place = right;
        st.u.store.val = vars_buf[i].val;
        l_emit(l, st);

        MirInst cmp = {.op = MIR_CMP, .sub0 = CMP_EQ};
        cmp.u.bin.dst = cond;
        cmp.u.bin.left = left;
        cmp.u.bin.right = right;
        l_emit(l, cmp);

        uint32_t then_bb = l_new_block(l);
        uint32_t else_bb = l_new_block(l);
        l_terminate(l, (Terminator){TERM_BRANCH, false, cond, then_bb, else_bb});
        l_switch_to(l, then_bb);
        Place inner = {place.offset + poff, types_width(&l->st->types, vars_buf[i].payload)};
        l_call_drop(l, drop_fn, inner, span);
        l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, else_bb, 0});
        l_switch_to(l, else_bb);
    }
    SLIST_FREE(vars);
    *out_any = any;
    return ok;
}

static bool emit_destructor(Lowerer *l, Place place, Type ty, Span span, bool *out_any) {
    TypeKind k = type_kind(&l->st->types, ty);
    switch (k) {
        case TK_FUN: {
            MirInst cf = {.op = MIR_CLOSURE_FREE, .span = span};
            cf.u.store.place = place;
            l_emit(l, cf);
            *out_any = true;
            return true;
        }
        case TK_BUFFER: {
            Type elem = type_inner(&l->st->types, ty);
            bool has_d = false;
            FnId drop_fn = 0;
            if (!l_destructor(l, elem, span, &has_d, &drop_fn)) return false;
            if (has_d) drop_elements(l, place, ty, elem, drop_fn, span);
            MirInst hf = {.op = MIR_HEAP_FREE, .span = span};
            hf.u.store.place = place;
            l_emit(l, hf);
            *out_any = true;
            return true;
        }
        case TK_STRUCT: {
            uint32_t sid = type_payload(&l->st->types, ty);
            uint32_t fc = l->st->types.structs.data[sid].field_count;
            typedef struct { Type fty; uint32_t off; uint32_t w; } FInfo;
            FInfo stack_f[16];
            FInfo *fi = fc <= 16 ? stack_f : (FInfo *)xmalloc(fc * sizeof(FInfo));
            for (uint32_t i = 0; i < fc; i++) {
                Type ft = l->st->types.structs.data[sid].fields[i].ty;
                fi[i] = (FInfo){ft, place.offset + l->st->types.structs.data[sid].fields[i].offset,
                                types_width(&l->st->types, ft)};
            }
            bool any = false, ok = true;
            for (int64_t i = (int64_t)fc - 1; i >= 0; i--) {
                bool has_d = false;
                FnId drop_fn = 0;
                if (!l_destructor(l, fi[i].fty, span, &has_d, &drop_fn)) { ok = false; break; }
                if (has_d) {
                    l_call_drop(l, drop_fn, (Place){fi[i].off, fi[i].w}, span);
                    any = true;
                }
            }
            if (fi != stack_f) free(fi);
            *out_any = any;
            return ok;
        }
        case TK_ARRAY: {
            ArrayDef ad = l->st->types.arrays.data[type_payload(&l->st->types, ty)];
            bool has_d = false;
            FnId drop_fn = 0;
            if (!l_destructor(l, ad.elem, span, &has_d, &drop_fn)) return false;
            if (!has_d) { *out_any = false; return true; }
            uint32_t w = types_width(&l->st->types, ad.elem);
            for (int64_t i = (int64_t)ad.len - 1; i >= 0; i--) {
                l_call_drop(l, drop_fn, (Place){place.offset + w * (uint32_t)i, w}, span);
            }
            *out_any = true;
            return true;
        }
        default:
            return drop_payload(l, place, ty, span, out_any);
    }
}

bool l_destructor(Lowerer *l, Type ty, Span span, bool *has_drop, FnId *out_fn) {
    TypeKind k = type_kind(&l->st->types, ty);
    bool eligible = (k == TK_STRUCT || k == TK_ENUM || k == TK_BUFFER ||
                     k == TK_OPTIONAL || k == TK_RESULT || k == TK_ARRAY ||
                     (k == TK_FUN && l->st->types.fun_types.data[type_payload(&l->st->types, ty)].flavor == FUN_HEAP));
    if (!eligible) {
        *has_drop = false;
        return true;
    }
    drop_cache_ensure(l->st, ty);
    if (l->st->drops.data[ty].state != DROP_UNRESOLVED) {
        *has_drop = (l->st->drops.data[ty].state == DROP_FN);
        if (out_fn) *out_fn = l->st->drops.data[ty].fn_id;
        return true;
    }
    if (!ct_ensure_type_laid_out(l->st, ty)) return false;

    uint32_t impl_id = 0, bind_cnt = 0;
    TraitBinding *binds = NULL;
    if (traits_find_destructor(l->st, ty, &impl_id, &binds, &bind_cnt)) {
        Sym drop_sym = intern_cstr(&l->st->intern, NAME_DROP_METHOD);
        Signature sig;
        bool ok = traits_monomorphize_method(l->st, impl_id, drop_sym, ty, binds, bind_cnt, &sig);
        free(binds);
        if (!ok) return false;
        drop_cache_ensure(l->st, ty);
        l->st->drops.data[ty] = (DropEntry){DROP_FN, sig.index};
        *has_drop = true;
        if (out_fn) *out_fn = sig.index;
        return true;
    }

    /* Publish placeholder before descending through recursive vector elements */
    FnId index = l->st->functions.len;
    VEC_PUSH(&l->st->functions, make_placeholder_fn());
    drop_cache_ensure(l->st, ty);
    l->st->drops.data[ty] = (DropEntry){DROP_FN, index};

    Lowerer body;
    lowerer_init(&body, l->st, l->module_id, TY_VOID, false);
    Place place = l_alloc_place(&body, ty);
    bool any = false;
    bool ok = emit_destructor(&body, place, ty, span, &any);
    if (!ok) {
        lowerer_free(&body);
        return false;
    }
    if (!any) {
        lowerer_free(&body);
        drop_cache_ensure(l->st, ty);
        l->st->drops.data[ty] = (DropEntry){DROP_NONE, 0};
        *has_drop = false;
        return true;
    }
    l_finish_body(&body);
    Buf nb;
    const char *dname = NULL;
    if (seed_verbose()) {
        buf_init(&nb, 64);
        buf_push_cstr(&nb, "drop(");
        types_format_name(&l->st->types, ty, &nb);
        buf_push_cstr(&nb, ")");
        buf_push_byte(&nb, '\0');
        dname = (const char *)nb.data;
    }
    MirFunction mf = lowerer_finalize(&body, &place, 1, false, dname);
    if (seed_verbose()) buf_free(&nb);
    lowerer_free(&body);
    l->st->functions.data[index] = mf;
    *has_drop = true;
    if (out_fn) *out_fn = index;
    return true;
}
