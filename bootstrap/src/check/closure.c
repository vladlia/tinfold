#include "check.h"

#define CLOSURE_HEADER_SIZE 16u
#define CLOSURE_PTR_SIZE 16u

bool l_capture(Lowerer *l, Sym name, Local *out) {
    ClosureEnv *env = l->closure;
    if (!env) return false;
    bool found = false;
    Local src = {0};
    for (int64_t i = (int64_t)env->outer_count - 1; i >= 0; i--) {
        if (env->outer_bindings[i].name == name) {
            src = env->outer_bindings[i].local;
            found = true;
            break;
        }
    }
    if (!found) return false;
    uint32_t width = types_width(&l->st->types, src.ty);
    uint32_t align = types_align(&l->st->types, src.ty);
    Place place = l_alloc_place(l, src.ty);
    uint32_t offset = align_up_u32(env->size, align);
    env->size = offset + width;
    if (env->capture_count >= env->capture_cap) {
        env->capture_cap = env->capture_cap ? env->capture_cap * 2 : 8;
        env->captures = (Capture *)xrealloc(env->captures, env->capture_cap * sizeof(Capture));
    }
    env->captures[env->capture_count++] = (Capture){src, offset};
    if (width > 0) {
        MirInst load = {.op = MIR_LOAD_PTR};
        load.u.unary_off.dst = place;
        load.u.unary_off.src = env->env;
        load.u.unary_off.offset = offset;
        if (l->prologue_len >= l->prologue_cap) {
            l->prologue_cap = l->prologue_cap ? l->prologue_cap * 2 : 8;
            l->prologue = (MirInst *)xrealloc(l->prologue, l->prologue_cap * sizeof(MirInst));
        }
        l->prologue[l->prologue_len++] = load;
    }
    Local loc = {place, src.ty};
    /* Cache in scope 0 (insert at front of bindings by appending to bindings; wait: lookup searches backward so inserting in scope 0 or pushing works if we track scope_marks!
       Actually if we're inside a nested block inside the closure, we want it in scope 0 so it persists after inner blocks pop!
       Let's insert at l->scope_marks[1] (end of scope 0) and bump scope_marks[1..scope_depth] by 1! */
    if (l->binding_len >= l->binding_cap) {
        l->binding_cap = l->binding_cap ? l->binding_cap * 2 : 32;
        l->bindings = (ScopeBinding *)xrealloc(l->bindings, l->binding_cap * sizeof(ScopeBinding));
    }
    uint32_t insert_pos = (l->scope_depth > 1) ? l->scope_marks[1] : l->binding_len;
    if (insert_pos < l->binding_len) {
        memmove(l->bindings + insert_pos + 1, l->bindings + insert_pos,
                (l->binding_len - insert_pos) * sizeof(ScopeBinding));
    }
    l->bindings[insert_pos] = (ScopeBinding){name, loc};
    l->binding_len++;
    for (uint32_t s = 1; s < l->scope_depth; s++) l->scope_marks[s]++;
    if (out) *out = loc;
    return true;
}

bool l_is_local(const Lowerer *l, Sym name) {
    for (uint32_t i = 0; i < l->binding_len; i++) {
        if (l->bindings[i].name == name) return true;
    }
    if (l->closure) {
        for (uint32_t i = 0; i < l->closure->outer_count; i++) {
            if (l->closure->outer_bindings[i].name == name) return true;
        }
    }
    return false;
}

static bool fun_target(const TypeTable *tt, Type expected, uint32_t *out_fid) {
    if (expected == TYPE_NONE) return false;
    Type ty = expected;
    Type inner = type_unwrap_optional(tt, ty);
    if (inner != TYPE_NONE) ty = inner;
    if (type_kind(tt, ty) == TK_RESULT) ty = tt->results.data[type_payload(tt, ty)].ok;
    if (type_kind(tt, ty) == TK_FUN) {
        *out_fid = type_payload(tt, ty);
        return true;
    }
    return false;
}

