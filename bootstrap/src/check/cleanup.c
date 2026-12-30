#include "check.h"

static void push_cleanup(Lowerer *l, Cleanup c) {
    if (l->cleanup_len >= l->cleanup_cap) {
        l->cleanup_cap = l->cleanup_cap ? l->cleanup_cap * 2 : 16;
        l->cleanups = (Cleanup *)xrealloc(l->cleanups, l->cleanup_cap * sizeof(Cleanup));
    }
    l->cleanups[l->cleanup_len++] = c;
}

bool l_register_drop(Lowerer *l, Local local, Span span) {
    bool has = false;
    FnId callee = 0;
    if (!l_destructor(l, local.ty, span, &has, &callee)) return false;
    if (!has) return true;
    Place live = l_alloc_place(l, TY_BOOL);
    MirInst sb = {.op = MIR_STORE_BOOL, .sub0 = 1};
    sb.u.store.place = live;
    l_emit(l, sb);
    Cleanup c = {.kind = CLEANUP_DROP};
    c.u.owner = (Owner){local.place, live, callee, span};
    push_cleanup(l, c);
    return true;
}

static void drop_live(Lowerer *l, Owner owner) {
    uint32_t then_bb = l_new_block(l);
    uint32_t else_bb = l_new_block(l);
    l_terminate(l, (Terminator){TERM_BRANCH, false, owner.live, then_bb, else_bb});
    l_switch_to(l, then_bb);
    l_call_drop(l, owner.callee, owner.place, owner.span);
    l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, else_bb, 0});
    l_switch_to(l, else_bb);
}

bool l_run_cleanup(Lowerer *l, Cleanup c) {
    if (c.kind == CLEANUP_DEFER) return l_lower_statement(l, c.u.defer_stmt);
    drop_live(l, c.u.owner);
    return true;
}

static bool find_owner(const Lowerer *l, Place local, Owner *out) {
    for (uint32_t i = 0; i < l->cleanup_len; i++) {
        if (l->cleanups[i].kind == CLEANUP_DROP) {
            Owner o = l->cleanups[i].u.owner;
            if (o.place.offset == local.offset && o.place.width == local.width) {
                *out = o;
                return true;
            }
        }
    }
    return false;
}

void l_moved(Lowerer *l, Place local) {
    Owner o;
    if (find_owner(l, local, &o)) {
        MirInst sb = {.op = MIR_STORE_BOOL, .sub0 = 0};
        sb.u.store.place = o.live;
        l_emit(l, sb);
    }
}

bool l_source_local(const Lowerer *l, const Expr *expr, Local *out) {
    while (expr->kind == EX_FIELD) expr = expr->u.field.target;
    if (expr->kind != EX_VAR) return false;
    Sym sym = intern_str(&l->st->intern, expr->u.text.text.ptr, expr->u.text.text.len);
    for (int64_t i = (int64_t)l->binding_len - 1; i >= 0; i--) {
        if (l->bindings[i].name == sym) {
            if (out) *out = l->bindings[i].local;
            return true;
        }
    }
    return false;
}

bool l_temporary_drop(Lowerer *l, const Expr *expr, Type ty, bool *has_drop, FnId *out_fn) {
    if (l_source_local(l, expr, NULL)) {
        *has_drop = false;
        return true;
    }
    return l_destructor(l, ty, expr->span, has_drop, out_fn);
}

bool l_branch_pattern(Lowerer *l, const Expr *expr, Local value, Place cond, bool binds, uint32_t false_bb) {
    bool has_drop = false;
    FnId callee = 0;
    if (!l_temporary_drop(l, expr, value.ty, &has_drop, &callee)) return false;
    uint32_t then_bb = l_new_block(l);
    uint32_t else_bb = false_bb;
    if (has_drop) {
        if (binds) {
            uint32_t test_bb = l->cur_block;
            else_bb = l_new_block(l);
            l_switch_to(l, else_bb);
            l_call_drop(l, callee, value.place, expr->span);
            l_terminate(l, (Terminator){TERM_GOTO, false, {0, 0}, false_bb, 0});
            l_switch_to(l, test_bb);
        } else {
            l_call_drop(l, callee, value.place, expr->span);
        }
    }
    l_terminate(l, (Terminator){TERM_BRANCH, false, cond, then_bb, else_bb});
    l_switch_to(l, then_bb);
    Local src;
    if (binds && l_source_local(l, expr, &src)) {
        l_moved(l, src.place);
    }
    return true;
}

bool l_lower_take(Lowerer *l, const Expr *expr, Type expected, Place *out_p, Type *out_ty) {
    if (!l_lower_expr(l, expr, expected, out_p, out_ty)) return false;
    Local src;
    if (l_source_local(l, expr, &src)) {
        bool has_drop = false;
        FnId dummy = 0;
        if (!l_destructor(l, *out_ty, expr->span, &has_drop, &dummy)) return false;
        if (has_drop) l_moved(l, src.place);
    }
    return true;
}

bool l_discard(Lowerer *l, const Expr *expr) {
    Place p;
    Type ty;
    if (!l_lower_take(l, expr, TYPE_NONE, &p, &ty)) return false;
    bool has_drop = false;
    FnId callee = 0;
    if (!l_destructor(l, ty, expr->span, &has_drop, &callee)) return false;
    if (has_drop) l_call_drop(l, callee, p, expr->span);
    return true;
}

uint32_t l_pending_start(const Lowerer *l) {
    return l->cleanup_len;
}

bool l_hold_until_last(Lowerer *l, Local local, Span span, uint32_t index, uint32_t len) {
    if (index + 1 < len) return l_register_drop(l, local, span);
    return true;
}

void l_commit_pending(Lowerer *l, uint32_t start) {
    if (start < l->cleanup_len) l->cleanup_len = start;
}

void l_replace_local(Lowerer *l, Place dst, Place src, Span span) {
    Owner o;
    if (!find_owner(l, dst, &o)) {
        MirInst ci = {.op = MIR_COPY};
        ci.u.pair.dst = dst;
        ci.u.pair.src = src;
        l_emit(l, ci);
        return;
    }
    Place old = {l->frame_size, dst.width};
    l->frame_size += dst.width;
    MirInst c1 = {.op = MIR_COPY};
    c1.u.pair.dst = old;
    c1.u.pair.src = dst;
    l_emit(l, c1);
    MirInst c2 = {.op = MIR_COPY};
    c2.u.pair.dst = dst;
    c2.u.pair.src = src;
    l_emit(l, c2);
    o.place = old;
    o.span = span;
    drop_live(l, o);
    MirInst sb = {.op = MIR_STORE_BOOL, .sub0 = 1};
    sb.u.store.place = o.live;
    l_emit(l, sb);
}
