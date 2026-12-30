#include "check.h"

static bool expression_path(const Expr *expr, Buf *out) {
    if (expr->kind == EX_VAR) {
        buf_push_bytes(out, expr->u.text.text.ptr, expr->u.text.text.len);
        return true;
    }
    if (expr->kind == EX_FIELD) {
        if (!expression_path(expr->u.field.target, out)) return false;
        buf_push_byte(out, '.');
        buf_push_bytes(out, expr->u.field.field.text.ptr, expr->u.field.field.text.len);
        return true;
    }
    return false;
}

static Type shape_type(TypeTable *tt, Shape shape) {
    switch (shape) {
        case SHAPE_USIZE: return TY_USIZE;
        case SHAPE_U8: return TY_U8;
        case SHAPE_BOOL: return TY_BOOL;
        case SHAPE_BYTES: return TY_SLICE_U8;
        case SHAPE_MUT_BYTES: return types_intern_mut_slice(tt, TY_U8);
        case SHAPE_BUFFER_REF: return types_intern_mut_ref(tt, types_intern_buffer(tt, TY_U8));
        case SHAPE_OPT_USIZE: return types_intern_optional(tt, TY_USIZE);
        case SHAPE_OPT_U8: return types_intern_optional(tt, TY_U8);
        case SHAPE_VOID: return TY_VOID;
    }
    return TY_VOID;
}

bool l_lower_sys_call(Lowerer *l, Text callee, Expr *const *args, uint32_t acnt,
                      Type expected, Span span, Place *out_p, Type *out_ty) {
    const IntrinsicSpec *spec = tables_intrinsic_str(callee.text);
    if (!spec) {
        diag_set(l->st->diag, "UNKNOWN_FUNCTION", callee.span,
                 "unknown intrinsic `%.*s`", (int)callee.text.len, callee.text.ptr);
        return false;
    }
    if (acnt != spec->param_count) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "`%.*s` expects %u argument(s), found %u",
                 (int)callee.text.len, callee.text.ptr, spec->param_count, acnt);
        return false;
    }
    Place arg_places[4];
    for (uint32_t i = 0; i < acnt; i++) {
        Type pty = shape_type(&l->st->types, spec->params[i]);
        Type got;
        if (!l_lower_expr(l, args[i], pty, &arg_places[i], &got)) return false;
    }
    Type ret_ty = shape_type(&l->st->types, spec->ret);
    bool has_dst = (ret_ty != TY_VOID);
    Place dst = has_dst ? l_alloc_place(l, ret_ty) : (Place){0, 0};
    uint32_t poff = (spec->ret == SHAPE_OPT_USIZE || spec->ret == SHAPE_OPT_U8)
                        ? types_payload_offset(&l->st->types, ret_ty)
                        : 0;
    uint32_t astart = l_push_args(l, arg_places, acnt);
    MirInst inst = {0};
    inst.op = MIR_SYS;
    inst.sub0 = (uint8_t)spec->op;
    inst.sub1 = has_dst ? 1u : 0u;
    inst.u.call.dst = dst;
    inst.u.call.args_start = astart;
    inst.u.call.args_len = acnt;
    inst.u.call.payload_offset = poff;
    l_emit(l, inst);
    return l_wrap_if_needed(l, dst, ret_ty, expected, span, out_p, out_ty);
}

static bool mut_buffer_elem(const TypeTable *tt, Type ty, Type *out_elem) {
    if (type_kind(tt, ty) == TK_MUT_REF) {
        Type inner = type_inner(tt, ty);
        if (type_kind(tt, inner) == TK_BUFFER) {
            *out_elem = type_inner(tt, inner);
            return true;
        }
    }
    return false;
}

static bool lower_buf_ref_arg(Lowerer *l, Str name, const Expr *arg, Place *out_ptr, Type *out_elem) {
    Place ptr;
    Type pty;
    if (!l_lower_expr(l, arg, TYPE_NONE, &ptr, &pty)) return false;
    if (mut_buffer_elem(&l->st->types, pty, out_elem)) {
        *out_ptr = ptr;
        return true;
    }
    Buf tb;
    buf_init(&tb, 64);
    diag_set(l->st->diag, "TYPE_MISMATCH", arg->span,
             "`%.*s` requires `&!VecBuffer[T]`, found `%s`",
             (int)name.len, name.ptr, types_name_cstr(&l->st->types, pty, &tb));
    buf_free(&tb);
    return false;
}

static bool lower_heap_free(Lowerer *l, Expr *const *args, uint32_t acnt, Span span) {
    if (acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span, "`heap_free` expects 1 argument, found %u", acnt);
        return false;
    }
    Place bp;
    Type bty;
    if (!l_lower_take(l, args[0], TYPE_NONE, &bp, &bty)) return false;
    if (type_kind(&l->st->types, bty) != TK_BUFFER) {
        Buf tb;
        buf_init(&tb, 64);
        diag_set(l->st->diag, "TYPE_MISMATCH", args[0]->span,
                 "`heap_free` requires an owned buffer, found `%s`",
                 types_name_cstr(&l->st->types, bty, &tb));
        buf_free(&tb);
        return false;
    }
    MirInst inst = {0};
    inst.op = MIR_HEAP_FREE;
    inst.span = span;
    inst.u.store.place = bp;
    l_emit(l, inst);
    return true;
}

static bool raw_slot(Lowerer *l, const Expr *arg, Place *out_ptr, Type *out_ty) {
    Place ptr;
    Type ty;
    if (!l_lower_expr(l, arg, TYPE_NONE, &ptr, &ty)) return false;
    if (type_kind(&l->st->types, ty) != TK_MUT_REF) {
        diag_set(l->st->diag, "TYPE_MISMATCH", arg->span, "expected a slot reference");
        return false;
    }
    *out_ptr = ptr;
    *out_ty = type_inner(&l->st->types, ty);
    return true;
}

static bool lower_raw_slot_init(Lowerer *l, Expr *const *args, uint32_t acnt, Span span) {
    if (acnt != 2) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected a slot and a value");
        return false;
    }
    Place ptr;
    Type ty;
    if (!raw_slot(l, args[0], &ptr, &ty)) return false;
    Place src;
    Type got;
    if (!l_lower_take(l, args[1], ty, &src, &got)) return false;
    MirInst sp = {0};
    sp.op = MIR_STORE_PTR;
    sp.u.unary_off.dst = ptr;
    sp.u.unary_off.src = src;
    sp.u.unary_off.offset = 0;
    l_emit(l, sp);
    return true;
}

static bool lower_push_within_cap(Lowerer *l, Expr *const *args, uint32_t acnt, Span span) {
    if (acnt != 2) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "`push_within_cap` expects 2 arguments, found %u", acnt);
        return false;
    }
    Place ptr;
    Type elem_ty;
    if (!lower_buf_ref_arg(l, str_from_cstr("push_within_cap"), args[0], &ptr, &elem_ty)) return false;
    Place vp;
    Type got;
    if (!l_lower_take(l, args[1], elem_ty, &vp, &got)) return false;
    MirInst inst = {0};
    inst.op = MIR_HEAP_PUSH;
    inst.span = span;
    inst.u.elem_op.a = ptr;
    inst.u.elem_op.b = vp;
    inst.u.elem_op.elem_size = types_width(&l->st->types, elem_ty);
    l_emit(l, inst);
    return true;
}

static bool lower_extend_within_cap(Lowerer *l, Expr *const *args, uint32_t acnt, Span span) {
    if (acnt != 2) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "`extend_within_cap` expects 2 arguments, found %u", acnt);
        return false;
    }
    Place ptr;
    Type elem_ty;
    if (!lower_buf_ref_arg(l, str_from_cstr("extend_within_cap"), args[0], &ptr, &elem_ty)) return false;
    Type slice_ty = types_intern_slice(&l->st->types, elem_ty);
    Place src;
    Type got;
    if (!l_lower_expr(l, args[1], slice_ty, &src, &got)) return false;
    MirInst inst = {0};
    inst.op = MIR_HEAP_EXTEND;
    inst.span = span;
    inst.u.elem_op.a = ptr;
    inst.u.elem_op.b = src;
    inst.u.elem_op.elem_size = types_width(&l->st->types, elem_ty);
    l_emit(l, inst);
    return true;
}