static void heap_copy(Lowerer *l, Place value, Type fun_ty, Place *out_p, Type *out_ty) {
    FunTypeDef fd = l->st->types.fun_types.data[type_payload(&l->st->types, fun_ty)];
    Type heap_ty = types_intern_fun(&l->st->types, FUN_HEAP, fd.params, fd.param_count, fd.ret);
    Place dst = l_alloc_place(l, heap_ty);
    MirInst ch = {.op = MIR_CLOSURE_HEAP};
    ch.u.pair.dst = dst;
    ch.u.pair.src = value;
    l_emit(l, ch);
    *out_p = dst;
    *out_ty = heap_ty;
}

static void plain_as_object(Lowerer *l, Place place, Type actual, FunFlavor flavor, Place *out_p, Type *out_ty) {
    FunTypeDef fd = l->st->types.fun_types.data[type_payload(&l->st->types, actual)];
    uint32_t offset = l_alloc_array(l, TY_USIZE, 2);
    MirInst cp = {.op = MIR_COPY};
    cp.u.pair.dst = (Place){offset, 8};
    cp.u.pair.src = place;
    l_emit(l, cp);
    MirInst sz = {.op = MIR_STORE, .sub0 = INT_USIZE};
    sz.u.store.place = (Place){offset + 8, 8};
    sz.u.store.val = CLOSURE_HEADER_SIZE;
    l_emit(l, sz);
    Type ref_ty = types_intern_fun(&l->st->types, FUN_REF, fd.params, fd.param_count, fd.ret);
    Place val = l_alloc_place(l, ref_ty);
    MirInst ao = {.op = MIR_ADDR_OF};
    ao.u.pair.dst = val;
    ao.u.pair.src = (Place){offset, CLOSURE_HEADER_SIZE};
    l_emit(l, ao);
    if (flavor == FUN_HEAP) {
        heap_copy(l, val, ref_ty, out_p, out_ty);
        return;
    }
    *out_p = val;
    *out_ty = ref_ty;
}

bool l_coerce_fun(Lowerer *l, Place place, Type actual, Type expected, Place *out_p, Type *out_ty) {
    if (type_kind(&l->st->types, actual) != TK_FUN) return false;
    uint32_t from = type_payload(&l->st->types, actual);
    uint32_t to = 0;
    if (!fun_target(&l->st->types, expected, &to) || from == to) return false;
    const FunTypeDef *src = &l->st->types.fun_types.data[from];
    const FunTypeDef *dst = &l->st->types.fun_types.data[to];
    if (src->ret != dst->ret || src->param_count != dst->param_count) return false;
    if (src->param_count > 0 && memcmp(src->params, dst->params, src->param_count * sizeof(Type)) != 0) return false;
    FunFlavor sf = src->flavor, df = dst->flavor;
    if (sf == FUN_HEAP && df == FUN_REF) {
        /* Find Type ID of `to` — easiest via intern_fun */
        *out_p = place;
        *out_ty = types_intern_fun(&l->st->types, df, dst->params, dst->param_count, dst->ret);
        return true;
    }
    if (sf == FUN_PLAIN) {
        plain_as_object(l, place, actual, df, out_p, out_ty);
        return true;
    }
    return false;
}

