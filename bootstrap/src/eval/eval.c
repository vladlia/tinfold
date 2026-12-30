#include "eval_priv.h"
#include <signal.h>
#include <unistd.h>

static uint64_t ev_heap_alloc(Eval *ev, size_t bytes) {
    if (ev->heap_count >= ev->heap_cap) {
        ev->heap_cap = ev->heap_cap ? ev->heap_cap * 2u : 64u;
        ev->heaps = xrealloc(ev->heaps, (size_t)ev->heap_cap * sizeof(HeapBuf));
    }
    uint32_t idx = ev->heap_count++;
    HeapBuf *hb = &ev->heaps[idx];
    hb->data = bytes > 0 ? xcalloc(1, bytes) : NULL;
    hb->len = bytes;
    hb->cap = bytes;
    hb->live = true;
    return EVAL_HEAP_TAG | (uint64_t)idx;
}

static EvalStatus ev_heap_free(Eval *ev, uint64_t sid, Span span) {
    if ((sid & EVAL_HEAP_TAG) == 0) {
        diag_set_trap(ev->diag, "TRAP_INVALID_FREE", span, "attempted to free non-heap storage");
        return EVAL_TRAP;
    }
    uint32_t idx = (uint32_t)(sid & ~EVAL_HEAP_TAG);
    if (idx >= ev->heap_count || !ev->heaps[idx].live) {
        diag_set_trap(ev->diag, "TRAP_DOUBLE_FREE", span, "attempted to free already-freed heap buffer");
        return EVAL_TRAP;
    }
    free(ev->heaps[idx].data);
    ev->heaps[idx].data = NULL;
    ev->heaps[idx].len = 0;
    ev->heaps[idx].cap = 0;
    ev->heaps[idx].live = false;
    return EVAL_OK;
}

uint8_t *ev_heap_ptr(Eval *ev, uint64_t heap_id) {
    uint32_t idx = (uint32_t)(heap_id & ~EVAL_HEAP_TAG);
    if (idx >= ev->heap_count || !ev->heaps[idx].live) {
        fprintf(stderr, "internal error: dangling heap buffer access\n");
        abort();
    }
    return ev->heaps[idx].data;
}

static const uint8_t *ptr_add_safe(const uint8_t *base, size_t offset) {
    return offset == 0 ? base : base + offset;
}

static uint8_t *ptr_add_mut_safe(uint8_t *base, size_t offset) {
    return offset == 0 ? base : base + offset;
}

const uint8_t *ev_storage(const Eval *ev, uint64_t sid, size_t offset) {
    if (sid == 0) {
        const uint8_t *base = ev->rodata_mut ? ev->rodata_mut->data : ev->rodata_const;
        return ptr_add_safe(base, offset);
    }
    if (sid & EVAL_HEAP_TAG) {
        uint32_t idx = (uint32_t)(sid & ~EVAL_HEAP_TAG);
        if (idx >= ev->heap_count || !ev->heaps[idx].live) {
            fprintf(stderr, "internal error: dangling heap buffer access\n");
            abort();
        }
        return ptr_add_safe(ev->heaps[idx].data, offset);
    }
    return ptr_add_safe(ev->frames[(size_t)(sid - 1)].data, offset);
}

uint8_t *ev_storage_mut(Eval *ev, uint64_t sid, size_t offset) {
    if (sid & EVAL_HEAP_TAG) {
        return ptr_add_mut_safe(ev_heap_ptr(ev, sid), offset);
    }
    if (sid == 0) {
        fprintf(stderr, "internal error: cannot mutate read-only storage\n");
        abort();
    }
    return ptr_add_mut_safe(ev->frames[(size_t)(sid - 1)].data, offset);
}

void ev_write_storage(Eval *ev, uint64_t sid, size_t offset, const uint8_t *bytes, size_t len) {
    if (len == 0) return;
    memmove(ev_storage_mut(ev, sid, offset), bytes, len);
}

static uint64_t ev_rodata_publish(Eval *ev, const uint8_t *bytes, size_t len, uint32_t align) {
    if (!ev->rodata_mut) {
        fprintf(stderr, "internal error: publish intrinsic called outside comptime evaluation\n");
        abort();
    }
    size_t a = align > 1 ? (size_t)align : 1u;
    size_t padded = (ev->rodata_mut->len + a - 1u) / a * a;
    if (padded > ev->rodata_mut->len) {
        size_t pad = padded - ev->rodata_mut->len;
        buf_reserve(ev->rodata_mut, pad);
        memset(ev->rodata_mut->data + ev->rodata_mut->len, 0, pad);
        ev->rodata_mut->len = padded;
    }
    uint64_t offset = (uint64_t)ev->rodata_mut->len;
    if (len > 0) buf_push_bytes(ev->rodata_mut, bytes, len);
    return offset;
}

static inline uint64_t read_width(const uint8_t *p, uint32_t w) {
    switch (w) {
        case 1: return p[0];
        case 2: return ev_read_u16(p);
        case 4: return ev_read_u32(p);
        case 8: return ev_read_u64(p);
        default: abort();
    }
}

static inline void write_width(uint8_t *p, uint32_t w, uint64_t v) {
    switch (w) {
        case 1: p[0] = (uint8_t)v; break;
        case 2: ev_write_u16(p, (uint16_t)v); break;
        case 4: ev_write_u32(p, (uint32_t)v); break;
        case 8: ev_write_u64(p, v); break;
        default: abort();
    }
}

