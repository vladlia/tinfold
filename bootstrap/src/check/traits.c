#include "check.h"

TypePattern *type_pattern_from_expr(Arena *meta, const TypeExpr *ty) {
    TypePattern *tp = ARENA_NEW(meta, TypePattern);
    switch (ty->kind) {
        case TE_NAMED:
            if (str_eq_cstr(ty->u.named.text, NAME_CHAR_TYPE)) {
                tp->kind = TP_UNSUPPORTED;
            } else {
                tp->kind = TP_NAMED;
                tp->u.named.ptr = arena_strdup(meta, ty->u.named.text.ptr, ty->u.named.text.len);
                tp->u.named.len = ty->u.named.text.len;
            }
            break;
        case TE_GENERIC:
            tp->kind = TP_GENERIC;
            tp->u.generic.name.ptr = arena_strdup(meta, ty->u.generic.name.text.ptr, ty->u.generic.name.text.len);
            tp->u.generic.name.len = ty->u.generic.name.text.len;
            tp->u.generic.arg_count = ty->u.generic.arg_count;
            if (ty->u.generic.arg_count) {
                tp->u.generic.args = ARENA_ARR_RAW(meta, TypePattern *, ty->u.generic.arg_count);
                for (uint32_t i = 0; i < ty->u.generic.arg_count; i++) {
                    tp->u.generic.args[i] = type_pattern_from_expr(meta, ty->u.generic.args[i]);
                }
            }
            break;
        case TE_OPTIONAL:
            tp->kind = TP_OPTIONAL;
            tp->u.inner = type_pattern_from_expr(meta, ty->u.inner);
            break;
        case TE_MUT_REF:
            tp->kind = TP_MUT_REF;
            tp->u.inner = type_pattern_from_expr(meta, ty->u.inner);
            break;
        case TE_BORROWED_SLICE:
            tp->kind = TP_BORROWED_SLICE;
            tp->u.inner = type_pattern_from_expr(meta, ty->u.inner);
            break;
        case TE_MUT_SLICE:
            tp->kind = TP_MUT_SLICE;
            tp->u.inner = type_pattern_from_expr(meta, ty->u.inner);
            break;
        case TE_VEC_BUFFER:
            tp->kind = TP_VEC_BUFFER;
            tp->u.inner = type_pattern_from_expr(meta, ty->u.inner);
            break;
        case TE_RESULT:
            tp->kind = TP_RESULT;
            tp->u.result.ok = type_pattern_from_expr(meta, ty->u.result.ok);
            tp->u.result.err = type_pattern_from_expr(meta, ty->u.result.err);
            break;
        default:
            tp->kind = TP_UNSUPPORTED;
            break;
    }
    return tp;
}

void traits_register_impl(CompileState *st, ImplDef imp) {
    uint32_t impl_id = st->impls.len;
    VEC_PUSH(&st->impls, imp);
    for (uint32_t i = 0; i < imp.method_count; i++) {
        Sym mname = imp.methods[i].name;
        uint32_t cidx = 0;
        if (!u64map_get(&st->method_to_cands, mname, &cidx)) {
            cidx = st->impl_cands.len;
            ImplCandList cl = {NULL, 0, 0};
            VEC_PUSH(&st->impl_cands, cl);
            u64map_put(&st->method_to_cands, mname, cidx);
        }
        ImplCandList *cl = &st->impl_cands.data[cidx];
        if (cl->len >= cl->cap) {
            cl->cap = cl->cap ? cl->cap * 2 : 8;
            cl->impl_ids = (uint32_t *)xrealloc(cl->impl_ids, cl->cap * sizeof(uint32_t));
        }
        cl->impl_ids[cl->len++] = impl_id;
    }
}

bool traits_standard_drop(const ModuleEnv *env, Str path) {
    return str_eq_cstr(tables_builtin_name(path), NAME_DROP_TRAIT) &&
           (!str_eq_cstr(path, NAME_DROP_TRAIT) || !env->local_drop_trait);
}

static Str base_trait_name(Str s) {
    while (s.len > 0 && s.ptr[0] == '.') { s.ptr++; s.len--; }
    for (uint32_t i = s.len; i > 0; i--) {
        if (s.ptr[i - 1] == '.') {
            return (Str){s.ptr + i, s.len - i};
        }
    }
    return s;
}

static bool trait_name_matches(Str impl_trait, Str query) {
    return str_eq(base_trait_name(impl_trait), base_trait_name(query));
}

bool traits_has_named(const CompileState *st, Str query) {
    for (uint32_t i = 0; i < st->impls.len; i++) {
        if (trait_name_matches(st->impls.data[i].trait_name, query)) return true;
    }
    return false;
}