bool l_lower_closure(
    Lowerer *l, const ClosureParam *params, uint32_t pcnt, const TypeExpr *ret,
    bool is_block, const Expr *body_expr, Stmt *const *body_stmts, uint32_t bcnt,
    Type expected, Span span, Place *out_p, Type *out_ty
) {
    uint32_t target_fid = 0;
    bool has_target = fun_target(&l->st->types, expected, &target_fid);
    FunTypeDef target_def = {0};
    if (has_target) target_def = l->st->types.fun_types.data[target_fid];

    Type stack_pt[16];
    Type *ptypes = pcnt <= 16 ? stack_pt : (Type *)xmalloc(pcnt * sizeof(Type));
    bool ok = true;
    for (uint32_t i = 0; i < pcnt; i++) {
        if (params[i].ty) {
            ok = ct_resolve_value_type(l->st, l->module_id, params[i].ty, &ptypes[i]);
        } else if (has_target && i < target_def.param_count) {
            ptypes[i] = target_def.params[i];
        } else {
            diag_set(l->st->diag, "UNKNOWN_TYPE", params[i].name.span,
                     "cannot infer the type of closure parameter `%.*s`",
                     (int)params[i].name.text.len, params[i].name.text.ptr);
            ok = false;
        }
        if (!ok) break;
    }
    bool has_ret = false;
    Type ret_ty = TY_VOID;
    if (ok) {
        if (ret) {
            ok = ct_resolve_return_type(l->st, l->module_id, ret, &ret_ty);
            has_ret = true;
        } else if (has_target) {
            ret_ty = target_def.ret;
            has_ret = true;
        } else if (is_block) {
            ret_ty = TY_VOID;
            has_ret = true;
        }
    }
    if (!ok) {
        if (ptypes != stack_pt) free(ptypes);
        return false;
    }

    FnId index = l->st->functions.len;
    VEC_PUSH(&l->st->functions, make_placeholder_fn());

    ClosureEnv cenv;
    memset(&cenv, 0, sizeof(cenv));
    cenv.outer_count = l->binding_len;
    if (l->binding_len > 0) {
        cenv.outer_bindings = (ScopeBinding *)xmalloc(l->binding_len * sizeof(ScopeBinding));
        memcpy(cenv.outer_bindings, l->bindings, l->binding_len * sizeof(ScopeBinding));
    }
    cenv.env = (Place){0, CLOSURE_PTR_SIZE};
    cenv.size = CLOSURE_HEADER_SIZE;

    Lowerer inner;
    lowerer_init(&inner, l->st, l->module_id, has_ret ? ret_ty : TY_VOID, false);
    inner.frame_size = CLOSURE_PTR_SIZE;
    inner.closure = &cenv;

    Place stack_pp[17];
    Place *pp = (pcnt + 1) <= 17 ? stack_pp : (Place *)xmalloc((pcnt + 1) * sizeof(Place));
    pp[0] = cenv.env;
    for (uint32_t i = 0; i < pcnt; i++) {
        Place p = l_alloc_place(&inner, ptypes[i]);
        if (!l_define_local(&inner, params[i].name, (Local){p, ptypes[i]})) { ok = false; break; }
        pp[i + 1] = p;
    }

    if (ok) {
        if (is_block) {
            ok = l_lower_block(&inner, body_stmts, bcnt) && l_pop_scope(&inner);
            if (ok) {
                l_finish_body(&inner);
                ret_ty = inner.return_type;
            }
        } else if (has_ret && ret_ty == TY_VOID) {
            if (body_expr->kind == EX_CALL) {
                ok = l_lower_stmt_call(&inner, body_expr->u.call.callee, body_expr->u.call.type_args,
                                       body_expr->u.call.type_arg_count, body_expr->u.call.args,
                                       body_expr->u.call.arg_count, body_expr->span);
            } else {
                ok = l_discard(&inner, body_expr);
            }
            if (ok) ok = l_run_all_defers(&inner);
            if (ok) {
                l_terminate(&inner, (Terminator){TERM_RETURN, false, {0, 0}, 0, 0});
                ok = l_pop_scope(&inner);
            }
            ret_ty = TY_VOID;
        } else {
            Place ep;
            Type ety;
            ok = l_lower_take(&inner, body_expr, has_ret ? ret_ty : TYPE_NONE, &ep, &ety);
            if (ok) {
                Type final_ret = has_ret ? ret_ty : ety;
                if (final_ret == TY_VOID) {
                    diag_set(l->st->diag, "TYPE_MISMATCH", span, "closure body has no value");
                    ok = false;
                } else {
                    inner.return_type = final_ret;
                    ok = l_run_all_defers(&inner);
                    if (ok) {
                        l_terminate(&inner, (Terminator){TERM_RETURN, true, ep, 0, 0});
                        ok = l_pop_scope(&inner);
                    }
                    ret_ty = final_ret;
                }
            }
        }
    }

    if (ok) {
        char cname[32];
        snprintf(cname, sizeof(cname), "closure@%u", span.start);
        MirFunction mf = lowerer_finalize(&inner, pp, pcnt + 1, true, cname);
        l->st->functions.data[index] = mf;
    }
    lowerer_free(&inner);
    if (pp != stack_pp) free(pp);
    free(cenv.outer_bindings);
    if (!ok) {
        free(cenv.captures);
        if (ptypes != stack_pt) free(ptypes);
        return false;
    }

    Type fun_ty = types_intern_fun(&l->st->types, FUN_REF, ptypes, pcnt, ret_ty);
    if (ptypes != stack_pt) free(ptypes);

    /* Build callable object in enclosing frame (zero-init padding before captures) */
    uint32_t words = (cenv.size + 7u) / 8u;
    uint32_t off = l_alloc_array(l, TY_USIZE, words);
    Place obj = {off, cenv.size};
    MirInst z = {.op = MIR_ZERO};
    z.u.store.place = obj;
    l_emit(l, z);
    MirInst s0 = {.op = MIR_STORE, .sub0 = INT_USIZE};
    s0.u.store.place = (Place){off, 8};
    s0.u.store.val = index;
    l_emit(l, s0);
    MirInst s1 = {.op = MIR_STORE, .sub0 = INT_USIZE};
    s1.u.store.place = (Place){off + 8, 8};
    s1.u.store.val = cenv.size;
    l_emit(l, s1);
    for (uint32_t i = 0; i < cenv.capture_count; i++) {
        if (cenv.captures[i].src.place.width == 0) continue;
        MirInst cp = {.op = MIR_COPY};
        cp.u.pair.dst = (Place){off + cenv.captures[i].offset, cenv.captures[i].src.place.width};
        cp.u.pair.src = cenv.captures[i].src.place;
        l_emit(l, cp);
    }
    free(cenv.captures);

    Place value = l_alloc_place(l, fun_ty);
    MirInst ao = {.op = MIR_ADDR_OF};
    ao.u.pair.dst = value;
    ao.u.pair.src = obj;
    l_emit(l, ao);

    if (has_target && target_def.flavor == FUN_HEAP) {
        Place hp;
        Type hty;
        heap_copy(l, value, fun_ty, &hp, &hty);
        return l_wrap_if_needed(l, hp, hty, expected, span, out_p, out_ty);
    }
    return l_wrap_if_needed(l, value, fun_ty, expected, span, out_p, out_ty);
}

