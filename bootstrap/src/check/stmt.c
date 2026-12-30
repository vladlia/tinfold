#include "check.h"

bool l_lower_block(Lowerer *l, Stmt *const *stmts, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        if (l->terminated) break;
        if (!l_lower_statement(l, stmts[i])) return false;
    }
    return true;
}

static bool l_unpack(Lowerer *l, Text owner, const NamePair *bindings, uint32_t count) {
    Local local;
    if (!l_lookup_local_checked(l, owner, &local)) return false;
    uint32_t sid = type_payload(&l->st->types, local.ty);
    l_moved(l, local.place);

    /* Sort bindings by struct field declaration order (insertion sort, tiny N) */
    typedef struct { uint32_t fidx; NamePair np; } Ordered;
    Ordered stack_ord[16];
    Ordered *ord = count <= 16 ? stack_ord : (Ordered *)xmalloc(count * sizeof(Ordered));
    const StructDef *def = &l->st->types.structs.data[sid];
    for (uint32_t i = 0; i < count; i++) {
        Sym fsym = intern_str(&l->st->intern, bindings[i].field.text.ptr, bindings[i].field.text.len);
        int32_t fi = struct_find_field(def, fsym);
        ord[i] = (Ordered){(uint32_t)(fi >= 0 ? fi : 0), bindings[i]};
    }
    for (uint32_t i = 1; i < count; i++) {
        Ordered key = ord[i];
        int64_t j = (int64_t)i - 1;
        while (j >= 0 && ord[j].fidx > key.fidx) {
            ord[j + 1] = ord[j];
            j--;
        }
        ord[j + 1] = key;
    }
    bool ok = true;
    for (uint32_t i = 0; i < count; i++) {
        StructFieldDef f = l->st->types.structs.data[sid].fields[ord[i].fidx];
        Place src = {local.place.offset + f.offset, types_width(&l->st->types, f.ty)};
        Place place = l_alloc_place(l, f.ty);
        MirInst ci = {.op = MIR_COPY};
        ci.u.pair.dst = place;
        ci.u.pair.src = src;
        l_emit(l, ci);
        if (!l_define_local(l, ord[i].np.binding, (Local){place, f.ty})) { ok = false; break; }
    }
    if (ord != stack_ord) free(ord);
    return ok;
}

static bool l_lower_field_assign(Lowerer *l, Text target, Text field, const Expr *value) {
    Local local;
    if (!l_lookup_local_checked(l, target, &local)) return false;
    uint32_t sid = 0;
    bool via_ptr = false;
    TypeKind k = type_kind(&l->st->types, local.ty);
    if (k == TK_STRUCT) {
        sid = type_payload(&l->st->types, local.ty);
    } else if (k == TK_MUT_REF && type_kind(&l->st->types, type_inner(&l->st->types, local.ty)) == TK_STRUCT) {
        sid = type_payload(&l->st->types, type_inner(&l->st->types, local.ty));
        via_ptr = true;
    } else {
        Buf b; buf_init(&b, 32);
        diag_set(l->st->diag, "TYPE_MISMATCH", target.span, "cannot assign field `%.*s` on `%s`",
                 (int)field.text.len, field.text.ptr, types_name_cstr(&l->st->types, local.ty, &b));
        buf_free(&b);
        return false;
    }
    if (!ct_ensure_struct_laid_out(l->st, sid)) return false;
    Sym fsym = intern_str(&l->st->intern, field.text.ptr, field.text.len);
    int32_t fi = struct_find_field(&l->st->types.structs.data[sid], fsym);
    if (fi < 0) {
        Str sname = intern_get(&l->st->intern, l->st->types.structs.data[sid].name);
        diag_set(l->st->diag, "UNKNOWN_FIELD", field.span, "struct `%.*s` has no field `%.*s`",
                 (int)sname.len, sname.ptr, (int)field.text.len, field.text.ptr);
        return false;
    }
    uint32_t foff = l->st->types.structs.data[sid].fields[fi].offset;
    Type fty = l->st->types.structs.data[sid].fields[fi].ty;
    Place val_p;
    Type val_ty;
    if (!l_lower_take(l, value, fty, &val_p, &val_ty)) return false;

    StructDef *def = &l->st->types.structs.data[sid];
    if (def->bit_word) {
        l_store_bits(l, def->bit_word, def->fields[fi], local.place, via_ptr, val_p);
        return true;
    }
    Place slot = {local.place.offset + foff, types_width(&l->st->types, fty)};
    bool has_drop = false;
    FnId drop_fn = 0;
    if (!l_destructor(l, fty, field.span, &has_drop, &drop_fn)) return false;
    Place old = {0, 0};
    if (has_drop) {
        old = l_alloc_place(l, fty);
        if (via_ptr) {
            MirInst lp = {.op = MIR_LOAD_PTR};
            lp.u.unary_off.dst = old;
            lp.u.unary_off.src = local.place;
            lp.u.unary_off.offset = foff;
            l_emit(l, lp);
        } else {
            MirInst ci = {.op = MIR_COPY};
            ci.u.pair.dst = old;
            ci.u.pair.src = slot;
            l_emit(l, ci);
        }
    }
    if (via_ptr) {
        MirInst sp = {.op = MIR_STORE_PTR};
        sp.u.unary_off.dst = local.place;
        sp.u.unary_off.src = val_p;
        sp.u.unary_off.offset = foff;
        l_emit(l, sp);
    } else {
        MirInst ci = {.op = MIR_COPY};
        ci.u.pair.dst = slot;
        ci.u.pair.src = val_p;
        l_emit(l, ci);
    }
    if (has_drop) l_call_drop(l, drop_fn, old, field.span);
    return true;
}