static bool has_type_param(const Sym *tps, uint32_t n, Sym name) {
    for (uint32_t i = 0; i < n; i++) if (tps[i] == name) return true;
    return false;
}

static bool bind_or_check(TraitBinding *binds, uint32_t *bcnt, Sym name, GenericArg val) {
    for (uint32_t i = 0; i < *bcnt; i++) {
        if (binds[i].name == name) {
            if (binds[i].arg.is_const != val.is_const) return false;
            return val.is_const ? (binds[i].arg.u.val == val.u.val) : (binds[i].arg.u.ty == val.u.ty);
        }
    }
    binds[(*bcnt)++] = (TraitBinding){name, val};
    return true;
}

static bool match_pattern(
    TypeTable *tt, const Sym *tps, uint32_t tp_cnt,
    const TypePattern *pat, Type target_ty,
    TraitBinding *binds, uint32_t *bcnt
) {
    switch (pat->kind) {
        case TP_NAMED: {
            Sym nsym = intern_str(tt->intern, pat->u.named.ptr, pat->u.named.len);
            if (has_type_param(tps, tp_cnt, nsym)) {
                GenericArg ga = {.is_const = false, .u.ty = target_ty};
                return bind_or_check(binds, bcnt, nsym, ga);
            }
            Type resolved = types_primitive(tt, pat->u.named);
            if (resolved == TYPE_NONE) resolved = types_named(tt, pat->u.named);
            return resolved == target_ty;
        }
        case TP_GENERIC: {
            if (str_eq_cstr(tables_builtin_name(pat->u.generic.name), NAME_SLICE_TYPE) &&
                pat->u.generic.arg_count == 1) {
                TypeKind k = type_kind(tt, target_ty);
                if (k != TK_SLICE && k != TK_MUT_SLICE) return false;
                return match_pattern(tt, tps, tp_cnt, pat->u.generic.args[0], type_inner(tt, target_ty), binds, bcnt);
            }
            uint32_t tmpl_id = 0;
            if (!types_resolve_template(tt, pat->u.generic.name, &tmpl_id)) return false;
            const TypeInstance *orig = types_get_origin(tt, target_ty);
            if (!orig || orig->template_id != tmpl_id || orig->arg_count != pat->u.generic.arg_count) return false;
            for (uint32_t i = 0; i < orig->arg_count; i++) {
                if (!orig->args[i].is_const) {
                    if (!match_pattern(tt, tps, tp_cnt, pat->u.generic.args[i], orig->args[i].u.ty, binds, bcnt)) return false;
                } else {
                    const TypePattern *ap = pat->u.generic.args[i];
                    if (ap->kind != TP_NAMED) return false;
                    Sym psym = intern_str(tt->intern, ap->u.named.ptr, ap->u.named.len);
                    if (!has_type_param(tps, tp_cnt, psym)) return false;
                    GenericArg ga = {.is_const = true, .u.val = orig->args[i].u.val};
                    if (!bind_or_check(binds, bcnt, psym, ga)) return false;
                }
            }
            return true;
        }
        case TP_BORROWED_SLICE:
            return type_kind(tt, target_ty) == TK_SLICE &&
                   match_pattern(tt, tps, tp_cnt, pat->u.inner, type_inner(tt, target_ty), binds, bcnt);
        case TP_MUT_SLICE:
            return type_kind(tt, target_ty) == TK_MUT_SLICE &&
                   match_pattern(tt, tps, tp_cnt, pat->u.inner, type_inner(tt, target_ty), binds, bcnt);
        case TP_VEC_BUFFER:
            return type_kind(tt, target_ty) == TK_BUFFER &&
                   match_pattern(tt, tps, tp_cnt, pat->u.inner, type_inner(tt, target_ty), binds, bcnt);
        case TP_OPTIONAL:
            return type_kind(tt, target_ty) == TK_OPTIONAL &&
                   match_pattern(tt, tps, tp_cnt, pat->u.inner, type_inner(tt, target_ty), binds, bcnt);
        case TP_MUT_REF:
            return type_kind(tt, target_ty) == TK_MUT_REF &&
                   match_pattern(tt, tps, tp_cnt, pat->u.inner, type_inner(tt, target_ty), binds, bcnt);
        case TP_RESULT: {
            if (type_kind(tt, target_ty) != TK_RESULT) return false;
            ResultDef rd = tt->results.data[type_payload(tt, target_ty)];
            return match_pattern(tt, tps, tp_cnt, pat->u.result.ok, rd.ok, binds, bcnt) &&
                   match_pattern(tt, tps, tp_cnt, pat->u.result.err, rd.err, binds, bcnt);
        }
        case TP_UNSUPPORTED:
            return false;
    }
    return false;
}