bool l_lower_closure_heap(Lowerer *l, Expr *const *args, uint32_t acnt, Type expected, Span span, Place *out_p, Type *out_ty) {
    if (acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected one closure");
        return false;
    }
    Type hint = TYPE_NONE;
    uint32_t fid = 0;
    if (fun_target(&l->st->types, expected, &fid)) {
        FunTypeDef fd = l->st->types.fun_types.data[fid];
        hint = types_intern_fun(&l->st->types, FUN_REF, fd.params, fd.param_count, fd.ret);
    }
    Place val;
    Type ty;
    if (!l_lower_expr(l, args[0], hint, &val, &ty)) return false;
    Place hp;
    Type hty;
    heap_copy(l, val, ty, &hp, &hty);
    Type res_ty = types_intern_result(&l->st->types, hty, TY_ALLOC_ERR);
    Place rp;
    Type rty;
    if (!l_wrap_if_needed(l, hp, hty, res_ty, span, &rp, &rty)) return false;
    return l_wrap_if_needed(l, rp, rty, expected, span, out_p, out_ty);
}

bool l_value_callee(
    Lowerer *l, Place place, Type ty, Text name, Expr *const *args, uint32_t acnt, Span span,
    Callee *out_target, Place **out_args, uint32_t *out_arg_cnt, Type *out_ret
) {
    if (type_kind(&l->st->types, ty) != TK_FUN) {
        diag_set(l->st->diag, "UNKNOWN_FUNCTION", name.span, "`%.*s` is a local variable, not a function",
                 (int)name.text.len, name.text.ptr);
        return false;
    }
    FunTypeDef fd = l->st->types.fun_types.data[type_payload(&l->st->types, ty)];
    Signature sig = {0, fd.params, fd.param_count, fd.ret};
    char disp[128];
    snprintf(disp, sizeof(disp), "%.*s", (int)name.text.len, name.text.ptr);
    if (!l_lower_call_args(l, disp, &sig, args, acnt, span, out_args, out_arg_cnt)) return false;
    out_target->kind = (fd.flavor == FUN_PLAIN) ? CALLEE_INDIRECT : CALLEE_OBJECT;
    out_target->place = place;
    out_target->fn_id = 0;
    *out_ret = fd.ret;
    return true;
}

