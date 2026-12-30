#include "check.h"

bool ct_resolve_value_type(CompileState *st, ModuleId mod_id, const TypeExpr *ty, Type *out) {
    switch (ty->kind) {
        case TE_NAMED: {
            Str sp = ty->u.named.text;
            /* Reflection: `v.Payload` */
            for (uint32_t i = sp.len; i > 0; i--) {
                if (sp.ptr[i - 1] == '.') {
                    Str tail = {sp.ptr + i, sp.len - i};
                    if (str_eq_cstr(tail, NAME_PAYLOAD_TYPE)) {
                        Sym full = intern_str(&st->intern, sp.ptr, sp.len);
                        Type bty = TYPE_NONE;
                        if (state_lookup_comptime(st, full, &bty, NULL, NULL)) {
                            *out = bty;
                            return true;
                        }
                    }
                    break;
                }
            }
            Sym nsym = intern_str(&st->intern, sp.ptr, sp.len);
            Type bound = types_type_param(&st->types, nsym);
            if (bound != TYPE_NONE) { *out = bound; return true; }
            Type prim = types_primitive(&st->types, sp);
            if (prim != TYPE_NONE && prim != TY_VOID) { *out = prim; return true; }
            Type named = types_named(&st->types, sp);
            if (named != TYPE_NONE) { *out = named; return true; }
            diag_set(st->diag, "UNKNOWN_TYPE", ty->u.named.span, "unknown type `%.*s`", (int)sp.len, sp.ptr);
            return false;
        }
        case TE_GENERIC: {
            if (str_eq_cstr(tables_builtin_name(ty->u.generic.name.text), NAME_SLICE_TYPE) &&
                ty->u.generic.arg_count == 1) {
                Type elem = TYPE_NONE;
                if (!ct_resolve_value_type(st, mod_id, ty->u.generic.args[0], &elem)) return false;
                *out = types_intern_slice(&st->types, elem);
                return true;
            }
            return ct_instantiate_type(st, mod_id, ty->u.generic.name, ty->u.generic.args,
                                       ty->u.generic.arg_count, ty->span, out);
        }
        case TE_FUN: {
            uint32_t pc = ty->u.fun.param_count;
            Type stack_p[16];
            Type *pt = pc <= 16 ? stack_p : (Type *)xmalloc(pc * sizeof(Type));
            bool ok = true;
            for (uint32_t i = 0; i < pc; i++) {
                if (!ct_resolve_value_type(st, mod_id, ty->u.fun.params[i], &pt[i])) { ok = false; break; }
            }
            Type ret = TY_VOID;
            if (ok && ty->u.fun.ret) ok = ct_resolve_return_type(st, mod_id, ty->u.fun.ret, &ret);
            if (ok) *out = types_intern_fun(&st->types, ty->u.fun.flavor, pt, pc, ret);
            if (pt != stack_p) free(pt);
            return ok;
        }
        case TE_OPTIONAL: {
            Type inner = TYPE_NONE;
            if (!ct_resolve_value_type(st, mod_id, ty->u.inner, &inner)) return false;
            if (!ct_ensure_type_laid_out(st, inner)) return false;
            *out = types_intern_optional(&st->types, inner);
            return true;
        }
        case TE_MUT_REF: {
            Type inner = TYPE_NONE;
            if (!ct_resolve_value_type(st, mod_id, ty->u.inner, &inner)) return false;
            *out = types_intern_mut_ref(&st->types, inner);
            return true;
        }
        case TE_BORROWED_SLICE: {
            Type elem = TYPE_NONE;
            if (!ct_resolve_value_type(st, mod_id, ty->u.inner, &elem)) return false;
            *out = types_intern_slice(&st->types, elem);
            return true;
        }
        case TE_MUT_SLICE: {
            Type elem = TYPE_NONE;
            if (!ct_resolve_value_type(st, mod_id, ty->u.inner, &elem)) return false;
            *out = types_intern_mut_slice(&st->types, elem);
            return true;
        }
        case TE_VEC_BUFFER: {
            Type elem = TYPE_NONE;
            if (!ct_resolve_value_type(st, mod_id, ty->u.inner, &elem)) return false;
            *out = types_intern_buffer(&st->types, elem);
            return true;
        }
        case TE_RESULT: {
            Type ok_ty = TYPE_NONE, err_ty = TYPE_NONE;
            if (!ct_resolve_return_type(st, mod_id, ty->u.result.ok, &ok_ty)) return false;
            if (!ct_resolve_value_type(st, mod_id, ty->u.result.err, &err_ty)) return false;
            if (!ct_ensure_type_laid_out(st, ok_ty)) return false;
            if (!ct_ensure_type_laid_out(st, err_ty)) return false;
            *out = types_intern_result(&st->types, ok_ty, err_ty);
            return true;
        }
        case TE_ARRAY: {
            Type elem = TYPE_NONE;
            if (!ct_resolve_value_type(st, mod_id, ty->u.array.elem, &elem)) return false;
            if (!ct_ensure_type_laid_out(st, elem)) return false;
            uint64_t count = 0;
            if (!ct_eval_usize(st, mod_id, ty->u.array.len, &count)) return false;
            *out = types_intern_array(&st->types, elem, (uint32_t)count);
            return true;
        }
        case TE_TUPLE: {
            uint32_t n = ty->u.tuple.count;
            Type stack_t[16];
            Type *ts = n <= 16 ? stack_t : (Type *)xmalloc(n * sizeof(Type));
            bool ok = true;
            for (uint32_t i = 0; i < n; i++) {
                if (!ct_resolve_value_type(st, mod_id, ty->u.tuple.elems[i], &ts[i]) ||
                    !ct_ensure_type_laid_out(st, ts[i])) { ok = false; break; }
            }
            if (ok) *out = types_intern_tuple(&st->types, ts, n);
            if (ts != stack_t) free(ts);
            return ok;
        }
        case TE_CONST_ARG:
            diag_set(st->diag, "TYPE_MISMATCH", ty->span, "expected a type, found a const expression");
            return false;
    }
    return false;
}