static bool lower_heap_alloc_call(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt,
                                  Expr *const *args, uint32_t acnt, bool init_len,
                                  Type expected, Span span, Place *out_p, Type *out_ty) {
    if (tcnt != 1 || acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "`%.*s` expects 1 type argument and 1 size argument",
                 (int)callee.text.len, callee.text.ptr);
        return false;
    }
    Type elem_ty;
    if (!ct_resolve_value_type(l->st, l->module_id, targs[0], &elem_ty)) return false;
    if (!ct_ensure_type_laid_out(l->st, elem_ty)) return false;
    uint32_t esz = types_width(&l->st->types, elem_ty);
    Place cap_p;
    Type got;
    if (!l_lower_expr(l, args[0], TY_USIZE, &cap_p, &got)) return false;
    Type buf_ty = types_intern_buffer(&l->st->types, elem_ty);
    Type res_ty = types_intern_result(&l->st->types, buf_ty, TY_ALLOC_ERR);
    uint32_t rid = type_payload(&l->st->types, res_ty);
    uint32_t poff = l->st->types.results.data[rid].payload_offset;
    Place dst = l_alloc_place(l, res_ty);
    MirInst inst = {0};
    inst.op = MIR_HEAP_RESERVE;
    inst.flag = init_len ? 1u : 0u;
    inst.u.elem_op.a = dst;
    inst.u.elem_op.b = cap_p;
    inst.u.elem_op.elem_size = esz;
    inst.u.elem_op.payload_offset = poff;
    l_emit(l, inst);
    return l_wrap_if_needed(l, dst, res_ty, expected, span, out_p, out_ty);
}

static bool lower_buf_reserve_like(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt,
                                   Expr *const *args, uint32_t acnt,
                                   Type expected, Span span, Place *out_p, Type *out_ty) {
    if (tcnt != 1 || acnt != 2) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "`%.*s` expects 1 type argument and 2 arguments",
                 (int)callee.text.len, callee.text.ptr);
        return false;
    }
    Type elem_ty;
    if (!ct_resolve_value_type(l->st, l->module_id, targs[0], &elem_ty)) return false;
    if (!ct_ensure_type_laid_out(l->st, elem_ty)) return false;
    uint32_t esz = types_width(&l->st->types, elem_ty);
    Place ign_p;
    Type ign_t;
    if (!l_lower_expr(l, args[0], TYPE_NONE, &ign_p, &ign_t)) return false;
    Place cap_p;
    Type got;
    if (!l_lower_expr(l, args[1], TY_USIZE, &cap_p, &got)) return false;
    Type buf_ty = types_intern_buffer(&l->st->types, elem_ty);
    Type res_ty = types_intern_result(&l->st->types, buf_ty, TY_ALLOC_ERR);
    uint32_t rid = type_payload(&l->st->types, res_ty);
    uint32_t poff = l->st->types.results.data[rid].payload_offset;
    Place dst = l_alloc_place(l, res_ty);
    MirInst inst = {0};
    inst.op = MIR_HEAP_RESERVE;
    inst.flag = 0;
    inst.u.elem_op.a = dst;
    inst.u.elem_op.b = cap_p;
    inst.u.elem_op.elem_size = esz;
    inst.u.elem_op.payload_offset = poff;
    l_emit(l, inst);
    return l_wrap_if_needed(l, dst, res_ty, expected, span, out_p, out_ty);
}

static bool lower_buf_empty(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt,
                            uint32_t acnt, Type expected, Span span, Place *out_p, Type *out_ty) {
    if (tcnt != 1 || acnt != 0) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "`%.*s` expects 1 type argument and 0 arguments",
                 (int)callee.text.len, callee.text.ptr);
        return false;
    }
    Type elem_ty;
    if (!ct_resolve_value_type(l->st, l->module_id, targs[0], &elem_ty)) return false;
    if (!ct_ensure_type_laid_out(l->st, elem_ty)) return false;
    uint32_t esz = types_width(&l->st->types, elem_ty);
    Place cap_p = l_alloc_place(l, TY_USIZE);
    MirInst st0 = {0};
    st0.op = MIR_STORE;
    st0.sub0 = INT_USIZE;
    st0.u.store.place = cap_p;
    st0.u.store.val = 0;
    l_emit(l, st0);

    Type buf_ty = types_intern_buffer(&l->st->types, elem_ty);
    Type res_ty = types_intern_result(&l->st->types, buf_ty, TY_ALLOC_ERR);
    uint32_t rid = type_payload(&l->st->types, res_ty);
    uint32_t poff = l->st->types.results.data[rid].payload_offset;
    Place tmp = l_alloc_place(l, res_ty);
    MirInst hr = {0};
    hr.op = MIR_HEAP_RESERVE;
    hr.flag = 0;
    hr.u.elem_op.a = tmp;
    hr.u.elem_op.b = cap_p;
    hr.u.elem_op.elem_size = esz;
    hr.u.elem_op.payload_offset = poff;
    l_emit(l, hr);

    Place dst = l_alloc_place(l, buf_ty);
    MirInst cp = {0};
    cp.op = MIR_COPY;
    cp.u.pair.dst = dst;
    cp.u.pair.src = (Place){tmp.offset + poff, dst.width};
    l_emit(l, cp);
    return l_wrap_if_needed(l, dst, buf_ty, expected, span, out_p, out_ty);
}

static bool lower_heap_grow(Lowerer *l, Expr *const *args, uint32_t acnt, bool raw,
                            Type expected, Span span, Place *out_p, Type *out_ty) {
    if (acnt != 2) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span, "`heap_grow` expects 2 arguments, found %u", acnt);
        return false;
    }
    Place buf_ptr;
    Type elem_ty;
    if (!lower_buf_ref_arg(l, str_from_cstr("heap_grow"), args[0], &buf_ptr, &elem_ty)) return false;
    Place cap_p;
    Type got;
    if (!l_lower_expr(l, args[1], TY_USIZE, &cap_p, &got)) return false;
    Type res_ty = types_intern_result(&l->st->types, TY_VOID, TY_ALLOC_ERR);
    Place dst = l_alloc_place(l, res_ty);
    MirInst inst = {0};
    inst.op = MIR_HEAP_GROW;
    inst.flag = raw ? 1u : 0u;
    inst.span = span;
    inst.u.elem_op.a = dst;
    inst.u.elem_op.b = buf_ptr;
    inst.u.elem_op.c = cap_p;
    inst.u.elem_op.elem_size = types_width(&l->st->types, elem_ty);
    l_emit(l, inst);
    return l_wrap_if_needed(l, dst, res_ty, expected, span, out_p, out_ty);
}

static bool lower_raw_view(Lowerer *l, Expr *const *args, uint32_t acnt,
                           Type expected, Span span, Place *out_p, Type *out_ty) {
    if (acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected one buffer reference");
        return false;
    }
    Place ptr;
    Type rty;
    if (!l_lower_expr(l, args[0], TYPE_NONE, &ptr, &rty)) return false;
    if (type_kind(&l->st->types, rty) != TK_MUT_REF ||
        type_kind(&l->st->types, type_inner(&l->st->types, rty)) != TK_BUFFER) {
        diag_set(l->st->diag, "TYPE_MISMATCH", span, "expected a buffer reference");
        return false;
    }
    Type buf_ty = type_inner(&l->st->types, rty);
    Type elem_ty = type_inner(&l->st->types, buf_ty);
    Place hdr = l_alloc_place(l, buf_ty);
    MirInst lp = {0};
    lp.op = MIR_LOAD_PTR;
    lp.u.unary_off.dst = hdr;
    lp.u.unary_off.src = ptr;
    lp.u.unary_off.offset = 0;
    l_emit(l, lp);
    Type ms_ty = types_intern_mut_slice(&l->st->types, elem_ty);
    Place dst = l_alloc_place(l, ms_ty);
    MirInst bas = {0};
    bas.op = MIR_BUFFER_AS_SLICE;
    bas.flag = 1;
    bas.u.pair.dst = dst;
    bas.u.pair.src = hdr;
    l_emit(l, bas);
    return l_wrap_if_needed(l, dst, ms_ty, expected, span, out_p, out_ty);
}

static bool lower_raw_slot_take(Lowerer *l, Expr *const *args, uint32_t acnt,
                                Type expected, Span span, Place *out_p, Type *out_ty) {
    if (acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected one slot reference");
        return false;
    }
    Place ptr;
    Type ty;
    if (!raw_slot(l, args[0], &ptr, &ty)) return false;
    Place dst = l_alloc_place(l, ty);
    MirInst lp = {0};
    lp.op = MIR_LOAD_PTR;
    lp.u.unary_off.dst = dst;
    lp.u.unary_off.src = ptr;
    lp.u.unary_off.offset = 0;
    l_emit(l, lp);
    return l_wrap_if_needed(l, dst, ty, expected, span, out_p, out_ty);
}