static bool l_lower_mut_slice_target(Lowerer *l, const Expr *target, Place *out_slice, Type *out_elem) {
    if (target->kind == EX_VAR) {
        Sym vsym = intern_str(&l->st->intern, target->u.text.text.ptr, target->u.text.text.len);
        Local loc;
        if (l_lookup_local(l, vsym, &loc)) {
            TypeKind k = type_kind(&l->st->types, loc.ty);
            if (k == TK_BUFFER) {
                Type elem = type_inner(&l->st->types, loc.ty);
                Type ms_ty = types_intern_mut_slice(&l->st->types, elem);
                Place tmp = l_alloc_place(l, ms_ty);
                MirInst bas = {.op = MIR_BUFFER_AS_SLICE, .flag = 0};
                bas.u.pair.dst = tmp;
                bas.u.pair.src = loc.place;
                l_emit(l, bas);
                *out_slice = tmp;
                *out_elem = elem;
                return true;
            }
            if (k == TK_ARRAY) {
                ArrayDef ad = l->st->types.arrays.data[type_payload(&l->st->types, loc.ty)];
                Type ms_ty = types_intern_mut_slice(&l->st->types, ad.elem);
                Place tmp = l_alloc_place(l, ms_ty);
                MirInst fs = {.op = MIR_FRAME_SLICE};
                fs.u.frame_slice.dst = tmp;
                fs.u.frame_slice.offset = loc.place.offset;
                fs.u.frame_slice.len = ad.len;
                l_emit(l, fs);
                *out_slice = tmp;
                *out_elem = ad.elem;
                return true;
            }
        }
    }
    Place tp;
    Type tty;
    if (!l_lower_expr(l, target, TYPE_NONE, &tp, &tty)) return false;
    TypeKind k = type_kind(&l->st->types, tty);
    if (k == TK_MUT_SLICE) {
        *out_slice = tp;
        *out_elem = type_inner(&l->st->types, tty);
        return true;
    }
    if (k == TK_MUT_REF) {
        Type inner = type_inner(&l->st->types, tty);
        TypeKind ik = type_kind(&l->st->types, inner);
        if (ik == TK_BUFFER) {
            Type elem = type_inner(&l->st->types, inner);
            Place buf_tmp = l_alloc_place(l, inner);
            MirInst lp = {.op = MIR_LOAD_PTR};
            lp.u.unary_off.dst = buf_tmp;
            lp.u.unary_off.src = tp;
            lp.u.unary_off.offset = 0;
            l_emit(l, lp);
            Type ms_ty = types_intern_mut_slice(&l->st->types, elem);
            Place ms_tmp = l_alloc_place(l, ms_ty);
            MirInst bas = {.op = MIR_BUFFER_AS_SLICE, .flag = 0};
            bas.u.pair.dst = ms_tmp;
            bas.u.pair.src = buf_tmp;
            l_emit(l, bas);
            *out_slice = ms_tmp;
            *out_elem = elem;
            return true;
        }
        if (ik == TK_ARRAY) {
            ArrayDef ad = l->st->types.arrays.data[type_payload(&l->st->types, inner)];
            Type ms_ty = types_intern_mut_slice(&l->st->types, ad.elem);
            Place ms_tmp = l_alloc_place(l, ms_ty);
            MirInst ps = {.op = MIR_PTR_SLICE};
            ps.u.ptr_slice.dst = ms_tmp;
            ps.u.ptr_slice.ptr = tp;
            ps.u.ptr_slice.len = ad.len;
            l_emit(l, ps);
            *out_slice = ms_tmp;
            *out_elem = ad.elem;
            return true;
        }
    }
    Buf b; buf_init(&b, 32);
    diag_set(l->st->diag, "TYPE_MISMATCH", target->span, "cannot mutably index into `%s`",
             types_name_cstr(&l->st->types, tty, &b));
    buf_free(&b);
    return false;
}