bool ct_resolve_return_type(CompileState *st, ModuleId mod_id, const TypeExpr *ty, Type *out) {
    if (ty->kind == TE_NAMED && types_primitive(&st->types, ty->u.named.text) == TY_VOID) {
        *out = TY_VOID;
        return true;
    }
    return ct_resolve_value_type(st, mod_id, ty, out);
}

bool ct_resolve_generic_args(
    CompileState *st, ModuleId mod_id,
    const bool *param_is_const, uint32_t param_count,
    TypeExpr *const *args, uint32_t arg_count,
    Str name, Span span, GenericArg **out_args
) {
    if (arg_count != param_count) {
        diag_set(st->diag, "ARITY_MISMATCH", span, "`%.*s` expects %u generic argument(s), found %u",
                 (int)name.len, name.ptr, param_count, arg_count);
        return false;
    }
    GenericArg *res = arg_count ? (GenericArg *)xmalloc(arg_count * sizeof(GenericArg)) : NULL;
    for (uint32_t i = 0; i < arg_count; i++) {
        if (param_is_const[i]) {
            uint64_t val = 0;
            bool ok = false;
            if (args[i]->kind == TE_CONST_ARG) {
                ok = ct_eval_usize(st, mod_id, args[i]->u.const_arg, &val);
            } else if (args[i]->kind == TE_NAMED) {
                Expr var = {.kind = EX_VAR, .span = args[i]->span};
                var.u.text = args[i]->u.named;
                ok = ct_eval_usize(st, mod_id, &var, &val);
            } else {
                diag_set(st->diag, "TYPE_MISMATCH", args[i]->span, "expected a const `usize` argument");
            }
            if (!ok) { free(res); return false; }
            res[i] = (GenericArg){.is_const = true, .u.val = val};
        } else {
            Type ty = TYPE_NONE;
            if (!ct_resolve_value_type(st, mod_id, args[i], &ty)) { free(res); return false; }
            res[i] = (GenericArg){.is_const = false, .u.ty = ty};
        }
    }
    *out_args = res;
    return true;
}