static bool lower_pop(Lowerer *l, Expr *const *args, uint32_t acnt,
                      Type expected, Span span, Place *out_p, Type *out_ty) {
    if (acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span, "`pop` expects 1 argument, found %u", acnt);
        return false;
    }
    Place buf_ptr;
    Type elem_ty;
    if (!lower_buf_ref_arg(l, str_from_cstr("pop"), args[0], &buf_ptr, &elem_ty)) return false;
    Type opt_ty = types_intern_optional(&l->st->types, elem_ty);
    Place dst = l_alloc_place(l, opt_ty);
    MirInst inst = {0};
    inst.op = MIR_HEAP_POP;
    inst.u.elem_op.a = dst;
    inst.u.elem_op.b = buf_ptr;
    inst.u.elem_op.elem_size = types_width(&l->st->types, elem_ty);
    inst.u.elem_op.payload_offset = types_payload_offset(&l->st->types, opt_ty);
    l_emit(l, inst);
    return l_wrap_if_needed(l, dst, opt_ty, expected, span, out_p, out_ty);
}

static bool lower_opt_borrow(Lowerer *l, Expr *const *args, uint32_t acnt,
                             Type expected, Span span, Place *out_p, Type *out_ty) {
    if (acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected one optional reference");
        return false;
    }
    Place ptr;
    Type ty;
    if (!l_lower_expr(l, args[0], TYPE_NONE, &ptr, &ty)) return false;
    if (type_kind(&l->st->types, ty) != TK_MUT_REF) {
        diag_set(l->st->diag, "TYPE_MISMATCH", span, "expected a reference to an optional");
        return false;
    }
    Type optional = type_inner(&l->st->types, ty);
    Type inner = type_unwrap_optional(&l->st->types, optional);
    if (inner == TYPE_NONE) {
        diag_set(l->st->diag, "TYPE_MISMATCH", span, "expected a reference to an optional");
        return false;
    }
    Type ref_ty = types_intern_mut_ref(&l->st->types, inner);
    Type result = types_intern_optional(&l->st->types, ref_ty);
    Place dst = l_alloc_place(l, result);
    Place tag = l_alloc_place(l, TY_BOOL);
    uint32_t present = l_new_block(l);
    uint32_t done = l_new_block(l);
    MirInst sn = {0};
    sn.op = MIR_STORE_NONE;
    sn.u.store.place = dst;
    l_emit(l, sn);
    MirInst lp = {0};
    lp.op = MIR_LOAD_PTR;
    lp.u.unary_off.dst = tag;
    lp.u.unary_off.src = ptr;
    lp.u.unary_off.offset = 0;
    l_emit(l, lp);
    l_terminate(l, (Terminator){.kind = TERM_BRANCH, .place = tag, .target = present, .else_target = done});

    l_switch_to(l, present);
    Place value = l_alloc_place(l, ref_ty);
    MirInst po = {0};
    po.op = MIR_PTR_OFFSET;
    po.u.unary_off.dst = value;
    po.u.unary_off.src = ptr;
    po.u.unary_off.offset = types_payload_offset(&l->st->types, optional);
    l_emit(l, po);
    MirInst ws = {0};
    ws.op = MIR_WRAP_SOME;
    ws.u.unary_off.dst = dst;
    ws.u.unary_off.src = value;
    ws.u.unary_off.offset = types_payload_offset(&l->st->types, result);
    l_emit(l, ws);
    l_terminate(l, (Terminator){.kind = TERM_GOTO, .target = done});

    l_switch_to(l, done);
    return l_wrap_if_needed(l, dst, result, expected, span, out_p, out_ty);
}

static bool lower_mem_replace(Lowerer *l, Expr *const *args, uint32_t acnt,
                              Type expected, Span span, Place *out_p, Type *out_ty) {
    if (acnt != 2) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected a reference and replacement");
        return false;
    }
    Place ptr;
    Type ty;
    if (!l_lower_expr(l, args[0], TYPE_NONE, &ptr, &ty)) return false;
    if (type_kind(&l->st->types, ty) != TK_MUT_REF) {
        diag_set(l->st->diag, "TYPE_MISMATCH", span, "expected a mutable reference");
        return false;
    }
    Type inner = type_inner(&l->st->types, ty);
    Place src;
    Type got;
    if (!l_lower_take(l, args[1], inner, &src, &got)) return false;
    Place dst = l_alloc_place(l, inner);
    MirInst lp = {0};
    lp.op = MIR_LOAD_PTR;
    lp.u.unary_off.dst = dst;
    lp.u.unary_off.src = ptr;
    lp.u.unary_off.offset = 0;
    l_emit(l, lp);
    MirInst sp = {0};
    sp.op = MIR_STORE_PTR;
    sp.u.unary_off.dst = ptr;
    sp.u.unary_off.src = src;
    sp.u.unary_off.offset = 0;
    l_emit(l, sp);
    return l_wrap_if_needed(l, dst, inner, expected, span, out_p, out_ty);
}

static bool lower_bit_count(Lowerer *l, BinOp op, Str name, Expr *const *args, uint32_t acnt,
                            Type expected, Span span, Place *out_p, Type *out_ty) {
    if (acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "`%.*s` takes 1 argument(s), found %u", (int)name.len, name.ptr, acnt);
        return false;
    }
    Place ap;
    Type got;
    if (!l_lower_expr(l, args[0], TY_USIZE, &ap, &got)) return false;
    Place dst = l_alloc_place(l, TY_USIZE);
    MirInst bi = {0};
    bi.op = MIR_BINARY;
    bi.sub0 = (uint8_t)op;
    bi.span = span;
    bi.u.bin.dst = dst;
    bi.u.bin.left = ap;
    bi.u.bin.right = ap;
    l_emit(l, bi);
    return l_wrap_if_needed(l, dst, TY_USIZE, expected, span, out_p, out_ty);
}

static bool lower_checked_call(Lowerer *l, Text callee, BinOp op, Expr *const *args, uint32_t acnt,
                               Type value_expected, Type expected, Span span, Place *out_p, Type *out_ty) {
    if (acnt != 2) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "builtin `%.*s` expects 2 arguments, found %u",
                 (int)callee.text.len, callee.text.ptr, acnt);
        return false;
    }
    Type hint = (value_expected != TYPE_NONE && type_is_integer(value_expected)) ? value_expected : TYPE_NONE;
    Place lp;
    Type ty;
    if (!l_lower_expr(l, args[0], hint, &lp, &ty)) return false;
    if (!type_is_integer(ty)) {
        Buf tb;
        buf_init(&tb, 64);
        diag_set(l->st->diag, "TYPE_MISMATCH", args[0]->span,
                 "`%.*s` requires integer operands, found `%s`",
                 (int)callee.text.len, callee.text.ptr, types_name_cstr(&l->st->types, ty, &tb));
        buf_free(&tb);
        return false;
    }
    Place rp;
    Type rty;
    if (!l_lower_expr(l, args[1], ty, &rp, &rty)) return false;
    Type opt_ty = types_intern_optional(&l->st->types, ty);
    Place dst = l_alloc_place(l, opt_ty);
    MirInst cb = {0};
    cb.op = MIR_CHECKED_BINARY;
    cb.sub0 = (uint8_t)op;
    cb.u.bin.dst = dst;
    cb.u.bin.left = lp;
    cb.u.bin.right = rp;
    cb.u.bin.payload_offset = types_payload_offset(&l->st->types, opt_ty);
    l_emit(l, cb);
    return l_wrap_if_needed(l, dst, opt_ty, expected, span, out_p, out_ty);
}

static bool lower_meta_layout(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt,
                              uint32_t acnt, bool is_size, Type expected, Span span, Place *out_p, Type *out_ty) {
    if (tcnt != 1 || acnt != 0) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "`%.*s` expects 1 type argument and 0 arguments",
                 (int)callee.text.len, callee.text.ptr);
        return false;
    }
    Type ty;
    if (!ct_resolve_value_type(l->st, l->module_id, targs[0], &ty)) return false;
    if (!ct_ensure_type_laid_out(l->st, ty)) return false;
    uint64_t val = is_size ? (uint64_t)types_target_size(&l->st->types, ty)
                           : (uint64_t)types_target_align(&l->st->types, ty);
    Place place = l_alloc_place(l, TY_USIZE);
    MirInst st = {0};
    st.op = MIR_STORE;
    st.sub0 = INT_USIZE;
    st.u.store.place = place;
    st.u.store.val = val;
    l_emit(l, st);
    return l_wrap_if_needed(l, place, TY_USIZE, expected, span, out_p, out_ty);
}

