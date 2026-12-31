#include "check.h"

static void push_loop(Lowerer *l, LoopCtx ctx) {
    if (l->loop_len >= l->loop_cap) {
        l->loop_cap = l->loop_cap ? l->loop_cap * 2 : 8;
        l->loops = (LoopCtx *)xrealloc(l->loops, l->loop_cap * sizeof(LoopCtx));
    }
    l->loops[l->loop_len++] = ctx;
}

bool l_lower_for_range(Lowerer *l, Text var, const Expr *start, const Expr *end, Stmt *const *body, uint32_t count) {
    Place sp, ep;
    Type ty, dummy;
    if (start->kind == EX_INT && l_integer_hint(start, TYPE_NONE) == TYPE_NONE) {
        if (!l_lower_expr(l, end, l_integer_hint(end, TY_USIZE), &ep, &ty)) return false;
        if (!l_lower_expr(l, start, ty, &sp, &dummy)) return false;
    } else {
        if (!l_lower_expr(l, start, TYPE_NONE, &sp, &ty)) return false;
        if (!l_lower_expr(l, end, ty, &ep, &dummy)) return false;
    }
    Place limit = l_alloc_place(l, ty);
    MirInst bound = {.op = MIR_COPY};
    bound.u.pair.dst = limit;
    bound.u.pair.src = ep;
    l_emit(l, bound);
    Place iter_p = l_alloc_place(l, ty);
    MirInst ci = {.op = MIR_COPY};
    ci.u.pair.dst = iter_p;
    ci.u.pair.src = sp;
    l_emit(l, ci);

    uint32_t cond_bb = l_new_block(l);
    uint32_t body_bb = l_new_block(l);
    uint32_t step_bb = l_new_block(l);
    uint32_t exit_bb = l_new_block(l);
    l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, cond_bb, 0});

    l_switch_to(l, cond_bb);
    Place cond_p = l_alloc_place(l, TY_BOOL);
    MirInst cmp = {.op = MIR_CMP, .sub0 = CMP_LT};
    cmp.u.bin.dst = cond_p;
    cmp.u.bin.left = iter_p;
    cmp.u.bin.right = limit;
    l_emit(l, cmp);
    l_terminate(l, (Terminator){TERM_BRANCH, false, cond_p, body_bb, exit_bb});

    l_switch_to(l, body_bb);
    l_push_scope(l);
    push_loop(l, (LoopCtx){step_bb, exit_bb, l->scope_depth - 1});
    bool ok = l_define_local(l, var, (Local){iter_p, ty});
    if (ok) ok = l_lower_block(l, body, count);
    l->loop_len--;
    if (!ok) return false;
    if (!l_pop_scope(l)) return false;
    if (!l->terminated) l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, step_bb, 0});

    l_switch_to(l, step_bb);
    Place one = l_alloc_place(l, ty);
    IntType width = INT_USIZE;
    type_to_int_type(ty, &width);
    MirInst st1 = {.op = MIR_STORE, .sub0 = (uint8_t)width};
    st1.u.store.place = one;
    st1.u.store.val = 1;
    l_emit(l, st1);
    Place next = l_alloc_place(l, ty);
    MirInst add = {.op = MIR_BINARY, .sub0 = BIN_ADD, .span = var.span};
    add.u.bin.dst = next;
    add.u.bin.left = iter_p;
    add.u.bin.right = one;
    l_emit(l, add);
    MirInst cp = {.op = MIR_COPY};
    cp.u.pair.dst = iter_p;
    cp.u.pair.src = next;
    l_emit(l, cp);
    l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, cond_bb, 0});

    l_switch_to(l, exit_bb);
    return true;
}

bool l_lower_for_while(Lowerer *l, const Expr *cond, Stmt *const *body, uint32_t count) {
    uint32_t cond_bb = l_new_block(l);
    uint32_t exit_bb = l_new_block(l);
    l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, cond_bb, 0});

    l_switch_to(l, cond_bb);
    l_push_scope(l);
    if (!l_lower_cond_with_bindings(l, cond, exit_bb)) return false;
    push_loop(l, (LoopCtx){cond_bb, exit_bb, l->scope_depth - 1});
    bool ok = l_lower_block(l, body, count);
    l->loop_len--;
    if (!ok) return false;
    if (!l_pop_scope(l)) return false;
    if (!l->terminated) l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, cond_bb, 0});
    l_switch_to(l, exit_bb);
    return true;
}