static FrameBuf ev_new_frame(Eval *ev, FnId fn_id) {
    size_t size = ev->functions[fn_id].frame_size;
    FrameBuf f;
    if (ev->pool_count > 0) {
        f = ev->frame_pool[--ev->pool_count];
    } else {
        f.data = NULL;
        f.len = 0;
        f.cap = 0;
    }
    if (size > f.cap) {
        size_t nc = f.cap ? f.cap * 2u : 256u;
        while (nc < size) nc *= 2u;
        f.data = xrealloc(f.data, nc);
        f.cap = nc;
    }
    if (size > 0) memset(f.data, 0, size);
    f.len = size;
    return f;
}

static void ev_count_step(Eval *ev, FnId fn_id, uint32_t n) {
    uint64_t before = ev->steps;
    ev->steps += n;
    ev->profile[fn_id] += n;
    if (before / EVAL_HEARTBEAT != ev->steps / EVAL_HEARTBEAT) {
        const char *name = ev->functions[fn_id].name ? ev->functions[fn_id].name : "";
        seed_log("%lluM instructions, in `%s` at call depth %u",
                 (unsigned long long)(ev->steps >> 20), name, ev->frame_count);
    }
}

typedef struct {
    uint64_t count;
    uint32_t fn_id;
} ProfEntry;

static int cmp_prof_desc(const void *a, const void *b) {
    const ProfEntry *pa = (const ProfEntry *)a;
    const ProfEntry *pb = (const ProfEntry *)b;
    if (pa->count > pb->count) return -1;
    if (pa->count < pb->count) return 1;
    return (pa->fn_id > pb->fn_id) ? -1 : (pa->fn_id < pb->fn_id ? 1 : 0);
}

static void ev_report_profile(const Eval *ev) {
    if (!ev->profile) return;
    ProfEntry *ranked = xmalloc((size_t)ev->fn_count * sizeof(ProfEntry));
    uint32_t n = 0;
    for (uint32_t i = 0; i < ev->fn_count; i++) {
        if (ev->profile[i] > 0) {
            ranked[n].count = ev->profile[i];
            ranked[n].fn_id = i;
            n++;
        }
    }
    qsort(ranked, n, sizeof(ProfEntry), cmp_prof_desc);
    seed_log("%lluM instructions in all; top functions:", (unsigned long long)(ev->steps >> 20));
    uint32_t limit = n < 25u ? n : 25u;
    double denom = ev->steps > 0 ? (double)ev->steps : 1.0;
    for (uint32_t i = 0; i < limit; i++) {
        const char *name = ev->functions[ranked[i].fn_id].name ? ev->functions[ranked[i].fn_id].name : "";
        seed_log("  %6.2f%% %10llu %s",
                 (double)ranked[i].count * 100.0 / denom,
                 (unsigned long long)ranked[i].count, name);
    }
    free(ranked);
}

static bool checked_elem_offset(uint64_t offset, uint64_t idx, uint64_t len, uint32_t elem_size,
                                Span span, size_t *out, Diag *diag) {
    if (idx >= len) {
        diag_set_trap(diag, "TRAP_BOUNDS", span, "index %llu out of bounds for length %llu",
                      (unsigned long long)idx, (unsigned long long)len);
        return false;
    }
    uint64_t prod = 0, sum = 0;
    if (__builtin_mul_overflow(idx, (uint64_t)elem_size, &prod) ||
        __builtin_add_overflow(offset, prod, &sum)) {
        diag_set_trap(diag, "TRAP_BOUNDS", span, "slice index overflow");
        return false;
    }
    *out = (size_t)sum;
    return true;
}

static EvalStatus ev_run_frame(Eval *ev, FnId fn_id, FrameBuf frame, bool *out_returned);

static EvalStatus ev_exec_call(Eval *ev, uint32_t fi, FnId callee, const Place *args, uint32_t acnt,
                               bool has_dst, Place dst, Span span) {
    if (ev->frame_count >= EVAL_MAX_CALL_DEPTH) {
        diag_set_trap(ev->diag, "TRAP_STACK_OVERFLOW", span, "call stack overflow");
        return EVAL_TRAP;
    }
    FrameBuf frame = ev_new_frame(ev, callee);
    const MirFunction *fn = &ev->functions[callee];
    uint32_t n = fn->param_count < acnt ? fn->param_count : acnt;
    const uint8_t *caller = ev->frames[fi].data;
    for (uint32_t i = 0; i < n; i++) {
        if (fn->params[i].width > 0) {
            memcpy(frame.data + fn->params[i].offset, caller + args[i].offset, fn->params[i].width);
        }
    }
    bool returned = false;
    EvalStatus st = ev_run_frame(ev, callee, frame, &returned);
    if (st != EVAL_OK) return st;
    if (has_dst && returned && dst.width > 0) {
        memcpy(ev->frames[fi].data + dst.offset, ev->ret.data, dst.width);
    }
    return EVAL_OK;
}