bool l_print_local_bytes(Lowerer *l, Text borrowed) {
    Local loc;
    if (!l_lookup_local_checked(l, borrowed, &loc)) return false;
    if (!type_is_integer(loc.ty) && loc.ty != TY_BOOL) {
        Buf b; buf_init(&b, 32);
        diag_set(l->st->diag, "TYPE_MISMATCH", borrowed.span, "`print_bytes` cannot print `%s`",
                 types_name_cstr(&l->st->types, loc.ty, &b));
        buf_free(&b);
        return false;
    }
    MirInst pb = {.op = MIR_PRINT_BYTES};
    pb.u.store.place = loc.place;
    l_emit(l, pb);
    return true;
}

static bool l_finish_if_join(Lowerer *l, uint32_t else_bb, bool has_else, Stmt *const *else_body, uint32_t else_count) {
    uint32_t then_end = l->cur_block;
    bool then_term = l->terminated;
    if (!has_else) {
        if (!then_term) l->blocks[then_end].term = (Terminator){TERM_GOTO, false, {0, 0}, else_bb, 0};
        l_switch_to(l, else_bb);
        return true;
    }
    l_switch_to(l, else_bb);
    l_push_scope(l);
    if (!l_lower_block(l, else_body, else_count)) return false;
    if (!l_pop_scope(l)) return false;
    uint32_t else_end = l->cur_block;
    bool else_term = l->terminated;
    if (then_term && else_term) {
        l->terminated = true;
    } else {
        uint32_t join_bb = l_new_block(l);
        if (!then_term) l->blocks[then_end].term = (Terminator){TERM_GOTO, false, {0, 0}, join_bb, 0};
        if (!else_term) l->blocks[else_end].term = (Terminator){TERM_GOTO, false, {0, 0}, join_bb, 0};
        l_switch_to(l, join_bb);
    }
    return true;
}