static bool resolve_enum_variants(
    CompileState *st, ModuleId mod_id, uint32_t eid,
    Text name, const TypeExpr *repr, const EnumVariantDecl *variants, uint32_t vcnt
) {
    Type tag_ty = TY_U8;
    if (repr) {
        if (!ct_resolve_value_type(st, mod_id, repr, &tag_ty)) return false;
    }
    if (!ct_ensure_type_laid_out(st, tag_ty)) return false;
    IntType int_repr = INT_U8;
    if (type_kind(&st->types, tag_ty) == TK_ENUM) {
        int_repr = st->types.enums.data[type_payload(&st->types, tag_ty)].repr;
    } else if (!type_to_int_type(tag_ty, &int_repr)) {
        Buf b; buf_init(&b, 32);
        diag_set(st->diag, "UNKNOWN_TYPE", name.span, "unknown tag type `%s`",
                 types_name_cstr(&st->types, tag_ty, &b));
        buf_free(&b);
        return false;
    }
    uint32_t tag_width = types_width(&st->types, tag_ty);
    st->types.enums.data[eid].repr = int_repr;
    st->types.enums.data[eid].tag_type = tag_ty;

    uint32_t align = tag_width;
    uint32_t max_size = 0;
    EnumVariantDef *vdefs = vcnt ? ARENA_ARR_RAW(&st->meta, EnumVariantDef, vcnt) : NULL;
    uint64_t next_val = 0;

    for (uint32_t i = 0; i < vcnt; i++) {
        const EnumVariantDecl *v = &variants[i];
        Sym vsym = intern_str(&st->intern, v->name.text.ptr, v->name.text.len);
        uint64_t val = next_val;
        if (v->value) {
            if (!ct_eval_int_u64(st, mod_id, v->value, int_repr, &val)) return false;
        } else if (type_kind(&st->types, tag_ty) == TK_ENUM) {
            const EnumDef *tdef = &st->types.enums.data[type_payload(&st->types, tag_ty)];
            int32_t ti = enum_find_variant(tdef, vsym);
            val = tdef->variants[ti].value;
        }
        next_val = val + 1;

        Type payload = TYPE_NONE;
        if (v->field_count > 0) {
            Buf nb;
            buf_init(&nb, 64);
            Str en = intern_get(&st->intern, st->types.enums.data[eid].name);
            buf_push_bytes(&nb, en.ptr, en.len);
            buf_push_byte(&nb, '.');
            buf_push_bytes(&nb, v->name.text.ptr, v->name.text.len);
            Sym sn = intern_str(&st->intern, (const char *)nb.data, (uint32_t)nb.len);
            buf_free(&nb);
            Type sty = types_new_struct(&st->types, sn);
            uint32_t sid = type_payload(&st->types, sty);
            if (!ct_lay_out_struct_fields(st, mod_id, sid, v->fields, v->field_count, false)) return false;
            payload = sty;
        } else if (v->payload) {
            if (!ct_resolve_value_type(st, mod_id, v->payload, &payload)) return false;
        }
        if (payload != TYPE_NONE) {
            if (!ct_ensure_type_laid_out(st, payload)) return false;
            uint32_t pa = types_align(&st->types, payload);
            uint32_t pw = types_width(&st->types, payload);
            if (pa > align) align = pa;
            if (pw > max_size) max_size = pw;
        }
        vdefs[i] = (EnumVariantDef){vsym, payload, v->field_count > 0, val};
    }

    EnumDef *edef = &st->types.enums.data[eid];
    edef->variants = vdefs;
    edef->variant_count = vcnt;
    edef->align = align;
    edef->payload_offset = align_up_u32(tag_width, align);
    edef->size = align_up_u32(edef->payload_offset + max_size, align);
    edef->laid_out = true;
    return true;
}