static EvalStatus ev_exec_arith(Eval *ev, uint8_t *F, const MirInst *inst) {
    switch ((MirOp)inst->op) {
        case MIR_CAST: {
            IntType src_ty = (IntType)inst->sub0;
            IntType dst_ty = (IntType)inst->sub1;
            uint64_t val = read_width(F + inst->u.pair.src.offset, int_type_width(src_ty));
            uint32_t dw = int_type_width(dst_ty);
            uint64_t max = dw == 8 ? ~0ull : ((1ull << (dw * 8)) - 1ull);
            if (val > max) {
                const PrimSpec *ps = tables_prim_of(int_type_to_type(dst_ty));
                diag_set_trap(ev->diag, "TRAP_CAST_OVERFLOW", inst->span,
                              "value %llu is out of range for `%s`",
                              (unsigned long long)val, ps ? ps->name : "int");
                return EVAL_TRAP;
            }
            write_width(F + inst->u.pair.dst.offset, dw, val);
            return EVAL_OK;
        }
        case MIR_BINARY: {
            BinOp op = (BinOp)inst->sub0;
            uint64_t lhs = read_width(F + inst->u.bin.left.offset, inst->u.bin.left.width);
            uint64_t rhs = read_width(F + inst->u.bin.right.offset, inst->u.bin.right.width);
            uint64_t out = 0;
            if (!seed_compute_int(op, inst->u.bin.dst.width, lhs, rhs, &out)) {
                if ((op == BIN_DIV || op == BIN_REM) && rhs == 0) {
                    diag_set_trap(ev->diag, "TRAP_DIV_ZERO", inst->span, "division by zero");
                } else {
                    diag_set_trap(ev->diag, "TRAP_OVERFLOW", inst->span, "integer arithmetic overflow");
                }
                return EVAL_TRAP;
            }
            write_width(F + inst->u.bin.dst.offset, inst->u.bin.dst.width, out);
            return EVAL_OK;
        }
        case MIR_CHECKED_BINARY: {
            BinOp op = (BinOp)inst->sub0;
            uint64_t lhs = read_width(F + inst->u.bin.left.offset, inst->u.bin.left.width);
            uint64_t rhs = read_width(F + inst->u.bin.right.offset, inst->u.bin.right.width);
            memset(F + inst->u.bin.dst.offset, 0, inst->u.bin.dst.width);
            uint64_t out = 0;
            if (seed_compute_int(op, inst->u.bin.left.width, lhs, rhs, &out)) {
                F[inst->u.bin.dst.offset] = 1;
                write_width(F + inst->u.bin.dst.offset + inst->u.bin.payload_offset,
                            inst->u.bin.left.width, out);
            }
            return EVAL_OK;
        }
        case MIR_CMP: {
            uint64_t lhs = read_width(F + inst->u.bin.left.offset, inst->u.bin.left.width);
            uint64_t rhs = read_width(F + inst->u.bin.right.offset, inst->u.bin.right.width);
            bool res = false;
            switch ((CmpOp)inst->sub0) {
                case CMP_EQ: res = lhs == rhs; break;
                case CMP_NE: res = lhs != rhs; break;
                case CMP_LT: res = lhs < rhs; break;
                case CMP_LE: res = lhs <= rhs; break;
                case CMP_GT: res = lhs > rhs; break;
                case CMP_GE: res = lhs >= rhs; break;
            }
            F[inst->u.bin.dst.offset] = res ? 1u : 0u;
            return EVAL_OK;
        }
        default:
            return EVAL_OK;
    }
}