bool l_lower_comptime_if(Lowerer *l, const Expr *cond, Stmt *const *tb, uint32_t tc, bool has_e, Stmt *const *eb, uint32_t ec) {
    Buf bytes;
    buf_init(&bytes, 16);
    Type cty = TYPE_NONE;
    bool ok = ct_eval_expr(l->st, l->module_id, cond, TY_BOOL, &cty, &bytes);
    bool taken = ok && bytes.len > 0 && bytes.data[0] != 0;
    buf_free(&bytes);
    if (!ok) return false;
    if (taken) {
        l_push_scope(l);
        if (!l_lower_block(l, tb, tc)) return false;
        return l_pop_scope(l);
    } else if (has_e) {
        l_push_scope(l);
        if (!l_lower_block(l, eb, ec)) return false;
        return l_pop_scope(l);
    }
    return true;
}

static void bind_desc_member(CompileState *st, Str var, const char *member, Type ty, const uint8_t *bytes, uint32_t len) {
    Buf kb;
    buf_init(&kb, var.len + 32);
    buf_push_bytes(&kb, var.ptr, var.len);
    buf_push_byte(&kb, '.');
    buf_push_cstr(&kb, member);
    Sym s = intern_str(&st->intern, (const char *)kb.data, (uint32_t)kb.len);
    buf_free(&kb);
    state_add_comptime_binding(st, s, ty, bytes, len);
}

static void bind_descriptor(CompileState *st, Str var, Type owner, uint32_t idx) {
    uint64_t u = (uint64_t)idx;
    uint8_t le[8];
    memcpy(le, &u, 8);
    bind_desc_member(st, var, NAME_INDEX, TY_USIZE, le, 8);
    TypeKind k = type_kind(&st->types, owner);
    if (k == TK_ENUM) {
        const EnumVariantDef *v = &st->types.enums.data[type_payload(&st->types, owner)].variants[idx];
        uint64_t tv = v->value;
        memcpy(le, &tv, 8);
        bind_desc_member(st, var, NAME_TAG, TY_USIZE, le, 8);
        uint8_t b = v->is_struct ? 1 : 0;
        bind_desc_member(st, var, NAME_IS_STRUCT, TY_BOOL, &b, 1);
        b = (v->payload != TYPE_NONE) ? 1 : 0;
        bind_desc_member(st, var, NAME_HAS_PAYLOAD, TY_BOOL, &b, 1);
        if (v->payload != TYPE_NONE) {
            bind_desc_member(st, var, NAME_PAYLOAD_TYPE, v->payload, NULL, 0);
        }
    } else if (k == TK_STRUCT) {
        const StructFieldDef *f = &st->types.structs.data[type_payload(&st->types, owner)].fields[idx];
        uint64_t off = f->offset;
        memcpy(le, &off, 8);
        bind_desc_member(st, var, NAME_OFFSET, TY_USIZE, le, 8);
    }
}