bool l_call_value(Lowerer *l, Place place, Type ty, Expr *const *args, uint32_t acnt, Type expected, Span span, Place *out_p, Type *out_ty) {
    Text name = {str_from_cstr("function value"), span};
    Callee target;
    Place *ap = NULL;
    uint32_t ap_cnt = 0;
    Type ret = TY_VOID;
    if (!l_value_callee(l, place, ty, name, args, acnt, span, &target, &ap, &ap_cnt, &ret)) return false;
    if (ret == TY_VOID) {
        l_emit_call(l, target, ap, ap_cnt, false, (Place){0, 0}, span);
        *out_p = (Place){0, 0};
        *out_ty = TY_VOID;
        return true;
    }
    Place dst = l_alloc_place(l, ret);
    l_emit_call(l, target, ap, ap_cnt, true, dst, span);
    return l_wrap_if_needed(l, dst, ret, expected, span, out_p, out_ty);
}

bool l_index_local_place(Lowerer *l, Local local, Place index, Span span, Place *out_p, Type *out_ty) {
    Place slice = {0, 0};
    Type elem = TYPE_NONE;
    TypeKind k = type_kind(&l->st->types, local.ty);
    if (k == TK_BUFFER) {
        elem = type_inner(&l->st->types, local.ty);
        Type sty = types_intern_slice(&l->st->types, elem);
        slice = l_alloc_place(l, sty);
        MirInst bas = {.op = MIR_BUFFER_AS_SLICE, .flag = 0};
        bas.u.pair.dst = slice;
        bas.u.pair.src = local.place;
        l_emit(l, bas);
    } else if (k == TK_SLICE || k == TK_MUT_SLICE) {
        slice = local.place;
        elem = type_inner(&l->st->types, local.ty);
    } else if (k == TK_ARRAY) {
        ArrayDef ad = l->st->types.arrays.data[type_payload(&l->st->types, local.ty)];
        elem = ad.elem;
        Type sty = types_intern_slice(&l->st->types, elem);
        slice = l_alloc_place(l, sty);
        MirInst fs = {.op = MIR_FRAME_SLICE};
        fs.u.frame_slice.dst = slice;
        fs.u.frame_slice.offset = local.place.offset;
        fs.u.frame_slice.len = ad.len;
        l_emit(l, fs);
    } else {
        Buf b; buf_init(&b, 32);
        diag_set(l->st->diag, "TYPE_MISMATCH", span, "cannot index `%s`",
                 types_name_cstr(&l->st->types, local.ty, &b));
        buf_free(&b);
        return false;
    }
    Place dst = l_alloc_place(l, elem);
    MirInst si = {.op = MIR_SLICE_INDEX, .span = span};
    si.u.elem_op.a = dst;
    si.u.elem_op.b = slice;
    si.u.elem_op.c = index;
    si.u.elem_op.elem_size = types_width(&l->st->types, elem);
    l_emit(l, si);
    *out_p = dst;
    *out_ty = elem;
    return true;
}

bool l_index_local(Lowerer *l, Local local, Text index, Span span, Place *out_p, Type *out_ty) {
    Local iloc;
    if (!l_lookup_local_checked(l, index, &iloc)) return false;
    return l_index_local_place(l, local, iloc.place, span, out_p, out_ty);
}

bool l_lower_value_call(Lowerer *l, const Expr *callee, Expr *const *args, uint32_t acnt, Type expected, Span span, Place *out_p, Type *out_ty) {
    Place p;
    Type ty;
    if (!l_lower_expr(l, callee, TYPE_NONE, &p, &ty)) return false;
    return l_call_value(l, p, ty, args, acnt, expected, span, out_p, out_ty);
}