bool l_lower_cond_with_bindings(Lowerer *l, const Expr *cond, uint32_t false_bb) {
    if (cond->kind == EX_BINARY && cond->u.binary.op == EB_AND) {
        if (!l_lower_cond_with_bindings(l, cond->u.binary.left, false_bb)) return false;
        uint32_t depth = l->scope_depth - 1;
        uint32_t dstart = l->defer_marks[depth];
        uint32_t dend = l->cleanup_len;
        if (dend == dstart) {
            return l_lower_cond_with_bindings(l, cond->u.binary.right, false_bb);
        }
        uint32_t n = dend - dstart;
        Cleanup stack_c[16];
        Cleanup *left_c = n <= 16 ? stack_c : (Cleanup *)xmalloc(n * sizeof(Cleanup));
        memcpy(left_c, l->cleanups + dstart, n * sizeof(Cleanup));
        uint32_t failed = l_new_block(l);
        bool ok = l_lower_cond_with_bindings(l, cond->u.binary.right, failed);
        if (ok) {
            uint32_t success = l->cur_block;
            l_switch_to(l, failed);
            for (int64_t i = (int64_t)n - 1; i >= 0; i--) {
                if (!l_run_cleanup(l, left_c[i])) { ok = false; break; }
            }
            if (ok) {
                l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, false_bb, 0});
                l_switch_to(l, success);
            }
        }
        if (left_c != stack_c) free(left_c);
        return ok;
    }
    if (cond->kind == EX_IS) {
        Place sp;
        Type sty;
        if (!l_lower_expr(l, cond->u.is_expr.scrutinee, TYPE_NONE, &sp, &sty)) return false;
        Place cp;
        PatBinding bind = {0};
        if (!l_emit_pats_test(l, sp, sty, cond->u.is_expr.pats, cond->u.is_expr.pat_count, &cp, &bind)) return false;
        bool binds = bind.active ||
            (cond->u.is_expr.pat_count == 1 && cond->u.is_expr.pats[0].kind == MP_VARIANT &&
             cond->u.is_expr.pats[0].u.variant.field_count > 0);
        if (!l_branch_pattern(l, cond->u.is_expr.scrutinee, (Local){sp, sty}, cp, binds, false_bb)) return false;
        if (!l_bind_pattern_fields(l, sp, sty, cond->u.is_expr.pats, cond->u.is_expr.pat_count)) return false;
        if (bind.active && !l_emit_bind_payload(l, bind)) return false;
        return true;
    }
    Place cp;
    Type cty;
    if (!l_lower_expr(l, cond, TY_BOOL, &cp, &cty)) return false;
    uint32_t true_bb = l_new_block(l);
    l_terminate(l, (Terminator){TERM_BRANCH, false, cp, true_bb, false_bb});
    l_switch_to(l, true_bb);
    return true;
}