static bool lower_meta_publish_slice(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt,
                                     Expr *const *args, uint32_t acnt,
                                     Type expected, Span span, Place *out_p, Type *out_ty) {
    if (tcnt != 1 || acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "`%.*s` expects 1 type argument and 1 argument",
                 (int)callee.text.len, callee.text.ptr);
        return false;
    }
    Type elem_ty;
    if (!ct_resolve_value_type(l->st, l->module_id, targs[0], &elem_ty)) return false;
    if (!ct_ensure_type_laid_out(l->st, elem_ty)) return false;
    Type slice_ty = types_intern_slice(&l->st->types, elem_ty);
    Place sp;
    Type got;
    if (!l_lower_expr(l, args[0], slice_ty, &sp, &got)) return false;
    Place dst = l_alloc_place(l, slice_ty);
    MirInst inst = {0};
    inst.op = MIR_PUBLISH_SLICE;
    inst.u.publish.dst = dst;
    inst.u.publish.src = sp;
    inst.u.publish.size = types_width(&l->st->types, elem_ty);
    inst.u.publish.align = types_align(&l->st->types, elem_ty);
    l_emit(l, inst);
    return l_wrap_if_needed(l, dst, slice_ty, expected, span, out_p, out_ty);
}

static bool lower_meta_publish_value(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt,
                                     Expr *const *args, uint32_t acnt,
                                     Type expected, Span span, Place *out_p, Type *out_ty) {
    if (tcnt != 1 || acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "`%.*s` expects 1 type argument and 1 argument",
                 (int)callee.text.len, callee.text.ptr);
        return false;
    }
    Type val_ty;
    if (!ct_resolve_value_type(l->st, l->module_id, targs[0], &val_ty)) return false;
    if (!ct_ensure_type_laid_out(l->st, val_ty)) return false;
    Type ref_ty = types_intern_mut_ref(&l->st->types, val_ty);
    Place pp;
    Type got;
    if (!l_lower_expr(l, args[0], ref_ty, &pp, &got)) return false;
    Place dst = l_alloc_place(l, ref_ty);
    MirInst inst = {0};
    inst.op = MIR_PUBLISH_VALUE;
    inst.u.publish.dst = dst;
    inst.u.publish.src = pp;
    inst.u.publish.size = types_width(&l->st->types, val_ty);
    inst.u.publish.align = types_align(&l->st->types, val_ty);
    l_emit(l, inst);
    return l_wrap_if_needed(l, dst, ref_ty, expected, span, out_p, out_ty);
}

static bool lower_enum_tag(Lowerer *l, Expr *const *args, uint32_t acnt,
                           Type expected, Span span, Place *out_p, Type *out_ty) {
    if (acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected one enum");
        return false;
    }
    Place place;
    Type ty;
    if (!l_lower_expr(l, args[0], TYPE_NONE, &place, &ty)) return false;
    bool is_ref = (type_kind(&l->st->types, ty) == TK_MUT_REF);
    Type inner = is_ref ? type_inner(&l->st->types, ty) : ty;
    if (type_kind(&l->st->types, inner) != TK_ENUM) {
        diag_set(l->st->diag, "TYPE_MISMATCH", span, "expected an enum");
        return false;
    }
    uint32_t eid = type_payload(&l->st->types, inner);
    Type tag = l->st->types.enums.data[eid].tag_type;
    Place src;
    if (is_ref) {
        src = l_alloc_place(l, tag);
        MirInst lp = {0};
        lp.op = MIR_LOAD_PTR;
        lp.u.unary_off.dst = src;
        lp.u.unary_off.src = place;
        lp.u.unary_off.offset = 0;
        l_emit(l, lp);
    } else {
        src = (Place){place.offset, types_width(&l->st->types, tag)};
    }
    return l_wrap_if_needed(l, src, tag, expected, span, out_p, out_ty);
}

static bool lower_str_view(Lowerer *l, Expr *const *args, uint32_t acnt,
                           Type expected, Span span, Place *out_p, Type *out_ty) {
    if (acnt != 1) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected one view");
        return false;
    }
    Place place;
    Type ty;
    if (!l_lower_expr(l, args[0], TYPE_NONE, &place, &ty)) return false;
    return l_wrap_if_needed(l, place, ty, expected, span, out_p, out_ty);
}

void l_emit_call(Lowerer *l, Callee target, const Place *args, uint32_t acnt,
                 bool has_dst, Place dst, Span span) {
    uint32_t astart = l_push_args(l, args, acnt);
    MirInst inst = {0};
    inst.sub1 = has_dst ? 1u : 0u;
    inst.span = span;
    inst.u.call.dst = dst;
    inst.u.call.args_start = astart;
    inst.u.call.args_len = acnt;
    if (target.kind == CALLEE_DIRECT) {
        inst.op = MIR_CALL;
        inst.u.call.callee = target.fn_id;
    } else if (target.kind == CALLEE_INDIRECT) {
        inst.op = MIR_CALL_INDIRECT;
        inst.u.call.callee_place = target.place;
    } else {
        inst.op = MIR_CALL_OBJECT;
        inst.u.call.callee_place = target.place;
    }
    l_emit(l, inst);
}

bool l_lower_stmt_call(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt,
                       Expr *const *args, uint32_t acnt, Span span) {
    switch (tables_builtin_str(callee.text)) {
        case BI_PANIC:
            for (uint32_t i = 0; i < acnt; i++) {
                Place p;
                Type t;
                if (!l_lower_expr(l, args[i], TYPE_NONE, &p, &t)) return false;
            }
            {
                MirInst pi = {0};
                pi.op = MIR_PANIC;
                pi.span = span;
                l_emit(l, pi);
            }
            return true;
        case BI_BUF_CLEAR: {
            if (acnt != 1) {
                diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected buffer");
                return false;
            }
            Place ptr;
            Type elem;
            if (!lower_buf_ref_arg(l, callee.text, args[0], &ptr, &elem)) return false;
            Place zero = l_alloc_place(l, TY_USIZE);
            MirInst st = {0};
            st.op = MIR_STORE;
            st.sub0 = INT_USIZE;
            st.u.store.place = zero;
            st.u.store.val = 0;
            l_emit(l, st);
            MirInst sp = {0};
            sp.op = MIR_STORE_PTR;
            sp.u.unary_off.dst = ptr;
            sp.u.unary_off.src = zero;
            sp.u.unary_off.offset = 8;
            l_emit(l, sp);
            return true;
        }
        case BI_HEAP_FREE:
            return lower_heap_free(l, args, acnt, span);
        case BI_REQUIRE_DROP:
        case BI_META_DIAGNOSTIC:
            return true;
        case BI_SLOT_INIT:
            return lower_raw_slot_init(l, args, acnt, span);
        case BI_BUF_TRUNCATE_SLOTS: {
            if (acnt != 2) {
                diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected buffer and length");
                return false;
            }
            Place ptr;
            Type elem;
            if (!lower_buf_ref_arg(l, callee.text, args[0], &ptr, &elem)) return false;
            Place src;
            Type got;
            if (!l_lower_expr(l, args[1], TY_USIZE, &src, &got)) return false;
            MirInst sp = {0};
            sp.op = MIR_STORE_PTR;
            sp.u.unary_off.dst = ptr;
            sp.u.unary_off.src = src;
            sp.u.unary_off.offset = 8;
            l_emit(l, sp);
            return true;
        }
        case BI_OPT_EXPECT_NONE: {
            if (acnt != 1) {
                diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected one optional");
                return false;
            }
            Place p;
            Type t;
            return l_lower_expr(l, args[0], TYPE_NONE, &p, &t);
        }
        case BI_PUSH_WITHIN_CAP:
            return lower_push_within_cap(l, args, acnt, span);
        case BI_EXTEND_WITHIN_CAP:
            return lower_extend_within_cap(l, args, acnt, span);
        default:
            break;
    }
    if (tables_intrinsic_str(callee.text)) {
        Place p;
        Type t;
        return l_lower_sys_call(l, callee, args, acnt, TYPE_NONE, span, &p, &t);
    }
    Callee target;
    Place *arg_places = NULL;
    uint32_t out_acnt = 0;
    Type ret_ty = TYPE_NONE;
    if (!l_lower_call(l, callee, targs, tcnt, args, acnt, span, &target, &arg_places, &out_acnt, &ret_ty)) {
        return false;
    }
    bool has_drop = false;
    FnId drop_fn = FN_NONE;
    if (!l_destructor(l, ret_ty, span, &has_drop, &drop_fn)) return false;
    Place dst = has_drop ? l_alloc_place(l, ret_ty) : (Place){0, 0};
    l_emit_call(l, target, arg_places, out_acnt, has_drop, dst, span);
    if (has_drop) l_call_drop(l, drop_fn, dst, span);
    return true;
}