static EvalStatus ev_exec_slice(Eval *ev, uint64_t sid, uint8_t *F, const MirInst *inst) {
    switch ((MirOp)inst->op) {
        case MIR_SLICE_LEN: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + inst->u.pair.src.offset, &s_sid, &s_off, &s_len);
            ev_write_u64(F + inst->u.pair.dst.offset, s_len);
            return EVAL_OK;
        }
        case MIR_SUB_SLICE: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + inst->u.sub_slice.slice.offset, &s_sid, &s_off, &s_len);
            uint64_t start_idx = ev_read_u64(F + inst->u.sub_slice.start.offset);
            uint64_t end_idx = ev_read_u64(F + inst->u.sub_slice.end.offset);
            if (start_idx > end_idx || end_idx > s_len) {
                diag_set_trap(ev->diag, "TRAP_BOUNDS", inst->span,
                              "slice range %llu..%llu out of bounds for length %llu",
                              (unsigned long long)start_idx, (unsigned long long)end_idx,
                              (unsigned long long)s_len);
                return EVAL_TRAP;
            }
            uint64_t prod = 0, new_off = 0;
            if (__builtin_mul_overflow(start_idx, (uint64_t)inst->u.sub_slice.elem_size, &prod) ||
                __builtin_add_overflow(s_off, prod, &new_off)) {
                diag_set_trap(ev->diag, "TRAP_BOUNDS", inst->span, "slice offset overflow");
                return EVAL_TRAP;
            }
            ev_write_slice(F + inst->u.sub_slice.dst.offset, s_sid, new_off, end_idx - start_idx);
            return EVAL_OK;
        }
        case MIR_SLICE_INDEX: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + inst->u.elem_op.b.offset, &s_sid, &s_off, &s_len);
            uint64_t idx = ev_read_u64(F + inst->u.elem_op.c.offset);
            size_t boff = 0;
            if (!checked_elem_offset(s_off, idx, s_len, inst->u.elem_op.elem_size, inst->span, &boff, ev->diag)) {
                return EVAL_TRAP;
            }
            if (inst->u.elem_op.a.width > 0) {
                memmove(F + inst->u.elem_op.a.offset, ev_storage(ev, s_sid, boff), inst->u.elem_op.a.width);
            }
            return EVAL_OK;
        }
        case MIR_SLICE_ELEM_ADDR: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + inst->u.elem_op.b.offset, &s_sid, &s_off, &s_len);
            uint64_t idx = ev_read_u64(F + inst->u.elem_op.c.offset);
            size_t boff = 0;
            if (!checked_elem_offset(s_off, idx, s_len, inst->u.elem_op.elem_size, inst->span, &boff, ev->diag)) {
                return EVAL_TRAP;
            }
            ev_write_ptr(F + inst->u.elem_op.a.offset, s_sid, (uint64_t)boff);
            return EVAL_OK;
        }
        case MIR_SLICE_STORE: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + inst->u.elem_op.a.offset, &s_sid, &s_off, &s_len);
            uint64_t idx = ev_read_u64(F + inst->u.elem_op.b.offset);
            size_t boff = 0;
            if (!checked_elem_offset(s_off, idx, s_len, inst->u.elem_op.elem_size, inst->span, &boff, ev->diag)) {
                return EVAL_TRAP;
            }
            if (inst->u.elem_op.c.width > 0) {
                ev_write_storage(ev, s_sid, boff, F + inst->u.elem_op.c.offset, inst->u.elem_op.c.width);
            }
            return EVAL_OK;
        }
        case MIR_FRAME_SLICE:
            ev_write_slice(F + inst->u.frame_slice.dst.offset, sid,
                           inst->u.frame_slice.offset, inst->u.frame_slice.len);
            return EVAL_OK;
        case MIR_PTR_SLICE: {
            uint64_t p_sid, base;
            ev_read_ptr(F + inst->u.ptr_slice.ptr.offset, &p_sid, &base);
            ev_write_slice(F + inst->u.ptr_slice.dst.offset, p_sid, base, inst->u.ptr_slice.len);
            return EVAL_OK;
        }
        case MIR_BUFFER_AS_SLICE: {
            uint64_t heap_id, len, cap;
            ev_read_slice(F + inst->u.pair.src.offset, &heap_id, &len, &cap);
            ev_write_slice(F + inst->u.pair.dst.offset, heap_id, 0, inst->flag ? cap : len);
            return EVAL_OK;
        }
        default:
            return EVAL_OK;
    }
}