bool ct_lay_out_struct_fields(CompileState *st, ModuleId mod_id, uint32_t sid, const StructFieldDecl *fields, uint32_t fcnt, bool is_c_layout) {
    Sym stack_n[32];
    Type stack_t[32];
    Sym *fnames = fcnt <= 32 ? stack_n : (Sym *)xmalloc(fcnt * sizeof(Sym));
    Type *ftys = fcnt <= 32 ? stack_t : (Type *)xmalloc(fcnt * sizeof(Type));
    bool ok = true;
    for (uint32_t i = 0; i < fcnt; i++) {
        if (!ct_resolve_value_type(st, mod_id, fields[i].ty, &ftys[i]) ||
            !ct_ensure_type_laid_out(st, ftys[i])) { ok = false; break; }
        fnames[i] = intern_str(&st->intern, fields[i].name.text.ptr, fields[i].name.text.len);
    }
    if (ok) types_finish_struct_layout(&st->types, sid, fnames, ftys, fcnt, is_c_layout);
    if (fnames != stack_n) { free(fnames); free(ftys); }
    return ok;
}

bool ct_instantiate_type(CompileState *st, ModuleId mod_id, Text name, TypeExpr *const *args, uint32_t arg_count, Span span, Type *out) {
    uint32_t tmpl_id = 0;
    if (!types_resolve_template(&st->types, name.text, &tmpl_id)) {
        diag_set(st->diag, "UNKNOWN_TYPE", name.span, "unknown generic type `%.*s`", (int)name.text.len, name.text.ptr);
        return false;
    }
    const TypeTemplate *tpl = &st->types.templates.data[tmpl_id];
    bool *pflags = tpl->param_is_const;
    uint32_t pcnt = tpl->param_count;
    GenericArg *gargs = NULL;
    if (!ct_resolve_generic_args(st, mod_id, pflags, pcnt, args, arg_count, name.text, span, &gargs)) return false;

    Type existing = types_find_instance(&st->types, tmpl_id, gargs, arg_count);
    if (existing != TYPE_NONE) {
        free(gargs);
        *out = existing;
        return true;
    }

    Sym inst_name = types_instance_name(&st->types, name.text, gargs, arg_count);
    SourceRef tsrc = st->types.templates.data[tmpl_id].src;
    ModuleId tpl_mod = st->types.templates.data[tmpl_id].module_id;
    Sym tpl_ns = st->types.templates.data[tmpl_id].namespace_sym;

    ArenaMark mark = arena_mark(&st->scratch);
    DeclList decls = {0};
    if (!parse_source(&st->scratch, state_source_slice(st, tsrc), true, &decls, st->diag)) {
        free(gargs);
        arena_restore(&st->scratch, mark);
        return false;
    }
    const Decl *d = &decls.items[0];
    Sym prev_ns = st->types.cur_ns;
    st->types.cur_ns = tpl_ns;

    Type instance = TYPE_NONE;
    const GenericParam *tps = NULL;
    uint32_t tp_cnt = 0;
    if (d->kind == DECL_STRUCT) {
        instance = types_new_struct(&st->types, inst_name);
        tps = d->u.struct_decl.type_params;
        tp_cnt = d->u.struct_decl.type_param_count;
    } else {
        instance = types_new_enum_shell(&st->types, inst_name);
        tps = d->u.enum_decl.type_params;
        tp_cnt = d->u.enum_decl.type_param_count;
    }

    TypeParamBinding *tbinds = tp_cnt ? ARENA_ARR_RAW(&st->scratch, TypeParamBinding, tp_cnt) : NULL;
    uint32_t tbc = 0;
    state_push_comptime_frame(st);
    for (uint32_t i = 0; i < tp_cnt; i++) {
        Sym psym = intern_str(&st->intern, tps[i].name.text.ptr, tps[i].name.text.len);
        if (gargs[i].is_const) {
            uint8_t le[8];
            uint64_t v = gargs[i].u.val;
            memcpy(le, &v, 8);
            state_add_comptime_binding(st, psym, TY_USIZE, le, 8);
        } else {
            tbinds[tbc++] = (TypeParamBinding){psym, gargs[i].u.ty};
        }
    }
    types_push_params(&st->types, tbinds, tbc, NULL, 0);
    types_insert_instance(&st->types, tmpl_id, gargs, arg_count, instance);
    free(gargs);

    bool ok;
    if (d->kind == DECL_STRUCT) {
        ok = ct_lay_out_struct_fields(st, tpl_mod, type_payload(&st->types, instance),
                                      d->u.struct_decl.fields, d->u.struct_decl.field_count,
                                      d->u.struct_decl.is_c_layout);
    } else {
        ok = resolve_enum_variants(st, tpl_mod, type_payload(&st->types, instance),
                                   d->u.enum_decl.name, d->u.enum_decl.repr,
                                   d->u.enum_decl.variants, d->u.enum_decl.variant_count);
    }

    st->types.cur_ns = prev_ns;
    state_pop_comptime_frame(st);
    types_pop_params(&st->types);
    arena_restore(&st->scratch, mark);
    if (ok) *out = instance;
    return ok;
}