bool l_lower_expr_call(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt,
                       Expr *const *args, uint32_t acnt, Type val_exp, Type exp,
                       Span span, Place *out_p, Type *out_ty) {
    switch (tables_builtin_str(callee.text)) {
        case BI_HEAP_RESERVE:
            return lower_heap_alloc_call(l, callee, targs, tcnt, args, acnt, false, exp, span, out_p, out_ty);
        case BI_BUF_RESERVE_LIKE:
            return lower_buf_reserve_like(l, callee, targs, tcnt, args, acnt, exp, span, out_p, out_ty);
        case BI_HEAP_ALLOC:
            return lower_heap_alloc_call(l, callee, targs, tcnt, args, acnt, true, exp, span, out_p, out_ty);
        case BI_CHECKED_ADD:
            return lower_checked_call(l, callee, BIN_ADD, args, acnt, val_exp, exp, span, out_p, out_ty);
        case BI_CHECKED_SUB:
            return lower_checked_call(l, callee, BIN_SUB, args, acnt, val_exp, exp, span, out_p, out_ty);
        case BI_CHECKED_MUL:
            return lower_checked_call(l, callee, BIN_MUL, args, acnt, val_exp, exp, span, out_p, out_ty);
        case BI_CHECKED_DIV:
            return lower_checked_call(l, callee, BIN_DIV, args, acnt, val_exp, exp, span, out_p, out_ty);
        case BI_HEAP_GROW:
            return lower_heap_grow(l, args, acnt, false, exp, span, out_p, out_ty);
        case BI_BUF_RAW_GROW:
            return lower_heap_grow(l, args, acnt, true, exp, span, out_p, out_ty);
        case BI_BUF_RAW_VIEW:
            return lower_raw_view(l, args, acnt, exp, span, out_p, out_ty);
        case BI_SLOT_TAKE:
            return lower_raw_slot_take(l, args, acnt, exp, span, out_p, out_ty);
        case BI_POP:
            return lower_pop(l, args, acnt, exp, span, out_p, out_ty);
        case BI_OPT_BORROW:
            return lower_opt_borrow(l, args, acnt, exp, span, out_p, out_ty);
        case BI_MEM_REPLACE:
            return lower_mem_replace(l, args, acnt, exp, span, out_p, out_ty);
        case BI_CTZ:
            return lower_bit_count(l, BIN_CTZ, callee.text, args, acnt, exp, span, out_p, out_ty);
        case BI_CLZ:
            return lower_bit_count(l, BIN_CLZ, callee.text, args, acnt, exp, span, out_p, out_ty);
        case BI_BUF_EMPTY:
            return lower_buf_empty(l, callee, targs, tcnt, acnt, exp, span, out_p, out_ty);
        case BI_ENUM_TAG:
            return lower_enum_tag(l, args, acnt, exp, span, out_p, out_ty);
        case BI_STR_VIEW:
            return lower_str_view(l, args, acnt, exp, span, out_p, out_ty);
        case BI_META_SIZE_OF:
            return lower_meta_layout(l, callee, targs, tcnt, acnt, true, exp, span, out_p, out_ty);
        case BI_META_ALIGN_OF:
            return lower_meta_layout(l, callee, targs, tcnt, acnt, false, exp, span, out_p, out_ty);
        case BI_META_PUBLISH_SLICE:
            return lower_meta_publish_slice(l, callee, targs, tcnt, args, acnt, exp, span, out_p, out_ty);
        case BI_META_PUBLISH_VALUE:
            return lower_meta_publish_value(l, callee, targs, tcnt, args, acnt, exp, span, out_p, out_ty);
        default:
            break;
    }
    if (tables_intrinsic_str(callee.text)) {
        return l_lower_sys_call(l, callee, args, acnt, exp, span, out_p, out_ty);
    }
    BinOp op;
    if (tables_op_intrinsic_str(callee.text, &op)) {
        if (acnt != 2) {
            diag_set(l->st->diag, "ARITY_MISMATCH", span,
                     "`%.*s` takes 2 argument(s), found %u",
                     (int)callee.text.len, callee.text.ptr, acnt);
            return false;
        }
        return l_lower_int_binary(l, op, args[0], args[1], val_exp, exp, span, out_p, out_ty);
    }
    Callee target;
    Place *arg_places = NULL;
    uint32_t out_acnt = 0;
    Type ret_ty = TYPE_NONE;
    if (!l_lower_call(l, callee, targs, tcnt, args, acnt, span, &target, &arg_places, &out_acnt, &ret_ty)) {
        return false;
    }
    if (ret_ty == TY_VOID) {
        diag_set(l->st->diag, "TYPE_MISMATCH", span, "void function cannot be used as a value");
        return false;
    }
    Place dst = l_alloc_place(l, ret_ty);
    l_emit_call(l, target, arg_places, out_acnt, true, dst, span);
    return l_wrap_if_needed(l, dst, ret_ty, exp, span, out_p, out_ty);
}

/* Generic argument inference */
typedef struct {
    Sym name;
    GenericArg arg;
} InferEntry;

typedef struct {
    InferEntry *data;
    uint32_t len;
    uint32_t cap;
} InferList;

static void infer_insert(InferList *entries, Sym name, GenericArg arg) {
    for (uint32_t i = 0; i < entries->len; i++) {
        if (entries->data[i].name == name) return;
    }
    InferEntry e = {name, arg};
    VEC_PUSH(entries, e);
}

static void match_inferred_type(Lowerer *l, const TypeExpr *pat, Type actual, InferList *entries) {
    switch (pat->kind) {
        case TE_NAMED: {
            Sym s = intern_str(&l->st->intern, pat->u.named.text.ptr, pat->u.named.text.len);
            GenericArg ga = {.is_const = false, .u.ty = actual};
            infer_insert(entries, s, ga);
            break;
        }
        case TE_MUT_REF:
            if (type_kind(&l->st->types, actual) == TK_MUT_REF) {
                match_inferred_type(l, pat->u.inner, type_inner(&l->st->types, actual), entries);
            }
            break;
        case TE_VEC_BUFFER:
            if (type_kind(&l->st->types, actual) == TK_BUFFER) {
                match_inferred_type(l, pat->u.inner, type_inner(&l->st->types, actual), entries);
            }
            break;
        case TE_GENERIC: {
            const TypeInstance *orig = types_get_origin(&l->st->types, actual);
            if (orig) {
                uint32_t n = pat->u.generic.arg_count < orig->arg_count ? pat->u.generic.arg_count : orig->arg_count;
                for (uint32_t i = 0; i < n; i++) {
                    if (!orig->args[i].is_const) {
                        match_inferred_type(l, pat->u.generic.args[i], orig->args[i].u.ty, entries);
                    }
                }
            }
            break;
        }
        case TE_ARRAY:
            if (type_kind(&l->st->types, actual) == TK_ARRAY) {
                const ArrayDef *ad = &l->st->types.arrays.data[type_payload(&l->st->types, actual)];
                match_inferred_type(l, pat->u.array.elem, ad->elem, entries);
                if (pat->u.array.len->kind == EX_VAR) {
                    Sym ns = intern_str(&l->st->intern, pat->u.array.len->u.text.text.ptr,
                                        pat->u.array.len->u.text.text.len);
                    GenericArg ga = {.is_const = true, .u.val = ad->len};
                    infer_insert(entries, ns, ga);
                }
            }
            break;
        default:
            break;
    }
}