bool l_lower_comptime_for(
    Lowerer *l, bool has_idx, Text idx, Text var,
    bool is_range, bool inc, const Expr *start, const Expr *end,
    Stmt *const *body, uint32_t count
) {
    typedef struct { Type ty; uint8_t *bytes; uint32_t len; } CtItem;
    SLIST_DECL(CtItem, items, 32);
    Type desc_owner = TYPE_NONE;
    bool ok = true;

    if (!is_range && start->kind == EX_CALL &&
        (str_eq_cstr(start->u.call.callee.text, NAME_VARIANTS) ||
         str_eq_cstr(start->u.call.callee.text, NAME_FIELDS))) {
        if (!ct_resolve_value_type(l->st, l->module_id, start->u.call.type_args[0], &desc_owner)) return false;
        if (!ct_ensure_type_laid_out(l->st, desc_owner)) return false;
        uint32_t n = (type_kind(&l->st->types, desc_owner) == TK_ENUM)
            ? l->st->types.enums.data[type_payload(&l->st->types, desc_owner)].variant_count
            : l->st->types.structs.data[type_payload(&l->st->types, desc_owner)].field_count;
        for (uint32_t i = 0; i < n; i++) {
            uint8_t *b = (uint8_t *)xmalloc(8);
            uint64_t v = i;
            memcpy(b, &v, 8);
            CtItem it = {TY_USIZE, b, 8};
            SLIST_PUSH(items, it);
        }
    } else if (is_range) {
        uint64_t lo = 0, hi = 0;
        if (!ct_eval_usize(l->st, l->module_id, start, &lo)) return false;
        if (!ct_eval_usize(l->st, l->module_id, end, &hi)) return false;
        if (inc) {
            for (uint64_t v = lo; v <= hi; v++) {
                uint8_t *b = (uint8_t *)xmalloc(8);
                memcpy(b, &v, 8);
                CtItem it = {TY_USIZE, b, 8};
                SLIST_PUSH(items, it);
                if (v == UINT64_MAX) break;
            }
        } else {
            for (uint64_t v = lo; v < hi; v++) {
                uint8_t *b = (uint8_t *)xmalloc(8);
                memcpy(b, &v, 8);
                CtItem it = {TY_USIZE, b, 8};
                SLIST_PUSH(items, it);
            }
        }
    } else {
        Buf seq_bytes;
        buf_init(&seq_bytes, 32);
        Type seq_ty = TYPE_NONE;
        if (!ct_eval_expr(l->st, l->module_id, start, TYPE_NONE, &seq_ty, &seq_bytes)) {
            buf_free(&seq_bytes);
            return false;
        }
        TypeKind sk = type_kind(&l->st->types, seq_ty);
        if (sk == TK_SLICE || sk == TK_MUT_SLICE) {
            Type elem_ty = type_inner(&l->st->types, seq_ty);
            uint32_t ew = types_width(&l->st->types, elem_ty);
            uint64_t off = 0, slen = 0;
            memcpy(&off, seq_bytes.data + 8, 8);
            memcpy(&slen, seq_bytes.data + 16, 8);
            for (uint64_t i = 0; i < slen; i++) {
                uint8_t *b = ew ? (uint8_t *)xmalloc(ew) : NULL;
                if (ew) memcpy(b, l->st->rodata.data + (size_t)off + (size_t)i * ew, ew);
                CtItem it = {elem_ty, b, ew};
                SLIST_PUSH(items, it);
            }
        } else if (sk == TK_ARRAY) {
            ArrayDef ad = l->st->types.arrays.data[type_payload(&l->st->types, seq_ty)];
            uint32_t ew = types_width(&l->st->types, ad.elem);
            for (uint32_t i = 0; i < ad.len; i++) {
                uint8_t *b = ew ? (uint8_t *)xmalloc(ew) : NULL;
                if (ew) memcpy(b, seq_bytes.data + (size_t)i * ew, ew);
                CtItem it = {ad.elem, b, ew};
                SLIST_PUSH(items, it);
            }
        } else {
            Buf tb; buf_init(&tb, 32);
            diag_set(l->st->diag, "TYPE_MISMATCH", start->span,
                     "`comptime for` requires a range, slice, or array, found `%s`",
                     types_name_cstr(&l->st->types, seq_ty, &tb));
            buf_free(&tb);
            buf_free(&seq_bytes);
            SLIST_FREE(items);
            return false;
        }
        buf_free(&seq_bytes);
    }

    uint32_t exit_bb = l_new_block(l);
    Sym var_sym = intern_str(&l->st->intern, var.text.ptr, var.text.len);
    Sym idx_sym = has_idx ? intern_str(&l->st->intern, idx.text.ptr, idx.text.len) : SYM_NONE;

    for (uint32_t i = 0; i < items_len && ok; i++) {
        uint32_t next_bb = l_new_block(l);
        state_push_comptime_frame(l->st);
        state_add_comptime_binding(l->st, var_sym, items_buf[i].ty, items_buf[i].bytes, items_buf[i].len);
        uint8_t ile[8];
        uint64_t iv = i;
        memcpy(ile, &iv, 8);
        if (has_idx) state_add_comptime_binding(l->st, idx_sym, TY_USIZE, ile, 8);
        if (desc_owner != TYPE_NONE) bind_descriptor(l->st, var.text, desc_owner, i);

        l_push_scope(l);
        if (has_idx) {
            Place ip = l_emit_const_bytes(l, TY_USIZE, ile, 8);
            ok = l_define_local(l, idx, (Local){ip, TY_USIZE});
        }
        if (ok) {
            Place vp = l_emit_const_bytes(l, items_buf[i].ty, items_buf[i].bytes, items_buf[i].len);
            ok = l_define_local(l, var, (Local){vp, items_buf[i].ty});
        }
        push_loop(l, (LoopCtx){next_bb, exit_bb, l->scope_depth - 1});
        if (ok) ok = l_lower_block(l, body, count);
        l->loop_len--;
        bool pop_ok = l_pop_scope(l);
        state_pop_comptime_frame(l->st);
        if (!ok || !pop_ok) { ok = false; break; }
        if (!l->terminated) l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, next_bb, 0});
        l_switch_to(l, next_bb);
    }

    for (uint32_t i = 0; i < items_len; i++) free(items_buf[i].bytes);
    SLIST_FREE(items);
    if (!ok) return false;
    if (!l->terminated) l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, exit_bb, 0});
    l_switch_to(l, exit_bb);
    return true;
}

bool l_lower_loop_exit(Lowerer *l, bool is_break, Span span) {
    if (l->loop_len == 0) {
        diag_set(l->st->diag, "LOOP_CONTROL_OUTSIDE_LOOP", span, "`%s` must be inside a loop",
                 is_break ? "break" : "continue");
        return false;
    }
    LoopCtx ctx = l->loops[l->loop_len - 1];
    if (!l_run_defers_from(l, ctx.defer_depth)) return false;
    l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, is_break ? ctx.exit_target : ctx.continue_target, 0});
    return true;
}