bool ct_ensure_struct_laid_out(CompileState *st, uint32_t sid) {
    ModuleId mid = 0;
    SourceRef src = {0};
    if (!state_take_pending_struct(st, sid, &mid, &src)) return true;
    ArenaMark mark = arena_mark(&st->scratch);
    DeclList decls = {0};
    if (!parse_source(&st->scratch, state_source_slice(st, src), true, &decls, st->diag)) {
        arena_restore(&st->scratch, mark);
        state_set_pending_struct(st, sid, mid, src);
        return false;
    }
    Sym prev_ns = st->types.cur_ns;
    st->types.cur_ns = st->modules.data[mid].namespace_sym;
    bool ok = ct_lay_out_struct_fields(st, mid, sid, decls.items[0].u.struct_decl.fields,
                                       decls.items[0].u.struct_decl.field_count,
                                       decls.items[0].u.struct_decl.is_c_layout);
    TypeExpr *repr = decls.items[0].u.struct_decl.bit_word;
    if (ok && repr) {
        Type word;
        ok = ct_resolve_value_type(st, mid, repr, &word);
        if (ok) {
            StructDef *def = &st->types.structs.data[sid];
            def->bit_word = word;
            def->size = types_width(&st->types, word);
            def->align = types_align(&st->types, word);
            uint8_t shift = 0;
            for (uint32_t i = 0; i < def->field_count; i++) {
                StructFieldDef *f = &def->fields[i];
                uint8_t bits = decls.items[0].u.struct_decl.fields[i].bit_width;
                f->offset = 0;
                f->bit_shift = shift;
                f->bit_width = bits ? bits : (f->ty == TY_BOOL ? 1 : 8 * types_width(&st->types, f->ty));
                shift += f->bit_width;
            }
        }
    }
    st->types.cur_ns = prev_ns;
    arena_restore(&st->scratch, mark);
    if (!ok) state_set_pending_struct(st, sid, mid, src);
    return ok;
}

bool ct_ensure_enum_resolved(CompileState *st, uint32_t eid) {
    ModuleId mid = 0;
    SourceRef src = {0};
    if (!state_take_pending_enum(st, eid, &mid, &src)) return true;
    ArenaMark mark = arena_mark(&st->scratch);
    DeclList decls = {0};
    if (!parse_source(&st->scratch, state_source_slice(st, src), true, &decls, st->diag)) {
        arena_restore(&st->scratch, mark);
        state_set_pending_enum(st, eid, mid, src);
        return false;
    }
    Sym prev_ns = st->types.cur_ns;
    st->types.cur_ns = st->modules.data[mid].namespace_sym;
    bool ok = resolve_enum_variants(st, mid, eid, decls.items[0].u.enum_decl.name,
                                    decls.items[0].u.enum_decl.repr,
                                    decls.items[0].u.enum_decl.variants,
                                    decls.items[0].u.enum_decl.variant_count);
    st->types.cur_ns = prev_ns;
    arena_restore(&st->scratch, mark);
    if (!ok) state_set_pending_enum(st, eid, mid, src);
    return ok;
}