static bool find_method(
    CompileState *st, bool has_filter, Str filter, Type target_ty, Sym method, bool destructor,
    uint32_t *out_impl, TraitBinding **out_binds, uint32_t *out_bind_cnt
) {
    uint32_t cidx = 0;
    if (!u64map_get(&st->method_to_cands, method, &cidx)) return false;
    const ImplCandList *cl = &st->impl_cands.data[cidx];
    for (uint32_t i = 0; i < cl->len; i++) {
        uint32_t idx = cl->impl_ids[i];
        const ImplDef *imp = &st->impls.data[idx];
        if (has_filter && !trait_name_matches(imp->trait_name, filter)) continue;
        if (traits_standard_drop(&st->modules.data[imp->module_id], imp->trait_name) != destructor) continue;
        Sym prev_ns = st->types.cur_ns;
        st->types.cur_ns = st->modules.data[imp->module_id].namespace_sym;
        TraitBinding stack_b[16];
        TraitBinding *b = imp->type_param_count <= 16 ? stack_b : (TraitBinding *)xmalloc(imp->type_param_count * sizeof(TraitBinding));
        uint32_t bcnt = 0;
        bool matched = match_pattern(&st->types, imp->type_params, imp->type_param_count, imp->target, target_ty, b, &bcnt) &&
                       bcnt == imp->type_param_count;
        st->types.cur_ns = prev_ns;
        if (matched) {
            *out_impl = idx;
            *out_bind_cnt = bcnt;
            if (bcnt > 0) {
                *out_binds = (TraitBinding *)xmalloc(bcnt * sizeof(TraitBinding));
                memcpy(*out_binds, b, bcnt * sizeof(TraitBinding));
            } else {
                *out_binds = NULL;
            }
            if (b != stack_b) free(b);
            return true;
        }
        if (b != stack_b) free(b);
    }
    return false;
}

bool traits_find_impl_method(CompileState *st, bool has_filter, Str filter, Type target_ty, Sym method, uint32_t *out_impl, TraitBinding **out_binds, uint32_t *out_bind_cnt) {
    return find_method(st, has_filter, filter, target_ty, method, false, out_impl, out_binds, out_bind_cnt);
}

bool traits_find_destructor(CompileState *st, Type ty, uint32_t *out_impl, TraitBinding **out_binds, uint32_t *out_bind_cnt) {
    Sym dsym = intern_cstr(&st->intern, NAME_DROP_METHOD);
    return find_method(st, true, str_from_cstr(NAME_DROP_TRAIT), ty, dsym, true, out_impl, out_binds, out_bind_cnt);
}

static uint32_t hash_impl_mono(uint32_t impl_id, Sym method, Type self_ty) {
    uint64_t h = hash_u64(((uint64_t)impl_id << 32) | method);
    h = hash_u64(h ^ self_ty);
    return (uint32_t)h | 1u;
}

static void grow_impl_mono(CompileState *st) {
    uint32_t ncap = st->impl_mono_slot_cap ? st->impl_mono_slot_cap * 2 : 64;
    IdxSlot *ns = (IdxSlot *)xcalloc(ncap, sizeof(IdxSlot));
    uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < st->impl_mono_cache.len; i++) {
        const ImplMonoEntry *e = &st->impl_mono_cache.data[i];
        uint32_t h = hash_impl_mono(e->impl_id, e->method, e->self_ty);
        uint32_t idx = h & mask;
        while (ns[idx].val) idx = (idx + 1) & mask;
        ns[idx].hash = h;
        ns[idx].val = i + 1;
    }
    free(st->impl_mono_slots);
    st->impl_mono_slots = ns;
    st->impl_mono_slot_cap = ncap;
}