static EvalStatus ev_exec_heap(Eval *ev, uint8_t *F, const MirInst *inst) {
    switch ((MirOp)inst->op) {
        case MIR_HEAP_RESERVE: {
            Place dst = inst->u.elem_op.a;
            uint64_t cap_elems = ev_read_u64(F + inst->u.elem_op.b.offset);
            uint64_t total_bytes = 0;
            memset(F + dst.offset, 0, dst.width);
            if (!__builtin_mul_overflow(cap_elems, (uint64_t)inst->u.elem_op.elem_size, &total_bytes)) {
                uint64_t heap_id = ev_heap_alloc(ev, (size_t)total_bytes);
                F[dst.offset] = 0;
                uint64_t init_len = inst->flag ? cap_elems : 0;
                ev_write_slice(F + dst.offset + inst->u.elem_op.payload_offset, heap_id, init_len, cap_elems);
            } else {
                F[dst.offset] = 1;
            }
            return EVAL_OK;
        }
        case MIR_HEAP_FREE: {
            uint64_t heap_id, l, c;
            ev_read_slice(F + inst->u.store.place.offset, &heap_id, &l, &c);
            return ev_heap_free(ev, heap_id, inst->span);
        }
        case MIR_HEAP_GROW: {
            Place dst = inst->u.elem_op.a;
            uint64_t new_cap = ev_read_u64(F + inst->u.elem_op.c.offset);
            uint64_t p_sid, base;
            ev_read_ptr(F + inst->u.elem_op.b.offset, &p_sid, &base);
            uint64_t heap_id, len, old_cap;
            ev_read_slice(ev_storage(ev, p_sid, (size_t)base), &heap_id, &len, &old_cap);
            uint64_t floor_cap = inst->flag ? old_cap : len;
            if (new_cap < floor_cap) {
                diag_set_trap(ev->diag, "TRAP_GROW_BELOW_LEN", inst->span,
                              "grow to capacity %llu below length %llu",
                              (unsigned long long)new_cap, (unsigned long long)len);
                return EVAL_TRAP;
            }
            if ((heap_id & EVAL_HEAP_TAG) == 0) {
                diag_set_trap(ev->diag, "TRAP_INVALID_FREE", inst->span, "attempted to grow non-heap storage");
                return EVAL_TRAP;
            }
            uint32_t idx = (uint32_t)(heap_id & ~EVAL_HEAP_TAG);
            if (idx >= ev->heap_count || !ev->heaps[idx].live) {
                diag_set_trap(ev->diag, "TRAP_DOUBLE_FREE", inst->span, "attempted to grow freed heap buffer");
                return EVAL_TRAP;
            }
            uint64_t new_bytes64 = 0;
            if (__builtin_mul_overflow(new_cap, (uint64_t)inst->u.elem_op.elem_size, &new_bytes64)) {
                diag_set_trap(ev->diag, "TRAP_MEMORY", inst->span, "out of memory");
                return EVAL_TRAP;
            }
            size_t new_bytes = (size_t)new_bytes64;
            HeapBuf *hb = &ev->heaps[idx];
            if (new_bytes > hb->cap) {
                hb->data = xrealloc(hb->data, new_bytes);
                hb->cap = new_bytes;
            }
            if (new_bytes > hb->len) {
                memset(hb->data + hb->len, 0, new_bytes - hb->len);
            }
            hb->len = new_bytes;
            uint8_t hdr[24];
            ev_write_slice(hdr, heap_id, len, new_cap);
            ev_write_storage(ev, p_sid, (size_t)base, hdr, 24);
            memset(F + dst.offset, 0, dst.width);
            return EVAL_OK;
        }
        case MIR_HEAP_PUSH: {
            uint64_t p_sid, base;
            ev_read_ptr(F + inst->u.elem_op.a.offset, &p_sid, &base);
            uint64_t heap_id, len, cap;
            ev_read_slice(ev_storage(ev, p_sid, (size_t)base), &heap_id, &len, &cap);
            if (len >= cap) {
                diag_set_trap(ev->diag, "TRAP_BOUNDS", inst->span,
                              "push_within_cap exceeded capacity %llu", (unsigned long long)cap);
                return EVAL_TRAP;
            }
            uint32_t esz = inst->u.elem_op.elem_size;
            if (esz > 0) {
                memcpy(ev_heap_ptr(ev, heap_id) + (size_t)len * esz,
                       F + inst->u.elem_op.b.offset, esz);
            }
            uint8_t hdr[24];
            ev_write_slice(hdr, heap_id, len + 1, cap);
            ev_write_storage(ev, p_sid, (size_t)base, hdr, 24);
            return EVAL_OK;
        }
        case MIR_HEAP_EXTEND: {
            uint64_t p_sid, base;
            ev_read_ptr(F + inst->u.elem_op.a.offset, &p_sid, &base);
            uint64_t src_sid, src_off, src_len;
            ev_read_slice(F + inst->u.elem_op.b.offset, &src_sid, &src_off, &src_len);
            uint64_t heap_id, len, cap;
            ev_read_slice(ev_storage(ev, p_sid, (size_t)base), &heap_id, &len, &cap);
            uint64_t room = cap >= len ? (cap - len) : 0;
            if (src_len > room) {
                diag_set_trap(ev->diag, "TRAP_BOUNDS", inst->span,
                              "extend_within_cap exceeded capacity %llu", (unsigned long long)cap);
                return EVAL_TRAP;
            }
            uint32_t esz = inst->u.elem_op.elem_size;
            if (src_len > 0 && esz > 0) {
                size_t nbytes = (size_t)src_len * esz;
                memmove(ev_heap_ptr(ev, heap_id) + (size_t)len * esz,
                        ev_storage(ev, src_sid, (size_t)src_off), nbytes);
            }
            uint8_t hdr[24];
            ev_write_slice(hdr, heap_id, len + src_len, cap);
            ev_write_storage(ev, p_sid, (size_t)base, hdr, 24);
            return EVAL_OK;
        }
        case MIR_HEAP_POP: {
            Place dst = inst->u.elem_op.a;
            uint64_t p_sid, base;
            ev_read_ptr(F + inst->u.elem_op.b.offset, &p_sid, &base);
            uint64_t heap_id, len, cap;
            ev_read_slice(ev_storage(ev, p_sid, (size_t)base), &heap_id, &len, &cap);
            memset(F + dst.offset, 0, dst.width);
            if (len == 0) return EVAL_OK;
            uint32_t esz = inst->u.elem_op.elem_size;
            F[dst.offset] = 1;
            if (esz > 0) {
                memcpy(F + dst.offset + inst->u.elem_op.payload_offset,
                       ev_heap_ptr(ev, heap_id) + (size_t)(len - 1) * esz, esz);
            }
            uint8_t hdr[24];
            ev_write_slice(hdr, heap_id, len - 1, cap);
            ev_write_storage(ev, p_sid, (size_t)base, hdr, 24);
            return EVAL_OK;
        }
        case MIR_CLOSURE_HEAP: {
            uint64_t o_sid, base;
            ev_read_ptr(F + inst->u.pair.src.offset, &o_sid, &base);
            size_t size = (size_t)ev_read_u64(ev_storage(ev, o_sid, (size_t)base + 8));
            buf_clear(&ev->scratch);
            if (size > 0) buf_push_bytes(&ev->scratch, ev_storage(ev, o_sid, (size_t)base), size);
            uint64_t heap_id = ev_heap_alloc(ev, size);
            if (size > 0) memcpy(ev_heap_ptr(ev, heap_id), ev->scratch.data, size);
            ev_write_ptr(F + inst->u.pair.dst.offset, heap_id, 0);
            return EVAL_OK;
        }
        case MIR_CLOSURE_FREE: {
            uint64_t heap_id, off;
            ev_read_ptr(F + inst->u.store.place.offset, &heap_id, &off);
            return ev_heap_free(ev, heap_id, inst->span);
        }
        default:
            return EVAL_OK;
    }
}