static bool resolve_or_infer_generic_args(Lowerer *l, uint32_t template_id,
                                          TypeExpr *const *type_args, uint32_t tcnt,
                                          Expr *const *args, uint32_t acnt, Span span,
                                          GenericArg **out_args, uint32_t *out_cnt) {
    GenericTemplate *tmpl = &l->st->generics.data[template_id];
    uint32_t pcnt = tmpl->param_count;
    Str tname = intern_get(&l->st->intern, tmpl->name);
    if (tcnt > 0) {
        *out_cnt = pcnt;
        return ct_resolve_generic_args(l->st, l->module_id, tmpl->param_is_const, pcnt,
                                       type_args, tcnt, tname, span, out_args);
    }
    ArenaMark mark = arena_mark(&l->st->scratch);
    Str src = state_source_slice(l->st, tmpl->src);
    DeclList decls;
    if (!parse_source(&l->st->scratch, src, false, &decls, l->st->diag)) {
        arena_restore(&l->st->scratch, mark);
        return false;
    }
    Decl *fn = &decls.items[0];
    InferList inferred;
    VEC_INIT(&inferred);
    uint32_t n = fn->u.fn_decl.param_count < acnt ? fn->u.fn_decl.param_count : acnt;
    for (uint32_t i = 0; i < n; i++) {
        const TypeExpr *pty = fn->u.fn_decl.params[i].ty;
        const Expr *arg = args[i];
        if (pty->kind == TE_MUT_REF && (arg->kind == EX_BORROW || arg->kind == EX_BORROW_MUT)) {
            Sym s = intern_str(&l->st->intern, arg->u.text.text.ptr, arg->u.text.text.len);
            Local loc;
            if (l_lookup_local(l, s, &loc)) {
                match_inferred_type(l, pty->u.inner, loc.ty, &inferred);
            }
        } else if (arg->kind == EX_VAR) {
            Sym s = intern_str(&l->st->intern, arg->u.text.text.ptr, arg->u.text.text.len);
            Local loc;
            if (l_lookup_local(l, s, &loc)) {
                match_inferred_type(l, pty, loc.ty, &inferred);
            }
        }
    }
    GenericArg *res = ARENA_ARR(&l->st->meta, GenericArg, fn->u.fn_decl.type_param_count);
    for (uint32_t i = 0; i < fn->u.fn_decl.type_param_count; i++) {
        Text tp = fn->u.fn_decl.type_params[i].name;
        Sym s = intern_str(&l->st->intern, tp.text.ptr, tp.text.len);
        bool found = false;
        for (uint32_t j = 0; j < inferred.len; j++) {
            if (inferred.data[j].name == s) {
                res[i] = inferred.data[j].arg;
                found = true;
                break;
            }
        }
        if (!found) {
            diag_set(l->st->diag, "ARITY_MISMATCH", span,
                     "cannot infer generic argument `%.*s` for `%.*s`",
                     (int)tp.text.len, tp.text.ptr, (int)tname.len, tname.ptr);
            VEC_FREE(&inferred);
            arena_restore(&l->st->scratch, mark);
            return false;
        }
    }
    VEC_FREE(&inferred);
    *out_cnt = fn->u.fn_decl.type_param_count;
    *out_args = res;
    arena_restore(&l->st->scratch, mark);
    return true;
}

static bool append_arguments(Lowerer *l, Place *places, uint32_t offset,
                             Expr *const *args, const Type *params, uint32_t count) {
    uint32_t start = l_pending_start(l);
    for (uint32_t i = 0; i < count; i++) {
        Place p;
        Type got;
        if (!l_lower_take(l, args[i], params[i], &p, &got)) return false;
        if (!l_hold_until_last(l, (Local){p, params[i]}, args[i]->span, i, count)) return false;
        places[offset + i] = p;
    }
    l_commit_pending(l, start);
    return true;
}

bool l_lower_call_args(Lowerer *l, const char *display, const Signature *sig,
                       Expr *const *args, uint32_t acnt, Span span,
                       Place **out_places, uint32_t *out_cnt) {
    if (acnt != sig->param_count) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "function `%s` expects %u argument(s), found %u",
                 display, sig->param_count, acnt);
        return false;
    }
    Place *places = acnt > 0 ? ARENA_ARR(&l->st->scratch, Place, acnt) : NULL;
    if (!append_arguments(l, places, 0, args, sig->params, acnt)) return false;
    *out_places = places;
    *out_cnt = acnt;
    return true;
}

static bool emit_direct_call_result(Lowerer *l, const Signature *sig, const Place *arg_places,
                                    uint32_t acnt, Type expected, Span span, Place *out_p, Type *out_ty) {
    Callee c = {.kind = CALLEE_DIRECT, .fn_id = sig->index};
    if (sig->return_type == TY_VOID) {
        l_emit_call(l, c, arg_places, acnt, false, (Place){0, 0}, span);
        return l_wrap_if_needed(l, (Place){0, 0}, TY_VOID, expected, span, out_p, out_ty);
    }
    Place dst = l_alloc_place(l, sig->return_type);
    l_emit_call(l, c, arg_places, acnt, true, dst, span);
    return l_wrap_if_needed(l, dst, sig->return_type, expected, span, out_p, out_ty);
}

static bool lower_impl_call(Lowerer *l, Str qualifier, uint32_t impl_id, Text member,
                            Type self_ty, const TraitBinding *binds, uint32_t bcnt,
                            Expr *const *args, uint32_t acnt, Type expected, Span span,
                            Place *out_p, Type *out_ty) {
    Sym msym = intern_str(&l->st->intern, member.text.ptr, member.text.len);
    Signature sig;
    if (!traits_monomorphize_method(l->st, impl_id, msym, self_ty, binds, bcnt, &sig)) return false;
    Buf disp;
    buf_init(&disp, 64);
    buf_printf(&disp, "%.*s.%.*s", (int)qualifier.len, qualifier.ptr, (int)member.text.len, member.text.ptr);
    Place *arg_places = NULL;
    uint32_t out_acnt = 0;
    bool ok = l_lower_call_args(l, (const char *)disp.data, &sig, args, acnt, span, &arg_places, &out_acnt);
    buf_free(&disp);
    if (!ok) return false;
    return emit_direct_call_result(l, &sig, arg_places, out_acnt, expected, span, out_p, out_ty);
}

static bool lower_trait_qualified_call(Lowerer *l, Str trait_path, Text member,
                                       TypeExpr *const *type_args, uint32_t tcnt,
                                       Expr *const *args, uint32_t acnt, Type expected, Span span,
                                       Place *out_p, Type *out_ty) {
    Sym msym = intern_str(&l->st->intern, member.text.ptr, member.text.len);
    if (tcnt > 0) {
        Type self_ty;
        if (!ct_resolve_value_type(l->st, l->module_id, type_args[0], &self_ty)) return false;
        uint32_t impl_id = 0, bcnt = 0;
        TraitBinding *binds = NULL;
        if (!traits_find_impl_method(l->st, true, trait_path, self_ty, msym, &impl_id, &binds, &bcnt)) {
            Buf tb;
            buf_init(&tb, 64);
            diag_set(l->st->diag, "UNKNOWN_FUNCTION", span,
                     "no `%.*s.%.*s` implementation for `%s`",
                     (int)trait_path.len, trait_path.ptr, (int)member.text.len, member.text.ptr,
                     types_name_cstr(&l->st->types, self_ty, &tb));
            buf_free(&tb);
            return false;
        }
        bool ok = lower_impl_call(l, trait_path, impl_id, member, self_ty, binds, bcnt, args, acnt, expected, span, out_p, out_ty);
        free(binds);
        return ok;
    }
    if (acnt == 0) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "`%.*s.%.*s` requires a type argument or receiver",
                 (int)trait_path.len, trait_path.ptr, (int)member.text.len, member.text.ptr);
        return false;
    }
    Type hint = (args[0]->kind == EX_INT) ? TY_USIZE : TYPE_NONE;
    Place first_p;
    Type first_ty;
    if (!l_lower_take(l, args[0], hint, &first_p, &first_ty)) return false;
    Type self_ty = first_ty;
    uint32_t impl_id = 0, bcnt = 0;
    TraitBinding *binds = NULL;
    bool found = traits_find_impl_method(l->st, true, trait_path, first_ty, msym, &impl_id, &binds, &bcnt);
    if (!found && type_kind(&l->st->types, first_ty) == TK_MUT_REF) {
        Type inner = type_inner(&l->st->types, first_ty);
        if (traits_find_impl_method(l->st, true, trait_path, inner, msym, &impl_id, &binds, &bcnt)) {
            self_ty = inner;
            found = true;
        }
    }
    if (!found) {
        Buf tb;
        buf_init(&tb, 64);
        diag_set(l->st->diag, "UNKNOWN_FUNCTION", span,
                 "no `%.*s.%.*s` implementation for `%s`",
                 (int)trait_path.len, trait_path.ptr, (int)member.text.len, member.text.ptr,
                 types_name_cstr(&l->st->types, first_ty, &tb));
        buf_free(&tb);
        return false;
    }
    Signature sig;
    bool mono_ok = traits_monomorphize_method(l->st, impl_id, msym, self_ty, binds, bcnt, &sig);
    free(binds);
    if (!mono_ok) return false;
    if (acnt != sig.param_count) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "function `%.*s.%.*s` expects %u argument(s), found %u",
                 (int)trait_path.len, trait_path.ptr, (int)member.text.len, member.text.ptr,
                 sig.param_count, acnt);
        return false;
    }
    Place *arg_places = ARENA_ARR(&l->st->scratch, Place, acnt);
    Place wrapped_first;
    Type got;
    if (!l_wrap_if_needed(l, first_p, first_ty, sig.params[0], args[0]->span, &wrapped_first, &got)) return false;
    arg_places[0] = wrapped_first;
    uint32_t start = l_pending_start(l);
    if (!l_hold_until_last(l, (Local){wrapped_first, sig.params[0]}, args[0]->span, 0, acnt)) return false;
    if (acnt > 1) {
        if (!append_arguments(l, arg_places, 1, args + 1, sig.params + 1, acnt - 1)) return false;
    }
    l_commit_pending(l, start);
    return emit_direct_call_result(l, &sig, arg_places, acnt, expected, span, out_p, out_ty);
}