bool ct_ensure_type_laid_out(CompileState *st, Type ty) {
    switch (type_kind(&st->types, ty)) {
        case TK_STRUCT: return ct_ensure_struct_laid_out(st, type_payload(&st->types, ty));
        case TK_ENUM:   return ct_ensure_enum_resolved(st, type_payload(&st->types, ty));
        case TK_OPTIONAL: return ct_ensure_type_laid_out(st, type_inner(&st->types, ty));
        case TK_ARRAY:  return ct_ensure_type_laid_out(st, st->types.arrays.data[type_payload(&st->types, ty)].elem);
        case TK_RESULT: {
            ResultDef rd = st->types.results.data[type_payload(&st->types, ty)];
            return ct_ensure_type_laid_out(st, rd.ok) && ct_ensure_type_laid_out(st, rd.err);
        }
        default: return true;
    }
}

bool ct_resolve_const(CompileState *st, ModuleId mod_id, Sym name, bool *found, Type *out_ty, const uint8_t **out_bytes, uint32_t *out_len) {
    ConstEntry *ce = mod_find_const(&st->modules.data[mod_id], name);
    if (!ce) {
        *found = false;
        return true;
    }
    if (ce->kind == CONST_READY) {
        *found = true;
        if (out_ty) *out_ty = ce->ty;
        if (out_bytes) *out_bytes = ce->bytes;
        if (out_len) *out_len = ce->byte_len;
        return true;
    }
    SourceRef src = ce->src;
    ArenaMark mark = arena_mark(&st->scratch);
    DeclList decls = {0};
    if (!parse_source(&st->scratch, state_source_slice(st, src), true, &decls, st->diag)) {
        arena_restore(&st->scratch, mark);
        return false;
    }
    Sym prev_ns = st->types.cur_ns;
    st->types.cur_ns = st->modules.data[mod_id].namespace_sym;
    Type cty = TYPE_NONE, actual_ty = TYPE_NONE;
    Buf bytes;
    buf_init(&bytes, 32);
    bool ok = ct_resolve_value_type(st, mod_id, decls.items[0].u.const_decl.ty, &cty) &&
              ct_ensure_type_laid_out(st, cty) &&
              ct_eval_expr(st, mod_id, decls.items[0].u.const_decl.value, cty, &actual_ty, &bytes);
    st->types.cur_ns = prev_ns;
    arena_restore(&st->scratch, mark);
    if (!ok) {
        buf_free(&bytes);
        return false;
    }
    uint8_t *stored = NULL;
    if (bytes.len > 0) {
        stored = (uint8_t *)arena_alloc_raw(&st->meta, bytes.len, 1);
        memcpy(stored, bytes.data, bytes.len);
    }
    uint32_t blen = (uint32_t)bytes.len;
    buf_free(&bytes);
    /* Reacquire pointer after possible module mutations */
    ce = mod_find_const(&st->modules.data[mod_id], name);
    ce->kind = CONST_READY;
    ce->ty = actual_ty;
    ce->bytes = stored;
    ce->byte_len = blen;
    *found = true;
    if (out_ty) *out_ty = actual_ty;
    if (out_bytes) *out_bytes = stored;
    if (out_len) *out_len = blen;
    return true;
}

bool ct_ensure_function_lowered(CompileState *st, FnId fn_id) {
    PendingFunction pf;
    if (!state_take_pending_fn(st, fn_id, &pf)) return true;
    ArenaMark mark = arena_mark(&st->scratch);
    DeclList decls = {0};
    if (!parse_source(&st->scratch, state_source_slice(st, pf.src), true, &decls, st->diag)) {
        arena_restore(&st->scratch, mark);
        return false;
    }
    const FnSigEntry *se = mod_find_sig(&st->modules.data[pf.module_id], pf.name);
    Signature sig = se->sig;
    Sym prev_ns = st->types.cur_ns;
    st->types.cur_ns = st->modules.data[pf.module_id].namespace_sym;
    Str fname = intern_get(&st->intern, pf.name);
    MirFunction mf;
    bool ok = lower_function(st, pf.module_id, decls.items[0].u.fn_decl.params, sig.params, sig.param_count,
                             sig.return_type, decls.items[0].u.fn_decl.body, decls.items[0].u.fn_decl.body_count,
                             false, fname.ptr, &mf);
    st->types.cur_ns = prev_ns;
    arena_restore(&st->scratch, mark);
    if (!ok) return false;
    st->functions.data[fn_id] = mf;
    return true;
}