static EvalStatus ev_exec_call_inst(Eval *ev, uint32_t fi, uint8_t *F, const MirFunction *fn, const MirInst *inst) {
    const Place *args = inst->u.call.args_len ? (fn->args + inst->u.call.args_start) : NULL;
    if (inst->op == MIR_SYS) {
        return ev_exec_sys(ev, fi, (SysOp)inst->sub0, inst->sub1 != 0, inst->u.call.dst,
                           args, inst->u.call.args_len, inst->u.call.payload_offset);
    }
    if (inst->op == MIR_CALL) {
        return ev_exec_call(ev, fi, inst->u.call.callee, args, inst->u.call.args_len,
                            inst->sub1 != 0, inst->u.call.dst, inst->span);
    }
    if (inst->op == MIR_CALL_INDIRECT) {
        FnId callee = (FnId)ev_read_u64(F + inst->u.call.callee_place.offset);
        return ev_exec_call(ev, fi, callee, args, inst->u.call.args_len,
                            inst->sub1 != 0, inst->u.call.dst, inst->span);
    }
    Place obj = inst->u.call.callee_place;
    uint64_t o_sid, base;
    ev_read_ptr(F + obj.offset, &o_sid, &base);
    FnId callee = (FnId)ev_read_u64(ev_storage(ev, o_sid, (size_t)base));
    if (!ev->functions[callee].has_env) {
        return ev_exec_call(ev, fi, callee, args, inst->u.call.args_len,
                            inst->sub1 != 0, inst->u.call.dst, inst->span);
    }
    Place with_env_inl[16];
    uint32_t total = inst->u.call.args_len + 1u;
    Place *with_env = total <= 16 ? with_env_inl : xmalloc((size_t)total * sizeof(Place));
    with_env[0] = obj;
    if (inst->u.call.args_len > 0) {
        memcpy(with_env + 1, args, (size_t)inst->u.call.args_len * sizeof(Place));
    }
    EvalStatus st = ev_exec_call(ev, fi, callee, with_env, total,
                                 inst->sub1 != 0, inst->u.call.dst, inst->span);
    if (with_env != with_env_inl) free(with_env);
    return st;
}