bool l_lower_statement(Lowerer *l, const Stmt *st) {
    switch (st->kind) {
        case ST_LOCAL: {
            Type expected = TYPE_NONE;
            if (st->u.local.ty) {
                if (!ct_resolve_value_type(l->st, l->module_id, st->u.local.ty, &expected)) return false;
            }
            Place vp;
            Type lty;
            if (!l_lower_take(l, st->u.local.value, expected, &vp, &lty)) return false;
            Place place = l_alloc_place(l, lty);
            MirInst ci = {.op = MIR_COPY};
            ci.u.pair.dst = place;
            ci.u.pair.src = vp;
            l_emit(l, ci);
            return l_define_local(l, st->u.local.name, (Local){place, lty});
        }
        case ST_ASSIGN: {
            Local loc;
            if (!l_lookup_local_checked(l, st->u.assign.name, &loc)) return false;
            Place vp;
            Type vty;
            if (!l_lower_take(l, st->u.assign.value, loc.ty, &vp, &vty)) return false;
            l_replace_local(l, loc.place, vp, st->u.assign.name.span);
            return true;
        }
        case ST_DEREF_ASSIGN: {
            Sym nsym = intern_str(&l->st->intern, st->u.assign.name.text.ptr, st->u.assign.name.text.len);
            Local loc;
            if (!l_lookup_local(l, nsym, &loc)) {
                diag_set(l->st->diag, "UNKNOWN_VARIABLE", st->u.assign.name.span,
                         "unknown variable `%.*s`", (int)st->u.assign.name.text.len, st->u.assign.name.text.ptr);
                return false;
            }
            if (type_kind(&l->st->types, loc.ty) != TK_MUT_REF) {
                diag_set(l->st->diag, "TYPE_MISMATCH", st->u.assign.name.span, "cannot dereference non-reference");
                return false;
            }
            Type inner = type_inner(&l->st->types, loc.ty);
            Place src;
            Type sty;
            if (!l_lower_expr(l, st->u.assign.value, inner, &src, &sty)) return false;
            MirInst sp = {.op = MIR_STORE_PTR};
            sp.u.unary_off.dst = loc.place;
            sp.u.unary_off.src = src;
            sp.u.unary_off.offset = 0;
            l_emit(l, sp);
            return true;
        }
        case ST_FIELD_ASSIGN:
            return l_lower_field_assign(l, st->u.field_assign.target, st->u.field_assign.field, st->u.field_assign.value);
        case ST_INDEX_ASSIGN: {
            Place slice_p, idx_p, val_p;
            Type elem_ty, dummy_ty;
            if (!l_lower_mut_slice_target(l, st->u.index_assign.target, &slice_p, &elem_ty)) return false;
            if (!l_lower_expr(l, st->u.index_assign.index, TY_USIZE, &idx_p, &dummy_ty)) return false;
            if (!l_lower_take(l, st->u.index_assign.value, elem_ty, &val_p, &dummy_ty)) return false;
            MirInst ss = {.op = MIR_SLICE_STORE, .span = st->span};
            ss.u.elem_op.a = slice_p;
            ss.u.elem_op.b = idx_p;
            ss.u.elem_op.c = val_p;
            ss.u.elem_op.elem_size = types_width(&l->st->types, elem_ty);
            l_emit(l, ss);
            return true;
        }
        case ST_CALL:
            return l_lower_stmt_call(l, st->u.call.callee, st->u.call.type_args, st->u.call.type_arg_count,
                                     st->u.call.args, st->u.call.arg_count, st->span);
        case ST_DEFER: {
            if (l->cleanup_len >= l->cleanup_cap) {
                l->cleanup_cap = l->cleanup_cap ? l->cleanup_cap * 2 : 16;
                l->cleanups = (Cleanup *)xrealloc(l->cleanups, l->cleanup_cap * sizeof(Cleanup));
            }
            Cleanup c = {.kind = CLEANUP_DEFER};
            c.u.defer_stmt = st->u.defer_stmt;
            l->cleanups[l->cleanup_len++] = c;
            return true;
        }
        case ST_DESTRUCTURE:
            return l_unpack(l, st->u.destructure.owner, st->u.destructure.fields, st->u.destructure.field_count);
        case ST_BLOCK:
            l_push_scope(l);
            if (!l_lower_block(l, st->u.block.stmts, st->u.block.count)) return false;
            return l_pop_scope(l);
        case ST_EXPR:
            return l_discard(l, st->u.expr);
        case ST_COMPTIME_IF:
            return l_lower_comptime_if(l, st->u.if_stmt.cond, st->u.if_stmt.then_body, st->u.if_stmt.then_count,
                                       st->u.if_stmt.has_else, st->u.if_stmt.else_body, st->u.if_stmt.else_count);
        case ST_COMPTIME_FOR:
            return l_lower_comptime_for(l, st->u.comptime_for.has_index, st->u.comptime_for.index,
                                        st->u.comptime_for.var, st->u.comptime_for.is_range,
                                        st->u.comptime_for.inclusive, st->u.comptime_for.start,
                                        st->u.comptime_for.end, st->u.comptime_for.body, st->u.comptime_for.body_count);
        case ST_IF: {
            const Expr *cond = st->u.if_stmt.cond;
            /* Static pruning of `if T.is_linear { ... } else { ... }` */
            if (cond->kind == EX_FIELD && str_eq_cstr(cond->u.field.field.text, NAME_IS_LINEAR) &&
                cond->u.field.target->kind == EX_VAR) {
                Sym tsym = intern_str(&l->st->intern, cond->u.field.target->u.text.text.ptr,
                                      cond->u.field.target->u.text.text.len);
                if (!l_is_local(l, tsym)) {
                    Type tp = types_type_param(&l->st->types, tsym);
                    if (tp != TYPE_NONE) {
                        bool linear = false;
                        FnId dummy = 0;
                        if (!l_destructor(l, tp, cond->u.field.field.span, &linear, &dummy)) return false;
                        l_push_scope(l);
                        bool ok = linear
                            ? l_lower_block(l, st->u.if_stmt.then_body, st->u.if_stmt.then_count)
                            : (st->u.if_stmt.has_else ? l_lower_block(l, st->u.if_stmt.else_body, st->u.if_stmt.else_count) : true);
                        if (!ok) return false;
                        return l_pop_scope(l);
                    }
                }
            }
            uint32_t else_bb = l_new_block(l);
            l_push_scope(l);
            if (!l_lower_cond_with_bindings(l, cond, else_bb)) return false;
            if (!l_lower_block(l, st->u.if_stmt.then_body, st->u.if_stmt.then_count)) return false;
            if (!l_pop_scope(l)) return false;
            return l_finish_if_join(l, else_bb, st->u.if_stmt.has_else, st->u.if_stmt.else_body, st->u.if_stmt.else_count);
        }
        case ST_IF_LET: {
            Place opt_p;
            Type opt_ty;
            if (!l_lower_take(l, st->u.if_let.value, TYPE_NONE, &opt_p, &opt_ty)) return false;
            Type inner_ty = type_unwrap_optional(&l->st->types, opt_ty);
            if (inner_ty == TYPE_NONE) {
                Buf b; buf_init(&b, 32);
                diag_set(l->st->diag, "TYPE_MISMATCH", st->u.if_let.value->span,
                         "`if %.*s := ...` requires an optional value, found `%s`",
                         (int)st->u.if_let.name.text.len, st->u.if_let.name.text.ptr,
                         types_name_cstr(&l->st->types, opt_ty, &b));
                buf_free(&b);
                return false;
            }
            Place cond_p = l_alloc_place(l, TY_BOOL);
            MirInst is = {.op = MIR_IS_SOME};
            is.u.pair.dst = cond_p;
            is.u.pair.src = opt_p;
            l_emit(l, is);
            uint32_t then_bb = l_new_block(l);
            uint32_t else_bb = l_new_block(l);
            l_terminate(l, (Terminator){TERM_BRANCH, false, cond_p, then_bb, else_bb});
            l_switch_to(l, then_bb);
            l_push_scope(l);
            Place bp = l_alloc_place(l, inner_ty);
            MirInst uw = {.op = MIR_UNWRAP_SOME};
            uw.u.unary_off.dst = bp;
            uw.u.unary_off.src = opt_p;
            uw.u.unary_off.offset = types_payload_offset(&l->st->types, opt_ty);
            l_emit(l, uw);
            if (!l_define_local(l, st->u.if_let.name, (Local){bp, inner_ty})) return false;
            if (!l_lower_block(l, st->u.if_let.then_body, st->u.if_let.then_count)) return false;
            if (!l_pop_scope(l)) return false;
            return l_finish_if_join(l, else_bb, st->u.if_let.has_else, st->u.if_let.else_body, st->u.if_let.else_count);
        }
        case ST_FOR_RANGE:
            return l_lower_for_range(l, st->u.for_range.var, st->u.for_range.start, st->u.for_range.end,
                                     st->u.for_range.body, st->u.for_range.body_count);
        case ST_FOR_WHILE:
            return l_lower_for_while(l, st->u.for_while.cond, st->u.for_while.body, st->u.for_while.body_count);
        case ST_MATCH:
            return l_lower_match(l, st->u.match_stmt.scrutinee, st->u.match_stmt.arms, st->u.match_stmt.arm_count);
        case ST_RETURN: {
            if (l->return_type == TY_VOID) {
                if (st->u.ret_value) {
                    diag_set(l->st->diag, "TYPE_MISMATCH", st->u.ret_value->span, "cannot return a value from a void function");
                    return false;
                }
                if (!l_run_all_defers(l)) return false;
                l_terminate(l, (Terminator){TERM_RETURN, false, {0, 0}, 0, 0});
                return true;
            }
            if (!st->u.ret_value) {
                if (type_kind(&l->st->types, l->return_type) == TK_RESULT &&
                    l->st->types.results.data[type_payload(&l->st->types, l->return_type)].ok == TY_VOID) {
                    Place p = l_alloc_place(l, l->return_type);
                    MirInst z = {.op = MIR_ZERO};
                    z.u.store.place = p;
                    l_emit(l, z);
                    if (!l_run_all_defers(l)) return false;
                    l_terminate(l, (Terminator){TERM_RETURN, true, p, 0, 0});
                    return true;
                }
                Buf b; buf_init(&b, 32);
                diag_set(l->st->diag, "MISSING_RETURN_VALUE", st->span, "expected a return value of type `%s`",
                         types_name_cstr(&l->st->types, l->return_type, &b));
                buf_free(&b);
                return false;
            }
            Place p;
            Type ty;
            if (!l_lower_take(l, st->u.ret_value, l->return_type, &p, &ty)) return false;
            if (!l_run_all_defers(l)) return false;
            l_terminate(l, (Terminator){TERM_RETURN, true, p, 0, 0});
            return true;
        }
        case ST_BREAK:
            return l_lower_loop_exit(l, true, st->span);
        case ST_CONTINUE:
            return l_lower_loop_exit(l, false, st->span);
    }
    return false;
}