bool traits_monomorphize_method(
    CompileState *st, uint32_t impl_id, Sym method, Type self_ty,
    const TraitBinding *binds, uint32_t bind_cnt, Signature *out_sig
) {
    uint32_t h = hash_impl_mono(impl_id, method, self_ty);
    if (st->impl_mono_slot_cap) {
        uint32_t mask = st->impl_mono_slot_cap - 1;
        uint32_t idx = h & mask;
        while (st->impl_mono_slots[idx].val) {
            if (st->impl_mono_slots[idx].hash == h) {
                const ImplMonoEntry *e = &st->impl_mono_cache.data[st->impl_mono_slots[idx].val - 1];
                if (e->impl_id == impl_id && e->method == method && e->self_ty == self_ty) {
                    *out_sig = e->sig;
                    return true;
                }
            }
            idx = (idx + 1) & mask;
        }
    }

    const ImplDef *imp = &st->impls.data[impl_id];
    SourceRef msrc = {0};
    for (uint32_t i = 0; i < imp->method_count; i++) {
        if (imp->methods[i].name == method) { msrc = imp->methods[i].src; break; }
    }
    ModuleId mod_id = imp->module_id;
    TypeParamBoundEntry *imp_bnds = imp->bounds;
    uint32_t imp_bnd_cnt = imp->bound_count;
    Str imp_trait_name = imp->trait_name;

    ArenaMark mark = arena_mark(&st->scratch);
    DeclList decls = {0};
    if (!parse_source(&st->scratch, state_source_slice(st, msrc), true, &decls, st->diag)) {
        arena_restore(&st->scratch, mark);
        return false;
    }
    const Decl *fn = &decls.items[0];

    TypeParamBinding *tb = ARENA_ARR_RAW(&st->scratch, TypeParamBinding, bind_cnt + 1);
    uint32_t tbc = 0;
    Sym self_sym = intern_cstr(&st->intern, NAME_SELF_TYPE);
    tb[tbc++] = (TypeParamBinding){self_sym, self_ty};
    state_push_comptime_frame(st);
    for (uint32_t i = 0; i < bind_cnt; i++) {
        if (binds[i].arg.is_const) {
            uint8_t le[8];
            uint64_t v = binds[i].arg.u.val;
            memcpy(le, &v, 8);
            state_add_comptime_binding(st, binds[i].name, TY_USIZE, le, 8);
        } else {
            tb[tbc++] = (TypeParamBinding){binds[i].name, binds[i].arg.u.ty};
        }
    }

    Sym prev_ns = st->types.cur_ns;
    st->types.cur_ns = st->modules.data[mod_id].namespace_sym;
    types_push_params(&st->types, tb, tbc, imp_bnds, imp_bnd_cnt);

    uint32_t pcnt = fn->u.fn_decl.param_count;
    Type *ptypes = pcnt ? ARENA_ARR_RAW(&st->meta, Type, pcnt) : NULL;
    bool ok = true;
    for (uint32_t i = 0; i < pcnt; i++) {
        if (!ct_resolve_value_type(st, mod_id, fn->u.fn_decl.params[i].ty, &ptypes[i])) { ok = false; break; }
    }
    Type ret_ty = TY_VOID;
    if (ok && fn->u.fn_decl.return_type) {
        ok = ct_resolve_return_type(st, mod_id, fn->u.fn_decl.return_type, &ret_ty);
    }
    Signature sig = {0};
    if (ok) {
        FnId index = st->functions.len;
        VEC_PUSH(&st->functions, make_placeholder_fn());
        sig = (Signature){index, ptypes, pcnt, ret_ty};
        if ((st->impl_mono_cache.len + 1) * 10 >= st->impl_mono_slot_cap * 7) grow_impl_mono(st);
        uint32_t pos = st->impl_mono_cache.len;
        ImplMonoEntry me = {impl_id, method, self_ty, sig};
        VEC_PUSH(&st->impl_mono_cache, me);
        uint32_t mask = st->impl_mono_slot_cap - 1;
        uint32_t s = h & mask;
        while (st->impl_mono_slots[s].val) s = (s + 1) & mask;
        st->impl_mono_slots[s].hash = h;
        st->impl_mono_slots[s].val = pos + 1;

        Sym drop_sym = intern_cstr(&st->intern, NAME_DROP_METHOD);
        bool destructor = (method == drop_sym) && traits_standard_drop(&st->modules.data[mod_id], imp_trait_name);
        Buf nb;
        const char *mname = NULL;
        if (seed_verbose()) {
            buf_init(&nb, 64);
            types_format_name(&st->types, self_ty, &nb);
            buf_push_byte(&nb, '.');
            Str ms = intern_get(&st->intern, method);
            buf_push_bytes(&nb, ms.ptr, ms.len);
            buf_push_byte(&nb, '\0');
            mname = (const char *)nb.data;
        }
        MirFunction mf;
        ok = lower_function(st, mod_id, fn->u.fn_decl.params, ptypes, pcnt, ret_ty,
                            fn->u.fn_decl.body, fn->u.fn_decl.body_count, destructor, mname, &mf);
        if (seed_verbose()) buf_free(&nb);
        if (ok) st->functions.data[index] = mf;
    }

    state_pop_comptime_frame(st);
    types_pop_params(&st->types);
    st->types.cur_ns = prev_ns;
    arena_restore(&st->scratch, mark);
    if (ok) *out_sig = sig;
    return ok;
}