static EvalStatus ev_exec_inst(Eval *ev, uint32_t fi, uint64_t sid, const MirFunction *fn, const MirInst *inst) {
    uint8_t *F = ev->frames[fi].data;
    switch ((MirOp)inst->op) {
        case MIR_STORE: {
            uint32_t w = int_type_width((IntType)inst->sub0);
            write_width(F + inst->u.store.place.offset, w, inst->u.store.val);
            return EVAL_OK;
        }
        case MIR_STORE_BOOL:
            F[inst->u.store.place.offset] = inst->sub0 ? 1u : 0u;
            return EVAL_OK;
        case MIR_STORE_NONE:
        case MIR_ZERO:
            if (inst->u.store.place.width > 0) {
                memset(F + inst->u.store.place.offset, 0, inst->u.store.place.width);
            }
            return EVAL_OK;
        case MIR_WRAP_SOME: {
            Place dst = inst->u.unary_off.dst;
            Place src = inst->u.unary_off.src;
            uint32_t poff = inst->u.unary_off.offset;
            buf_clear(&ev->scratch);
            if (src.width > 0) buf_push_bytes(&ev->scratch, F + src.offset, src.width);
            if (dst.width > 0) memset(F + dst.offset, 0, dst.width);
            F[dst.offset] = 1;
            if (src.width > 0) memcpy(F + dst.offset + poff, ev->scratch.data, src.width);
            return EVAL_OK;
        }
        case MIR_IS_SOME:
            F[inst->u.pair.dst.offset] = F[inst->u.pair.src.offset] != 0 ? 1u : 0u;
            return EVAL_OK;
        case MIR_UNWRAP_SOME: {
            Place dst = inst->u.unary_off.dst;
            Place opt = inst->u.unary_off.src;
            if (dst.width > 0) {
                memmove(F + dst.offset, F + opt.offset + inst->u.unary_off.offset, dst.width);
            }
            return EVAL_OK;
        }
        case MIR_STORE_SLICE:
            ev_write_slice(F + inst->u.store_slice.place.offset,
                           inst->u.store_slice.storage_id,
                           inst->u.store_slice.offset,
                           inst->u.store_slice.len);
            return EVAL_OK;
        case MIR_STORE_BYTES:
            if (inst->u.store_bytes.len > 0) {
                const uint8_t *ro = ev->rodata_mut ? ev->rodata_mut->data : ev->rodata_const;
                memcpy(F + inst->u.store_bytes.place.offset,
                       ro + inst->u.store_bytes.offset,
                       inst->u.store_bytes.len);
            }
            return EVAL_OK;
        case MIR_PUBLISH_SLICE: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + inst->u.publish.src.offset, &s_sid, &s_off, &s_len);
            uint64_t nbytes64 = 0;
            if (__builtin_mul_overflow(s_len, (uint64_t)inst->u.publish.size, &nbytes64)) {
                diag_set_trap(ev->diag, "TRAP_BOUNDS", inst->span, "published slice size overflow");
                return EVAL_TRAP;
            }
            size_t nbytes = (size_t)nbytes64;
            buf_clear(&ev->scratch);
            if (nbytes > 0) {
                buf_push_bytes(&ev->scratch, ev_storage(ev, s_sid, (size_t)s_off), nbytes);
            }
            uint64_t new_off = ev_rodata_publish(ev, ev->scratch.data, nbytes, inst->u.publish.align);
            ev_write_slice(F + inst->u.publish.dst.offset, 0, new_off, s_len);
            return EVAL_OK;
        }
        case MIR_PUBLISH_VALUE: {
            uint64_t p_sid, p_off;
            ev_read_ptr(F + inst->u.publish.src.offset, &p_sid, &p_off);
            size_t nbytes = inst->u.publish.size;
            buf_clear(&ev->scratch);
            if (nbytes > 0) {
                buf_push_bytes(&ev->scratch, ev_storage(ev, p_sid, (size_t)p_off), nbytes);
            }
            uint64_t new_off = ev_rodata_publish(ev, ev->scratch.data, nbytes, inst->u.publish.align);
            ev_write_ptr(F + inst->u.publish.dst.offset, 0, new_off);
            return EVAL_OK;
        }
        case MIR_COPY:
            if (inst->u.pair.src.width > 0) {
                memmove(F + inst->u.pair.dst.offset, F + inst->u.pair.src.offset, inst->u.pair.src.width);
            }
            return EVAL_OK;
        case MIR_ADDR_OF:
            ev_write_ptr(F + inst->u.pair.dst.offset, sid, inst->u.pair.src.offset);
            return EVAL_OK;
        case MIR_PTR_OFFSET: {
            uint64_t p_sid, base;
            ev_read_ptr(F + inst->u.unary_off.src.offset, &p_sid, &base);
            ev_write_ptr(F + inst->u.unary_off.dst.offset, p_sid, base + inst->u.unary_off.offset);
            return EVAL_OK;
        }
        case MIR_LOAD_PTR: {
            uint64_t p_sid, base;
            ev_read_ptr(F + inst->u.unary_off.src.offset, &p_sid, &base);
            uint32_t w = inst->u.unary_off.dst.width;
            if (w > 0) {
                const uint8_t *src = ev_storage(ev, p_sid, (size_t)base + inst->u.unary_off.offset);
                memmove(F + inst->u.unary_off.dst.offset, src, w);
            }
            return EVAL_OK;
        }
        case MIR_STORE_PTR: {
            uint64_t p_sid, base;
            ev_read_ptr(F + inst->u.unary_off.dst.offset, &p_sid, &base);
            uint32_t w = inst->u.unary_off.src.width;
            if (w > 0) {
                ev_write_storage(ev, p_sid, (size_t)base + inst->u.unary_off.offset,
                                 F + inst->u.unary_off.src.offset, w);
            }
            return EVAL_OK;
        }
        case MIR_NOT:
            F[inst->u.pair.dst.offset] = F[inst->u.pair.src.offset] == 0 ? 1u : 0u;
            return EVAL_OK;
        case MIR_PANIC:
            diag_set_trap(ev->diag, "PANIC", inst->span, "panic");
            return EVAL_TRAP;
        case MIR_CAST:
        case MIR_BINARY:
        case MIR_CHECKED_BINARY:
        case MIR_CMP:
            return ev_exec_arith(ev, F, inst);
        case MIR_SLICE_LEN:
        case MIR_SUB_SLICE:
        case MIR_SLICE_INDEX:
        case MIR_SLICE_ELEM_ADDR:
        case MIR_SLICE_STORE:
        case MIR_FRAME_SLICE:
        case MIR_PTR_SLICE:
        case MIR_BUFFER_AS_SLICE:
            return ev_exec_slice(ev, sid, F, inst);
        case MIR_HEAP_RESERVE:
        case MIR_HEAP_FREE:
        case MIR_HEAP_GROW:
        case MIR_HEAP_PUSH:
        case MIR_HEAP_EXTEND:
        case MIR_HEAP_POP:
        case MIR_CLOSURE_HEAP:
        case MIR_CLOSURE_FREE:
            return ev_exec_heap(ev, F, inst);
        case MIR_SYS:
        case MIR_CALL:
        case MIR_CALL_INDIRECT:
        case MIR_CALL_OBJECT:
            return ev_exec_call_inst(ev, fi, F, fn, inst);
        case MIR_PRINT_BYTES: {
            if (ev->out_fp && inst->u.store.place.width > 0) {
                if (fwrite(F + inst->u.store.place.offset, 1, inst->u.store.place.width, ev->out_fp) !=
                    inst->u.store.place.width) {
                    diag_set(ev->diag, "OUTPUT", inst->span, "failed to write stdout");
                    return EVAL_IO_ERR;
                }
            }
            return EVAL_OK;
        }
    }
    return EVAL_OK;
}