static bool lower_module_call(Lowerer *l, Str alias, ModuleId mod_id, Sym member_sym, Span member_span,
                              TypeExpr *const *type_args, uint32_t tcnt,
                              Expr *const *args, uint32_t acnt, Type expected, Span span,
                              bool aliased, Place *out_p, Type *out_ty) {
    ModuleEnv *env = &l->st->modules.data[mod_id];
    bool allow_priv = aliased || (mod_id == l->module_id);
    const GenEntry *ge = mod_find_gen(env, member_sym);
    const FnSigEntry *fe = mod_find_sig(env, member_sym);
    Str mstr = intern_get(&l->st->intern, member_sym);
    Signature sig;
    if (ge && (allow_priv || ge->is_pub)) {
        GenericArg *resolved = NULL;
        uint32_t rcnt = 0;
        if (!resolve_or_infer_generic_args(l, ge->template_id, type_args, tcnt, args, acnt, span, &resolved, &rcnt)) {
            return false;
        }
        if (!monomorphize(l->st, ge->template_id, resolved, rcnt, span, &sig)) return false;
    } else if (fe && (allow_priv || fe->is_pub)) {
        if (tcnt > 0) {
            diag_set(l->st->diag, "ARITY_MISMATCH", span,
                     "function `%.*s.%.*s` is not generic",
                     (int)alias.len, alias.ptr, (int)mstr.len, mstr.ptr);
            return false;
        }
        sig = fe->sig;
    } else {
        uint32_t dummy;
        if (u64map_get(&env->private_fns, member_sym, &dummy)) {
            diag_set(l->st->diag, "PRIVATE_MEMBER", member_span,
                     "`%.*s.%.*s` is private", (int)alias.len, alias.ptr, (int)mstr.len, mstr.ptr);
        } else {
            diag_set(l->st->diag, "UNKNOWN_MEMBER", member_span,
                     "module `%.*s` has no exported member `%.*s`",
                     (int)alias.len, alias.ptr, (int)mstr.len, mstr.ptr);
        }
        return false;
    }
    Buf disp;
    buf_init(&disp, 64);
    buf_printf(&disp, "%.*s.%.*s", (int)alias.len, alias.ptr, (int)mstr.len, mstr.ptr);
    Place *arg_places = NULL;
    uint32_t out_acnt = 0;
    bool ok = l_lower_call_args(l, (const char *)disp.data, &sig, args, acnt, span, &arg_places, &out_acnt);
    buf_free(&disp);
    if (!ok) return false;
    return emit_direct_call_result(l, &sig, arg_places, out_acnt, expected, span, out_p, out_ty);
}

bool l_lower_qualified_call(Lowerer *l, const Expr *target, Text member,
                            TypeExpr *const *targs, uint32_t tcnt,
                            Expr *const *args, uint32_t acnt, Type exp, Span span,
                            Place *out_p, Type *out_ty) {
    bool found_ge = false;
    Text ge_name;
    uint32_t ge_id = 0;
    if (!l_generic_enum_target(l, target, &found_ge, &ge_name, &ge_id)) return false;
    if (found_ge) {
        return l_lower_enum_ctor(l, ge_name.text, ge_id, member, args, acnt, exp, span, out_p, out_ty);
    }
    Buf path_buf;
    buf_init(&path_buf, 64);
    if (expression_path(target, &path_buf)) {
        Str path = {(const char *)path_buf.data, (uint32_t)path_buf.len};
        const char *dot = memchr(path.ptr, '.', path.len);
        Str root = dot ? (Str){path.ptr, (uint32_t)(dot - path.ptr)} : path;
        Sym root_sym = intern_str(&l->st->intern, root.ptr, root.len);
        if (l_is_local(l, root_sym)) {
            buf_free(&path_buf);
            Place place;
            Type ty;
            if (!l_lower_field(l, target, member, TYPE_NONE, span, &place, &ty)) return false;
            return l_call_value(l, place, ty, args, acnt, exp, span, out_p, out_ty);
        }
        ModuleEnv *cur_env = &l->st->modules.data[l->module_id];
        if (traits_standard_drop(cur_env, path) && str_eq_cstr(member.text, NAME_DROP_METHOD)) {
            buf_free(&path_buf);
            if (acnt != 1) {
                diag_set(l->st->diag, "ARITY_MISMATCH", span, "expected one owner");
                return false;
            }
            Place p;
            Type ty;
            if (!l_lower_take(l, args[0], TYPE_NONE, &p, &ty)) return false;
            bool has_drop = false;
            FnId drop_fn = FN_NONE;
            if (!l_destructor(l, ty, span, &has_drop, &drop_fn)) return false;
            if (!has_drop) {
                diag_set(l->st->diag, "TYPE_MISMATCH", span, "unsupported owner for seed Drop");
                return false;
            }
            l_call_drop(l, drop_fn, p, span);
            *out_p = (Place){0, 0};
            *out_ty = TY_VOID;
            return true;
        }
        Buf full_buf;
        buf_init(&full_buf, path.len + member.text.len + 2);
        buf_push_bytes(&full_buf, path.ptr, path.len);
        buf_push_byte(&full_buf, '.');
        buf_push_bytes(&full_buf, member.text.ptr, member.text.len);
        Str spelling = {(const char *)full_buf.data, (uint32_t)full_buf.len};
        Sym mod_ns, fn_sym;
        bool aliased = false;
        if (types_function_path(&l->st->types, spelling, &mod_ns, &fn_sym, &aliased)) {
            buf_free(&full_buf);
            uint32_t mid = 0;
            if (u64map_get(&l->st->ns_to_module, mod_ns, &mid)) {
                ModuleEnv *menv = &l->st->modules.data[mid];
                Str fn_name = intern_get(&l->st->intern, fn_sym);
                if (str_eq_cstr(menv->library_path, NAME_IO_MODULE) &&
                    str_eq_cstr(fn_name, NAME_PRINT_BYTES)) {
                    buf_free(&path_buf);
                    if (acnt != 1 || args[0]->kind != EX_BORROW) {
                        diag_set(l->st->diag, "TYPE_MISMATCH", span, "print_bytes requires a borrowed local");
                        return false;
                    }
                    if (!l_print_local_bytes(l, args[0]->u.text)) return false;
                    *out_p = (Place){0, 0};
                    *out_ty = TY_VOID;
                    return true;
                }
                if (str_eq_cstr(menv->library_path, NAME_CLOSURE_MODULE) &&
                    str_eq_cstr(fn_name, NAME_CLOSURE_HEAP)) {
                    buf_free(&path_buf);
                    return l_lower_closure_heap(l, args, acnt, exp, span, out_p, out_ty);
                }
                if (str_eq_cstr(menv->library_path, NAME_BUF_MODULE)) {
                    if (str_eq_cstr(fn_name, NAME_BUF_GROW)) {
                        buf_free(&path_buf);
                        return lower_heap_grow(l, args, acnt, false, exp, span, out_p, out_ty);
                    }
                    if (str_eq_cstr(fn_name, NAME_BUF_RELEASE)) {
                        buf_free(&path_buf);
                        if (!lower_heap_free(l, args, acnt, span)) return false;
                        *out_p = (Place){0, 0};
                        *out_ty = TY_VOID;
                        return true;
                    }
                }
                bool ok = lower_module_call(l, path, mid, fn_sym, member.span, targs, tcnt,
                                            args, acnt, exp, span, aliased, out_p, out_ty);
                buf_free(&path_buf);
                return ok;
            }
        } else {
            buf_free(&full_buf);
        }

        Type named = types_named(&l->st->types, path);
        if (named != TYPE_NONE && type_kind(&l->st->types, named) == TK_ENUM) {
            uint32_t eid = type_payload(&l->st->types, named);
            if (!ct_ensure_enum_resolved(l->st, eid)) { buf_free(&path_buf); return false; }
            Sym msym = intern_str(&l->st->intern, member.text.ptr, member.text.len);
            if (enum_find_variant(&l->st->types.enums.data[eid], msym) >= 0) {
                bool ok = l_lower_enum_ctor(l, path, eid, member, args, acnt, exp, span, out_p, out_ty);
                buf_free(&path_buf);
                return ok;
            }
        }

        Sym path_sym = intern_str(&l->st->intern, path.ptr, path.len);
        Type param_ty = types_type_param(&l->st->types, path_sym);
        Type target_ty = param_ty;
        if (target_ty == TYPE_NONE) target_ty = types_primitive(&l->st->types, path);
        if (target_ty == TYPE_NONE) target_ty = named;
        if (target_ty != TYPE_NONE) {
            Sym msym = intern_str(&l->st->intern, member.text.ptr, member.text.len);
            uint32_t impl_id = 0, bcnt = 0;
            TraitBinding *binds = NULL;
            bool found = false;
            if (param_ty != TYPE_NONE) {
                const TypeParamBoundEntry *be = types_type_param_bounds(&l->st->types, path_sym);
                if (be) {
                    for (uint32_t i = 0; i < be->bound_count; i++) {
                        if (traits_find_impl_method(l->st, true, be->bounds[i], target_ty, msym,
                                                    &impl_id, &binds, &bcnt)) {
                            found = true;
                            break;
                        }
                    }
                }
            }
            if (!found) {
                found = traits_find_impl_method(l->st, false, (Str){NULL, 0}, target_ty, msym,
                                                &impl_id, &binds, &bcnt);
            }
            if (found) {
                bool ok = lower_impl_call(l, path, impl_id, member, target_ty, binds, bcnt,
                                          args, acnt, exp, span, out_p, out_ty);
                free(binds);
                buf_free(&path_buf);
                return ok;
            }
        }
        if (traits_has_named(l->st, path)) {
            bool ok = lower_trait_qualified_call(l, path, member, targs, tcnt, args, acnt, exp, span, out_p, out_ty);
            buf_free(&path_buf);
            return ok;
        }
    }
    buf_free(&path_buf);
    diag_set(l->st->diag, "UNKNOWN_FUNCTION", span,
             "cannot call `%.*s` here", (int)member.text.len, member.text.ptr);
    return false;
}