static bool ensure_reachable_lowered(CompileState *st, FnId root) {
    FnIdVec queue;
    VEC_INIT(&queue);
    U64Map visited;
    u64map_init(&visited, 32);
    VEC_PUSH(&queue, root);
    u64map_put(&visited, root, 1);
    uint32_t head = 0;
    bool ok = true;
    while (head < queue.len) {
        FnId idx = queue.data[head++];
        if (!ct_ensure_function_lowered(st, idx)) { ok = false; break; }
        /* Collect callees before recursing */
        const MirFunction *f = &st->functions.data[idx];
        for (uint32_t i = 0; i < f->inst_count; i++) {
            if (f->insts[i].op == MIR_CALL) {
                FnId c = f->insts[i].u.call.callee;
                if (u64map_put(&visited, c, 1)) {
                    VEC_PUSH(&queue, c);
                }
            }
        }
    }
    VEC_FREE(&queue);
    u64map_free(&visited);
    return ok;
}

bool ct_eval_expr(CompileState *st, ModuleId mod_id, const Expr *expr, Type expected, Type *out_ty, Buf *out_bytes) {
    ArenaMark mark = arena_mark(&st->scratch);
    Lowerer l;
    lowerer_init(&l, st, mod_id, expected != TYPE_NONE ? expected : TY_VOID, true);
    Place p;
    Type ty = TYPE_NONE;
    bool ok = l_lower_expr(&l, expr, expected, &p, &ty);
    if (!ok) {
        lowerer_free(&l);
        arena_restore(&st->scratch, mark);
        return false;
    }
    if (ty != TY_VOID) {
        l_terminate(&l, (Terminator){TERM_RETURN, true, p, 0, 0});
    } else {
        l_terminate(&l, (Terminator){TERM_RETURN, false, {0, 0}, 0, 0});
    }
    MirFunction mf = lowerer_finalize(&l, NULL, 0, false, "<comptime>");
    lowerer_free(&l);

    FnId idx = st->functions.len;
    VEC_PUSH(&st->functions, mf);
    ok = ensure_reachable_lowered(st, idx);
    if (ok) {
        ok = eval_comptime_function(&st->rodata, st->functions.data, st->functions.len, idx, expr->span, out_bytes, st->diag);
    }
    /* CRITICAL: replace ephemeral comptime function slot with placeholder BEFORE restoring scratch, even on error! */
    st->functions.data[idx] = make_placeholder_fn();
    arena_restore(&st->scratch, mark);
    if (ok && out_ty) *out_ty = ty;
    return ok;
}

bool ct_eval_usize(CompileState *st, ModuleId mod_id, const Expr *expr, uint64_t *out) {
    Buf bytes;
    buf_init(&bytes, 16);
    Type ty = TYPE_NONE;
    bool ok = ct_eval_expr(st, mod_id, expr, TY_USIZE, &ty, &bytes);
    if (ok && bytes.len >= 8) {
        memcpy(out, bytes.data, 8);
    }
    buf_free(&bytes);
    return ok;
}

bool ct_eval_int_u64(CompileState *st, ModuleId mod_id, const Expr *expr, IntType repr, uint64_t *out) {
    Type ty = (repr == INT_U8) ? TY_U8 : (repr == INT_U16) ? TY_U16 : (repr == INT_U32) ? TY_U32 : TY_USIZE;
    Buf bytes;
    buf_init(&bytes, 16);
    Type actual = TYPE_NONE;
    bool ok = ct_eval_expr(st, mod_id, expr, ty, &actual, &bytes);
    if (ok) {
        uint64_t v = 0;
        uint32_t w = int_type_width(repr);
        if (bytes.len >= w) memcpy(&v, bytes.data, w);
        *out = v;
    }
    buf_free(&bytes);
    return ok;
}