static EvalStatus ev_run_frame(Eval *ev, FnId fn_id, FrameBuf frame, bool *out_returned) {
    if (ev->frame_count >= ev->frame_cap) {
        ev->frame_cap = ev->frame_cap ? ev->frame_cap * 2u : 64u;
        ev->frames = xrealloc(ev->frames, (size_t)ev->frame_cap * sizeof(FrameBuf));
    }
    uint32_t fi = ev->frame_count++;
    uint64_t sid = (uint64_t)(fi + 1u);
    ev->frames[fi] = frame;

    const MirFunction *fn = &ev->functions[fn_id];
    uint32_t bb_idx = 0;
    EvalStatus status = EVAL_OK;
    *out_returned = false;

    for (;;) {
        const MirBlock *blk = &fn->blocks[bb_idx];
        if (ev->profile) ev_count_step(ev, fn_id, blk->inst_len + 1u);
        const MirInst *insts = fn->insts + blk->inst_start;
        for (uint32_t i = 0; i < blk->inst_len; i++) {
            status = ev_exec_inst(ev, fi, sid, fn, &insts[i]);
            if (status != EVAL_OK) goto done;
        }
        switch ((TermKind)blk->term.kind) {
            case TERM_RETURN:
                if (blk->term.has_value) {
                    buf_clear(&ev->ret);
                    if (blk->term.place.width > 0) {
                        buf_push_bytes(&ev->ret, ev->frames[fi].data + blk->term.place.offset,
                                       blk->term.place.width);
                    }
                    *out_returned = true;
                }
                goto done;
            case TERM_GOTO:
                bb_idx = blk->term.target;
                break;
            case TERM_BRANCH:
                bb_idx = ev->frames[fi].data[blk->term.place.offset] != 0
                             ? blk->term.target
                             : blk->term.else_target;
                break;
        }
    }

done:
    {
        FrameBuf done_frame = ev->frames[--ev->frame_count];
        if (ev->pool_count >= ev->pool_cap) {
            ev->pool_cap = ev->pool_cap ? ev->pool_cap * 2u : 64u;
            ev->frame_pool = xrealloc(ev->frame_pool, (size_t)ev->pool_cap * sizeof(FrameBuf));
        }
        ev->frame_pool[ev->pool_count++] = done_frame;
    }
    return status;
}

static void eval_cleanup(Eval *ev) {
    for (uint32_t i = 0; i < ev->file_count; i++) {
        if (ev->files[i] >= 0) close(ev->files[i]);
    }
    free(ev->files);
    free(ev->children);
    for (uint32_t i = 0; i < ev->frame_count; i++) free(ev->frames[i].data);
    free(ev->frames);
    for (uint32_t i = 0; i < ev->pool_count; i++) free(ev->frame_pool[i].data);
    free(ev->frame_pool);
    for (uint32_t i = 0; i < ev->heap_count; i++) free(ev->heaps[i].data);
    free(ev->heaps);
    free(ev->profile);
    buf_free(&ev->ret);
    buf_free(&ev->scratch);
}

EvalStatus eval_run_program(const Program *prog, int argc, const char *const *argv,
                            FILE *out_fp, FILE *err_fp, uint8_t *out_exit_code, Diag *diag) {
    void (*prev_sigpipe)(int) = signal(SIGPIPE, SIG_IGN);
    Eval ev;
    memset(&ev, 0, sizeof(ev));
    ev.rodata_const = prog->rodata.data;
    ev.rodata_const_len = prog->rodata.len;
    ev.functions = prog->functions;
    ev.fn_count = prog->fn_count;
    ev.argc = argc;
    ev.argv = argv;
    ev.out_fp = out_fp;
    ev.err_fp = err_fp;
    ev.diag = diag;
    if (seed_verbose()) {
        ev.profile = xcalloc(prog->fn_count > 0 ? prog->fn_count : 1u, sizeof(uint64_t));
    }
    buf_init(&ev.ret, 64);
    buf_init(&ev.scratch, 256);

    FrameBuf frame = ev_new_frame(&ev, prog->entry);
    bool returned = false;
    EvalStatus st = ev_run_frame(&ev, prog->entry, frame, &returned);
    ev_report_profile(&ev);
    if (st == EVAL_OK && out_fp) {
        if (fflush(out_fp) != 0) {
            diag_set(diag, "OUTPUT", (Span){0, 0}, "failed to flush stdout");
            st = EVAL_IO_ERR;
        }
    }
    if (out_exit_code) *out_exit_code = ev.exit_code;
    eval_cleanup(&ev);
    if (prev_sigpipe != SIG_ERR) signal(SIGPIPE, prev_sigpipe);
    return st;
}

bool eval_comptime_function(Buf *rodata, const MirFunction *functions, uint32_t fn_count,
                            FnId entry, Span span, Buf *out_ret, Diag *diag) {
    Eval ev;
    memset(&ev, 0, sizeof(ev));
    ev.rodata_mut = rodata;
    ev.functions = functions;
    ev.fn_count = fn_count;
    ev.diag = diag;
    buf_init(&ev.ret, 64);
    buf_init(&ev.scratch, 256);

    FrameBuf frame = ev_new_frame(&ev, entry);
    bool returned = false;
    EvalStatus st = ev_run_frame(&ev, entry, frame, &returned);
    bool ok = false;
    if (st == EVAL_OK) {
        buf_clear(out_ret);
        if (ev.ret.len > 0) buf_push_bytes(out_ret, ev.ret.data, ev.ret.len);
        ok = true;
    } else if (st == EVAL_EXIT) {
        diag_set(diag, "COMPTIME_EVAL", span, "comptime exited with code %u", ev.exit_code);
    } else if (st == EVAL_IO_ERR && !diag->active) {
        diag_set(diag, "COMPTIME_EVAL", span, "comptime I/O error");
    }
    eval_cleanup(&ev);
    return ok;
}