Place l_begin_enum_ctor(Lowerer *l, uint32_t enum_id, uint32_t vidx) {
    Type enum_ty = l->st->types.enums.data[enum_id].self_ty;
    Place dst = l_alloc_place(l, enum_ty);
    const EnumDef *def = &l->st->types.enums.data[enum_id];
    uint32_t tw = types_width(&l->st->types, def->tag_type);
    if (dst.width > tw) {
        MirInst z = {0};
        z.op = MIR_ZERO;
        z.u.store.place = dst;
        l_emit(l, z);
    }
    MirInst st = {0};
    st.op = MIR_STORE;
    st.sub0 = (uint8_t)def->repr;
    st.u.store.place = (Place){dst.offset, tw};
    st.u.store.val = def->variants[vidx].value;
    l_emit(l, st);
    return dst;
}

bool l_lower_enum_ctor(Lowerer *l, Str type_name, uint32_t enum_id, Text member,
                       Expr *const *args, uint32_t acnt, Type exp, Span span,
                       Place *out_p, Type *out_ty) {
    Sym msym = intern_str(&l->st->intern, member.text.ptr, member.text.len);
    int32_t vidx = enum_find_variant(&l->st->types.enums.data[enum_id], msym);
    if (vidx < 0) {
        Str ename = intern_get(&l->st->intern, l->st->types.enums.data[enum_id].name);
        diag_set(l->st->diag, "UNKNOWN_VARIANT", member.span,
                 "enum `%.*s` has no variant `%.*s`",
                 (int)ename.len, ename.ptr, (int)member.text.len, member.text.ptr);
        return false;
    }
    Type pty = l->st->types.enums.data[enum_id].variants[vidx].payload;
    uint32_t poff = l->st->types.enums.data[enum_id].payload_offset;
    Type enum_ty = l->st->types.enums.data[enum_id].self_ty;
    Place dst = l_begin_enum_ctor(l, enum_id, (uint32_t)vidx);
    if (pty != TYPE_NONE) {
        if (acnt != 1) {
            diag_set(l->st->diag, "ARITY_MISMATCH", span,
                     "variant `%.*s.%.*s` expects 1 payload argument, found %u",
                     (int)type_name.len, type_name.ptr, (int)member.text.len, member.text.ptr, acnt);
            return false;
        }
        Place vp;
        Type got;
        if (!l_lower_take(l, args[0], pty, &vp, &got)) return false;
        MirInst cp = {0};
        cp.op = MIR_COPY;
        cp.u.pair.dst = (Place){dst.offset + poff, types_width(&l->st->types, pty)};
        cp.u.pair.src = vp;
        l_emit(l, cp);
    } else if (acnt != 0) {
        diag_set(l->st->diag, "ARITY_MISMATCH", span,
                 "variant `%.*s.%.*s` takes no payload arguments",
                 (int)type_name.len, type_name.ptr, (int)member.text.len, member.text.ptr);
        return false;
    }
    return l_wrap_if_needed(l, dst, enum_ty, exp, span, out_p, out_ty);
}

bool l_lower_call(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt,
                  Expr *const *args, uint32_t acnt, Span span,
                  Callee *out_target, Place **out_args, uint32_t *out_arg_cnt, Type *out_ret) {
    Sym csym = intern_str(&l->st->intern, callee.text.ptr, callee.text.len);
    Local loc;
    if (l_lookup_local(l, csym, &loc)) {
        if (tcnt == 1 && targs[0]->kind == TE_NAMED) {
            Place p;
            Type ty;
            if (!l_index_local(l, loc, targs[0]->u.named, span, &p, &ty)) return false;
            return l_value_callee(l, p, ty, callee, args, acnt, span, out_target, out_args, out_arg_cnt, out_ret);
        }
        if (tcnt == 1 && targs[0]->kind == TE_CONST_ARG) {
            Place idx_p;
            Type got;
            if (!l_lower_expr(l, targs[0]->u.const_arg, TY_USIZE, &idx_p, &got)) return false;
            Place p;
            Type ty;
            if (!l_index_local_place(l, loc, idx_p, span, &p, &ty)) return false;
            return l_value_callee(l, p, ty, callee, args, acnt, span, out_target, out_args, out_arg_cnt, out_ret);
        }
        return l_value_callee(l, loc.place, loc.ty, callee, args, acnt, span, out_target, out_args, out_arg_cnt, out_ret);
    }
    ModuleEnv *env = &l->st->modules.data[l->module_id];
    const GenEntry *ge = mod_find_gen(env, csym);
    const FnSigEntry *fe = mod_find_sig(env, csym);
    Signature sig;
    if (ge) {
        GenericArg *resolved = NULL;
        uint32_t rcnt = 0;
        if (!resolve_or_infer_generic_args(l, ge->template_id, targs, tcnt, args, acnt, span, &resolved, &rcnt)) {
            return false;
        }
        if (!monomorphize(l->st, ge->template_id, resolved, rcnt, span, &sig)) return false;
    } else if (fe) {
        if (tcnt > 0) {
            diag_set(l->st->diag, "ARITY_MISMATCH", span,
                     "function `%.*s` is not generic", (int)callee.text.len, callee.text.ptr);
            return false;
        }
        sig = fe->sig;
    } else {
        diag_set(l->st->diag, "UNKNOWN_FUNCTION", callee.span,
                 "unknown function `%.*s`", (int)callee.text.len, callee.text.ptr);
        return false;
    }
    Buf disp;
    buf_init(&disp, callee.text.len + 1);
    buf_printf(&disp, "%.*s", (int)callee.text.len, callee.text.ptr);
    bool ok = l_lower_call_args(l, (const char *)disp.data, &sig, args, acnt, span, out_args, out_arg_cnt);
    buf_free(&disp);
    if (!ok) return false;
    out_target->kind = CALLEE_DIRECT;
    out_target->fn_id = sig.index;
    *out_ret = sig.return_type;
    return true;
}

bool l_lower_fun_value(Lowerer *l, const Signature *sig, Type expected, Span span, Place *out_p, Type *out_ty) {
    Type ty = types_intern_fun(&l->st->types, FUN_PLAIN, sig->params, sig->param_count, sig->return_type);
    Place dst = l_alloc_place(l, ty);
    VEC_PUSH(&l->st->referenced, sig->index);
    MirInst st = {0};
    st.op = MIR_STORE;
    st.sub0 = INT_USIZE;
    st.u.store.place = dst;
    st.u.store.val = sig->index;
    l_emit(l, st);
    return l_wrap_if_needed(l, dst, ty, expected, span, out_p, out_ty);
}
