#include "../check/check.h"
#include "prelude_embed.h"

static const char *const SEED_ENTRY_CODE =
    "\nint seed_argc;\n"
    "char **seed_argv;\n"
    "static void *seed_start(void *unused) { (void)unused; seed_functions[SEED_ENTRY](0, 0); exit(0); }\n"
    "int main(int argc, char **argv) {\n"
    "    seed_argc = argc;\n"
    "    seed_argv = argv;\n"
    "    pthread_attr_t attr;\n"
    "    pthread_t thread;\n"
    "    pthread_attr_init(&attr);\n"
    "    pthread_attr_setstacksize(&attr, (size_t)1 << 30);\n"
    "    if (pthread_create(&thread, &attr, seed_start, 0) != 0) return 2;\n"
    "    pthread_join(thread, 0);\n"
    "}\n";

static const char *bin_name(BinOp op) {
    static const char *const names[] = {
        "ADD", "SUB", "MUL", "DIV", "REM",
        "BITAND", "BITXOR", "BITOR",
        "WMUL", "WADD", "WSUB",
        "CTZ", "CLZ", "SHL", "SHR"
    };
    _Static_assert(sizeof(names) / sizeof(names[0]) == (size_t)BIN_SHR + 1u, "bin_name sync");
    return names[op];
}

static const char *cmp_name(CmpOp op) {
    static const char *const names[] = {"==", "!=", "<", "<=", ">", ">="};
    return names[op];
}

static const char *ld_name(uint32_t w) {
    switch (w) {
        case 1: return "ld1(";
        case 2: return "ld2(";
        case 4: return "ld4(";
        default: return "ld8(";
    }
}

static const char *st_name(uint32_t w) {
    switch (w) {
        case 1: return "st1(";
        case 2: return "st2(";
        case 4: return "st4(";
        default: return "st8(";
    }
}

static inline void emit_at(Buf *out, Place p) {
    buf_push_cstr(out, "F+");
    buf_push_u64(out, p.offset);
}

static inline void emit_at_opt(Buf *out, bool has, Place p) {
    if (has) emit_at(out, p);
    else buf_push_cstr(out, "(u8*)0");
}

static inline void emit_copy_f(Buf *out, uint32_t dst_off, uint32_t src_off, uint32_t w) {
    if (w == 0 || dst_off == src_off) return;
    if (w == 1) {
        buf_push_cstr(out, "F["); buf_push_u64(out, dst_off);
        buf_push_cstr(out, "]=F["); buf_push_u64(out, src_off); buf_push_cstr(out, "];");
    } else if (w == 2 || w == 4 || w == 8) {
        buf_push_cstr(out, st_name(w));
        buf_push_cstr(out, "F+"); buf_push_u64(out, dst_off);
        buf_push_byte(out, ',');
        buf_push_cstr(out, ld_name(w));
        buf_push_cstr(out, "F+"); buf_push_u64(out, src_off);
        buf_push_cstr(out, "));");
    } else {
        bool non_overlap = (dst_off + w <= src_off) || (src_off + w <= dst_off);
        buf_push_cstr(out, non_overlap ? "memcpy(F+" : "memmove(F+");
        buf_push_u64(out, dst_off);
        buf_push_cstr(out, ",F+"); buf_push_u64(out, src_off);
        buf_push_byte(out, ','); buf_push_u64(out, w); buf_push_cstr(out, ");");
    }
}

static void emit_sys(Buf *out, const MirFunction *fn, const MirInst *inst) {
    SysOp op = (SysOp)inst->sub0;
    bool has_dst = inst->sub1 != 0;
    Place dst = inst->u.call.dst;
    uint32_t width = has_dst ? dst.width : 0;
    uint32_t payload = inst->u.call.payload_offset;
    const Place *args = inst->u.call.args_len ? (fn->args + inst->u.call.args_start) : NULL;

    switch (op) {
        case SYS_WRITE:
            buf_push_cstr(out, "set_bool("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_write("); emit_at(out, args[0]);
            buf_push_byte(out, ','); emit_at(out, args[1]); buf_push_cstr(out, "));"); break;
        case SYS_REPLACE_FILE:
            buf_push_cstr(out, "set_bool("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_replace_file("); emit_at(out, args[0]);
            buf_push_byte(out, ','); emit_at(out, args[1]); buf_push_cstr(out, "));"); break;
        case SYS_TEMP_DIR:
            buf_push_cstr(out, "set_bool("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_temp_dir("); emit_at(out, args[0]); buf_push_cstr(out, "));"); break;
        case SYS_READ:
            buf_push_cstr(out, "set_bool("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_read("); emit_at(out, args[0]);
            buf_push_byte(out, ','); emit_at(out, args[1]); buf_push_cstr(out, "));"); break;
        case SYS_CANONICAL_PATH:
            buf_push_cstr(out, "set_bool("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_canonical_path("); emit_at(out, args[0]);
            buf_push_byte(out, ','); emit_at(out, args[1]); buf_push_cstr(out, "));"); break;
        case SYS_CLOSE:
        case SYS_FILE_CLOSE:
            buf_push_cstr(out, "set_bool("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_close("); emit_at(out, args[0]); buf_push_cstr(out, "));"); break;
        case SYS_OPEN:
            buf_push_cstr(out, "{int r=sys_open("); emit_at(out, args[0]);
            buf_push_byte(out, ','); emit_at(out, args[1]);
            buf_push_cstr(out, ");set_opt("); emit_at_opt(out, has_dst, dst);
            buf_push_byte(out, ','); buf_push_u64(out, width);
            buf_push_byte(out, ','); buf_push_u64(out, payload);
            buf_push_cstr(out, ",8,r>=0,r);}"); break;
        case SYS_FILE_SIZE:
            buf_push_cstr(out, "sys_file_size("); emit_at_opt(out, has_dst, dst);
            buf_push_byte(out, ','); buf_push_u64(out, width);
            buf_push_byte(out, ','); buf_push_u64(out, payload);
            buf_push_byte(out, ','); emit_at(out, args[0]); buf_push_cstr(out, ");"); break;
        case SYS_EXIT:
            buf_push_cstr(out, "exit(*("); emit_at(out, args[0]); buf_push_cstr(out, "));"); break;
        case SYS_ARG_COUNT:
            buf_push_cstr(out, "set_word("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",seed_argc-1);"); break;
        case SYS_ARG_LEN:
            buf_push_cstr(out, "set_word("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",strlen(sys_arg("); emit_at(out, args[0]);
            buf_push_cstr(out, ")));"); break;
        case SYS_ARG_COPY:
            buf_push_cstr(out, "fill("); emit_at(out, args[1]);
            buf_push_cstr(out, ",sys_arg("); emit_at(out, args[0]); buf_push_cstr(out, "));"); break;
        case SYS_ENV_GET:
            buf_push_cstr(out, "set_word("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_env_get("); emit_at(out, args[0]);
            buf_push_byte(out, ','); emit_at(out, args[1]); buf_push_cstr(out, "));"); break;
        case SYS_GETPID:
            buf_push_cstr(out, "set_word("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_getpid());"); break;
        case SYS_CLOCK_MS:
            buf_push_cstr(out, "set_word("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",clock_us()/1000);"); break;
        case SYS_CLOCK_US:
            buf_push_cstr(out, "set_word("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",clock_us());"); break;
        case SYS_UNIX_TIME:
            buf_push_cstr(out, "set_word("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_unix_time());"); break;
        case SYS_UNIX_TIME_MS:
            buf_push_cstr(out, "set_word("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_unix_time_ms());"); break;
        case SYS_RANDOM:
            buf_push_cstr(out, "set_bool("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_random("); emit_at(out, args[0]); buf_push_cstr(out, "));"); break;
        case SYS_WIPE:
            buf_push_cstr(out, "sys_wipe("); emit_at(out, args[0]); buf_push_cstr(out, ");"); break;
        case SYS_HOST_TARGET:
            buf_push_cstr(out, "set_word("); emit_at_opt(out, has_dst, dst);
            buf_push_byte(out, ','); buf_push_u64(out, os_host_target());
            buf_push_cstr(out, ");"); break;
        case SYS_CPU_FEATURES:
            buf_push_cstr(out, "set_word("); emit_at_opt(out, has_dst, dst);
            buf_push_byte(out, ','); buf_push_u64(out, os_baseline_cpu_features());
            buf_push_cstr(out, ");"); break;
        case SYS_CPU_COUNT:
            buf_push_cstr(out, "set_word("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_cpu_count());"); break;
        case SYS_SPAWN:
            buf_push_cstr(out, "{int r=sys_wait(sys_start("); emit_at(out, args[0]);
            buf_push_cstr(out, "));set_opt("); emit_at_opt(out, has_dst, dst);
            buf_push_byte(out, ','); buf_push_u64(out, width);
            buf_push_byte(out, ','); buf_push_u64(out, payload);
            buf_push_cstr(out, ",1,r>=0,r);}"); break;
        case SYS_SPAWN_START:
            buf_push_cstr(out, "{int64_t r=sys_start("); emit_at(out, args[0]);
            buf_push_cstr(out, ");set_opt("); emit_at_opt(out, has_dst, dst);
            buf_push_byte(out, ','); buf_push_u64(out, width);
            buf_push_byte(out, ','); buf_push_u64(out, payload);
            buf_push_cstr(out, ",8,r>0,r);}"); break;
        case SYS_WAIT:
            buf_push_cstr(out, "{int r=sys_wait((int64_t)ld8("); emit_at(out, args[0]);
            buf_push_cstr(out, "));set_opt("); emit_at_opt(out, has_dst, dst);
            buf_push_byte(out, ','); buf_push_u64(out, width);
            buf_push_byte(out, ','); buf_push_u64(out, payload);
            buf_push_cstr(out, ",1,r>=0,r);}"); break;
        case SYS_EXEC:
            buf_push_cstr(out, "sys_exec("); emit_at(out, args[0]); buf_push_cstr(out, ");"); break;
        case SYS_SIGINT_TRAP:
            buf_push_cstr(out, "sys_sigint_trap();"); break;
        case SYS_SIGINT_RECEIVED:
            buf_push_cstr(out, "set_bool("); emit_at_opt(out, has_dst, dst);
            buf_push_cstr(out, ",sys_sigint_received());"); break;
        case SYS_SIGINT_RESET:
            buf_push_cstr(out, "sys_sigint_reset();"); break;
    }
}

static void emit_binary_op(Buf *out, const MirInst *inst) {
    BinOp op = (BinOp)inst->sub0;
    uint32_t w = inst->u.bin.dst.width;
    uint32_t lw = inst->u.bin.left.width;
    uint32_t rw = inst->u.bin.right.width;
    if (w == lw && w == rw) {
        const char *spec = NULL;
        if (w == 8) {
            if (op == BIN_ADD) spec = "add8(";
            else if (op == BIN_SUB) spec = "sub8(";
            else if (op == BIN_MUL) spec = "mul8(";
            else if (op == BIN_DIV) spec = "div8(";
            else if (op == BIN_REM) spec = "rem8(";
            else if (op == BIN_CTZ) {
                buf_push_cstr(out, "ctz8("); emit_at(out, inst->u.bin.dst);
                buf_push_byte(out, ','); emit_at(out, inst->u.bin.left);
                buf_push_cstr(out, ");"); return;
            } else if (op == BIN_CLZ) {
                buf_push_cstr(out, "clz8("); emit_at(out, inst->u.bin.dst);
                buf_push_byte(out, ','); emit_at(out, inst->u.bin.left);
                buf_push_cstr(out, ");"); return;
            }
        } else if (w == 4) {
            if (op == BIN_ADD) spec = "add4(";
            else if (op == BIN_SUB) spec = "sub4(";
            else if (op == BIN_MUL) spec = "mul4(";
            else if (op == BIN_DIV) spec = "div4(";
            else if (op == BIN_REM) spec = "rem4(";
        } else if (w == 2) {
            if (op == BIN_ADD) spec = "add2(";
            else if (op == BIN_SUB) spec = "sub2(";
        } else if (w == 1) {
            if (op == BIN_ADD) spec = "add1(";
            else if (op == BIN_SUB) spec = "sub1(";
        }
        if (spec) {
            buf_push_cstr(out, spec); emit_at(out, inst->u.bin.dst);
            buf_push_byte(out, ','); emit_at(out, inst->u.bin.left);
            buf_push_byte(out, ','); emit_at(out, inst->u.bin.right);
            buf_push_byte(out, ','); buf_push_u64(out, inst->span.start);
            buf_push_cstr(out, ");"); return;
        }
    }
    const char *direct = NULL;
    switch (op) {
        case BIN_BITAND: direct = "&"; break;
        case BIN_BITXOR: direct = "^"; break;
        case BIN_BITOR:  direct = "|"; break;
        case BIN_WADD:   direct = "+"; break;
        case BIN_WSUB:   direct = "-"; break;
        case BIN_WMUL:   direct = "*"; break;
        default: break;
    }
    if (direct) {
        buf_push_cstr(out, st_name(w)); emit_at(out, inst->u.bin.dst);
        buf_push_byte(out, ','); buf_push_cstr(out, ld_name(lw)); emit_at(out, inst->u.bin.left);
        buf_push_byte(out, ')'); buf_push_cstr(out, direct);
        buf_push_cstr(out, ld_name(rw)); emit_at(out, inst->u.bin.right);
        buf_push_cstr(out, "));"); return;
    }
    if (op == BIN_SHL || op == BIN_SHR) {
        buf_push_cstr(out, st_name(w)); emit_at(out, inst->u.bin.dst);
        buf_push_byte(out, ','); buf_push_cstr(out, ld_name(lw)); emit_at(out, inst->u.bin.left);
        buf_push_cstr(out, op == BIN_SHL ? ")<<(" : ")>>(");
        buf_push_cstr(out, ld_name(rw)); emit_at(out, inst->u.bin.right);
        buf_push_cstr(out, ")&63));"); return;
    }
    buf_push_cstr(out, "binary("); buf_push_cstr(out, bin_name(op));
    buf_push_byte(out, ','); buf_push_u64(out, w);
    buf_push_byte(out, ','); emit_at(out, inst->u.bin.dst);
    buf_push_byte(out, ','); emit_at(out, inst->u.bin.left);
    buf_push_byte(out, ','); buf_push_u64(out, lw);
    buf_push_byte(out, ','); emit_at(out, inst->u.bin.right);
    buf_push_byte(out, ','); buf_push_u64(out, rw);
    buf_push_byte(out, ','); buf_push_u64(out, inst->span.start);
    buf_push_cstr(out, ");");
}

static void emit_ptr_op(Buf *out, const MirInst *inst) {
    switch ((MirOp)inst->op) {
        case MIR_PTR_OFFSET:
            buf_push_cstr(out, "put_ptr("); emit_at(out, inst->u.unary_off.dst);
            buf_push_cstr(out, ",ld8("); emit_at(out, inst->u.unary_off.src);
            buf_push_cstr(out, "),ld8("); emit_at(out, inst->u.unary_off.src);
            buf_push_cstr(out, "+8)+"); buf_push_u64(out, inst->u.unary_off.offset);
            buf_push_cstr(out, ");"); break;
        case MIR_LOAD_PTR: {
            uint32_t w = inst->u.unary_off.dst.width;
            if (w == 0) break;
            if (w == 1 || w == 2 || w == 4 || w == 8) {
                buf_push_cstr(out, st_name(w)); emit_at(out, inst->u.unary_off.dst);
                buf_push_byte(out, ','); buf_push_cstr(out, ld_name(w));
                buf_push_cstr(out, "deref("); emit_at(out, inst->u.unary_off.src);
                buf_push_byte(out, ','); buf_push_u64(out, inst->u.unary_off.offset);
                buf_push_cstr(out, ")));");
            } else {
                buf_push_cstr(out, "memmove("); emit_at(out, inst->u.unary_off.dst);
                buf_push_cstr(out, ",deref("); emit_at(out, inst->u.unary_off.src);
                buf_push_byte(out, ','); buf_push_u64(out, inst->u.unary_off.offset);
                buf_push_cstr(out, "),"); buf_push_u64(out, w); buf_push_cstr(out, ");");
            }
            break;
        }
        case MIR_STORE_PTR: {
            uint32_t w = inst->u.unary_off.src.width;
            if (w == 0) break;
            if (w == 1 || w == 2 || w == 4 || w == 8) {
                buf_push_cstr(out, st_name(w)); buf_push_cstr(out, "deref(");
                emit_at(out, inst->u.unary_off.dst);
                buf_push_byte(out, ','); buf_push_u64(out, inst->u.unary_off.offset);
                buf_push_cstr(out, "),"); buf_push_cstr(out, ld_name(w));
                emit_at(out, inst->u.unary_off.src); buf_push_cstr(out, "));");
            } else {
                buf_push_cstr(out, "memmove(deref("); emit_at(out, inst->u.unary_off.dst);
                buf_push_byte(out, ','); buf_push_u64(out, inst->u.unary_off.offset);
                buf_push_cstr(out, "),"); emit_at(out, inst->u.unary_off.src);
                buf_push_byte(out, ','); buf_push_u64(out, w); buf_push_cstr(out, ");");
            }
            break;
        }
        default: break;
    }
}

static void emit_slice_op(Buf *out, const MirInst *inst) {
    switch ((MirOp)inst->op) {
        case MIR_SLICE_LEN:
            buf_push_cstr(out, "st8("); emit_at(out, inst->u.pair.dst);
            buf_push_cstr(out, ",ld8("); emit_at(out, inst->u.pair.src);
            buf_push_cstr(out, "+16));"); break;
        case MIR_SUB_SLICE:
            buf_push_cstr(out, "sub_slice("); emit_at(out, inst->u.sub_slice.dst);
            buf_push_byte(out, ','); emit_at(out, inst->u.sub_slice.slice);
            buf_push_byte(out, ','); emit_at(out, inst->u.sub_slice.start);
            buf_push_byte(out, ','); emit_at(out, inst->u.sub_slice.end);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.sub_slice.elem_size);
            buf_push_byte(out, ','); buf_push_u64(out, inst->span.start);
            buf_push_cstr(out, ");"); break;
        case MIR_SLICE_INDEX: {
            uint32_t w = inst->u.elem_op.a.width;
            buf_push_cstr(out, "{u64 o=element("); emit_at(out, inst->u.elem_op.b);
            buf_push_byte(out, ','); emit_at(out, inst->u.elem_op.c);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.elem_size);
            buf_push_byte(out, ','); buf_push_u64(out, inst->span.start);
            buf_push_cstr(out, ");");
            if (w == 1 || w == 2 || w == 4 || w == 8) {
                buf_push_cstr(out, st_name(w)); emit_at(out, inst->u.elem_op.a);
                buf_push_byte(out, ','); buf_push_cstr(out, ld_name(w));
                buf_push_cstr(out, "at(ld8("); emit_at(out, inst->u.elem_op.b);
                buf_push_cstr(out, "),o)));}");
            } else if (w > 0) {
                buf_push_cstr(out, "memmove("); emit_at(out, inst->u.elem_op.a);
                buf_push_cstr(out, ",at(ld8("); emit_at(out, inst->u.elem_op.b);
                buf_push_cstr(out, "),o),"); buf_push_u64(out, w); buf_push_cstr(out, ");}");
            } else {
                buf_push_byte(out, '}');
            }
            break;
        }
        case MIR_SLICE_ELEM_ADDR:
            buf_push_cstr(out, "{u64 o=element("); emit_at(out, inst->u.elem_op.b);
            buf_push_byte(out, ','); emit_at(out, inst->u.elem_op.c);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.elem_size);
            buf_push_byte(out, ','); buf_push_u64(out, inst->span.start);
            buf_push_cstr(out, ");put_ptr("); emit_at(out, inst->u.elem_op.a);
            buf_push_cstr(out, ",ld8("); emit_at(out, inst->u.elem_op.b);
            buf_push_cstr(out, "),o);}"); break;
        case MIR_SLICE_STORE: {
            uint32_t w = inst->u.elem_op.c.width;
            buf_push_cstr(out, "{u64 o=element("); emit_at(out, inst->u.elem_op.a);
            buf_push_byte(out, ','); emit_at(out, inst->u.elem_op.b);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.elem_size);
            buf_push_byte(out, ','); buf_push_u64(out, inst->span.start);
            buf_push_cstr(out, ");");
            if (w == 1 || w == 2 || w == 4 || w == 8) {
                buf_push_cstr(out, st_name(w)); buf_push_cstr(out, "at(ld8(");
                emit_at(out, inst->u.elem_op.a); buf_push_cstr(out, "),o),");
                buf_push_cstr(out, ld_name(w)); emit_at(out, inst->u.elem_op.c);
                buf_push_cstr(out, "));}");
            } else if (w > 0) {
                buf_push_cstr(out, "memmove(at(ld8("); emit_at(out, inst->u.elem_op.a);
                buf_push_cstr(out, "),o),"); emit_at(out, inst->u.elem_op.c);
                buf_push_byte(out, ','); buf_push_u64(out, w); buf_push_cstr(out, ");}");
            } else {
                buf_push_byte(out, '}');
            }
            break;
        }
        case MIR_FRAME_SLICE:
            buf_push_cstr(out, "put_slice("); emit_at(out, inst->u.frame_slice.dst);
            buf_push_cstr(out, ",(u64)F,"); buf_push_u64(out, inst->u.frame_slice.offset);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.frame_slice.len);
            buf_push_cstr(out, "ull);"); break;
        case MIR_PTR_SLICE:
            buf_push_cstr(out, "put_slice("); emit_at(out, inst->u.ptr_slice.dst);
            buf_push_cstr(out, ",ld8("); emit_at(out, inst->u.ptr_slice.ptr);
            buf_push_cstr(out, "),ld8("); emit_at(out, inst->u.ptr_slice.ptr);
            buf_push_cstr(out, "+8),"); buf_push_u64(out, inst->u.ptr_slice.len);
            buf_push_cstr(out, "ull);"); break;
        case MIR_BUFFER_AS_SLICE:
            buf_push_cstr(out, "put_slice("); emit_at(out, inst->u.pair.dst);
            buf_push_cstr(out, ",ld8("); emit_at(out, inst->u.pair.src);
            buf_push_cstr(out, "),0,ld8("); emit_at(out, inst->u.pair.src);
            buf_push_cstr(out, inst->flag ? "+16));" : "+8));"); break;
        default: break;
    }
}

static void emit_heap_op(Buf *out, const MirInst *inst) {
    switch ((MirOp)inst->op) {
        case MIR_HEAP_RESERVE:
            buf_push_cstr(out, "heap_reserve("); emit_at(out, inst->u.elem_op.a);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.a.width);
            buf_push_byte(out, ','); emit_at(out, inst->u.elem_op.b);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.elem_size);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.payload_offset);
            buf_push_cstr(out, inst->flag ? ",true);" : ",false);"); break;
        case MIR_HEAP_GROW:
            buf_push_cstr(out, "heap_grow("); emit_at(out, inst->u.elem_op.a);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.a.width);
            buf_push_byte(out, ','); emit_at(out, inst->u.elem_op.b);
            buf_push_byte(out, ','); emit_at(out, inst->u.elem_op.c);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.elem_size);
            buf_push_cstr(out, inst->flag ? ",true," : ",false,");
            buf_push_u64(out, inst->span.start); buf_push_cstr(out, ");"); break;
        case MIR_HEAP_PUSH:
            buf_push_cstr(out, "heap_push("); emit_at(out, inst->u.elem_op.a);
            buf_push_byte(out, ','); emit_at(out, inst->u.elem_op.b);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.elem_size);
            buf_push_byte(out, ','); buf_push_u64(out, inst->span.start);
            buf_push_cstr(out, ");"); break;
        case MIR_HEAP_EXTEND:
            buf_push_cstr(out, "heap_extend("); emit_at(out, inst->u.elem_op.a);
            buf_push_byte(out, ','); emit_at(out, inst->u.elem_op.b);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.elem_size);
            buf_push_byte(out, ','); buf_push_u64(out, inst->span.start);
            buf_push_cstr(out, ");"); break;
        case MIR_HEAP_POP:
            buf_push_cstr(out, "heap_pop("); emit_at(out, inst->u.elem_op.a);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.a.width);
            buf_push_byte(out, ','); emit_at(out, inst->u.elem_op.b);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.elem_size);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.elem_op.payload_offset);
            buf_push_cstr(out, ");"); break;
        case MIR_HEAP_FREE:
        case MIR_CLOSURE_FREE:
            buf_push_cstr(out, "free((void*)ld8("); emit_at(out, inst->u.store.place);
            buf_push_cstr(out, "));"); break;
        case MIR_CLOSURE_HEAP:
            buf_push_cstr(out, "closure_heap("); emit_at(out, inst->u.pair.dst);
            buf_push_byte(out, ','); emit_at(out, inst->u.pair.src);
            buf_push_cstr(out, ");"); break;
        default: break;
    }
}

static void emit_call_op(Buf *out, const MirFunction *fn, const MirInst *inst) {
    bool is_obj = (inst->op == MIR_CALL_OBJECT);
    uint32_t acnt = inst->u.call.args_len;
    const Place *args = acnt ? (fn->args + inst->u.call.args_start) : NULL;
    if (!is_obj && acnt == 0) {
        if (inst->op == MIR_CALL) {
            buf_push_byte(out, 'f'); buf_push_u64(out, inst->u.call.callee);
            buf_push_byte(out, '('); emit_at_opt(out, inst->sub1 != 0, inst->u.call.dst);
            buf_push_cstr(out, ",0);");
        } else {
            buf_push_cstr(out, "seed_functions[ld8("); emit_at(out, inst->u.call.callee_place);
            buf_push_cstr(out, ")]("); emit_at_opt(out, inst->sub1 != 0, inst->u.call.dst);
            buf_push_cstr(out, ",0);");
        }
        return;
    }
    buf_push_cstr(out, "{const u8*A[]={");
    bool first = true;
    if (is_obj) {
        emit_at(out, inst->u.call.callee_place);
        first = false;
    }
    for (uint32_t i = 0; i < acnt; i++) {
        if (!first) buf_push_byte(out, ',');
        emit_at(out, args[i]);
        first = false;
    }
    buf_push_cstr(out, "};");
    if (inst->op == MIR_CALL) {
        buf_push_byte(out, 'f'); buf_push_u64(out, inst->u.call.callee);
        buf_push_byte(out, '('); emit_at_opt(out, inst->sub1 != 0, inst->u.call.dst);
        buf_push_cstr(out, ",A);}");
    } else if (inst->op == MIR_CALL_INDIRECT) {
        buf_push_cstr(out, "seed_functions[ld8("); emit_at(out, inst->u.call.callee_place);
        buf_push_cstr(out, ")]("); emit_at_opt(out, inst->sub1 != 0, inst->u.call.dst);
        buf_push_cstr(out, ",A);}");
    } else {
        buf_push_cstr(out, "call_object("); emit_at(out, inst->u.call.callee_place);
        buf_push_byte(out, ','); emit_at_opt(out, inst->sub1 != 0, inst->u.call.dst);
        buf_push_cstr(out, ",A);}");
    }
}

static void emit_inst(Buf *out, const MirFunction *fn, const MirInst *inst) {
    switch ((MirOp)inst->op) {
        case MIR_STORE: {
            uint32_t w = inst->u.store.place.width;
            if (w == 1) {
                buf_push_cstr(out, "F["); buf_push_u64(out, inst->u.store.place.offset);
                buf_push_cstr(out, "]="); buf_push_u64(out, inst->u.store.val);
                buf_push_byte(out, ';');
            } else {
                buf_push_cstr(out, st_name(w)); emit_at(out, inst->u.store.place);
                buf_push_byte(out, ','); buf_push_u64(out, inst->u.store.val);
                buf_push_cstr(out, "ull);");
            }
            break;
        }
        case MIR_STORE_BOOL:
            buf_push_cstr(out, "F["); buf_push_u64(out, inst->u.store.place.offset);
            buf_push_cstr(out, "]="); buf_push_byte(out, inst->sub0 ? '1' : '0');
            buf_push_byte(out, ';'); break;
        case MIR_STORE_NONE:
        case MIR_ZERO: {
            uint32_t w = inst->u.store.place.width;
            if (w == 0) break;
            if (w == 1) {
                buf_push_cstr(out, "F["); buf_push_u64(out, inst->u.store.place.offset);
                buf_push_cstr(out, "]=0;");
            } else if (w == 2 || w == 4 || w == 8) {
                buf_push_cstr(out, st_name(w)); emit_at(out, inst->u.store.place);
                buf_push_cstr(out, ",0);");
            } else {
                buf_push_cstr(out, "memset("); emit_at(out, inst->u.store.place);
                buf_push_cstr(out, ",0,"); buf_push_u64(out, w); buf_push_cstr(out, ");");
            }
            break;
        }
        case MIR_COPY:
            emit_copy_f(out, inst->u.pair.dst.offset, inst->u.pair.src.offset, inst->u.pair.src.width);
            break;
        case MIR_ADDR_OF:
            buf_push_cstr(out, "put_ptr("); emit_at(out, inst->u.pair.dst);
            buf_push_cstr(out, ",(u64)F,"); buf_push_u64(out, inst->u.pair.src.offset);
            buf_push_cstr(out, ");"); break;
        case MIR_NOT:
            buf_push_cstr(out, "F["); buf_push_u64(out, inst->u.pair.dst.offset);
            buf_push_cstr(out, "]=F["); buf_push_u64(out, inst->u.pair.src.offset);
            buf_push_cstr(out, "]==0;"); break;
        case MIR_PANIC:
            buf_push_cstr(out, "trap(\"PANIC\","); buf_push_u64(out, inst->span.start);
            buf_push_cstr(out, ",\"panic\");"); break;
        case MIR_PRINT_BYTES:
            buf_push_cstr(out, "write_all(1,"); emit_at(out, inst->u.store.place);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.store.place.width);
            buf_push_cstr(out, ");"); break;
        case MIR_PUBLISH_SLICE:
        case MIR_PUBLISH_VALUE:
            buf_push_cstr(out, "trap(\"PUBLISH\",0,\"publish intrinsic called outside comptime evaluation\");"); break;
        case MIR_CAST: {
            uint32_t sw = int_type_width((IntType)inst->sub0);
            uint32_t dw = int_type_width((IntType)inst->sub1);
            if (dw >= sw) {
                buf_push_cstr(out, st_name(dw)); emit_at(out, inst->u.pair.dst);
                buf_push_byte(out, ','); buf_push_cstr(out, ld_name(sw));
                emit_at(out, inst->u.pair.src); buf_push_cstr(out, "));");
            } else {
                buf_push_cstr(out, "cast("); emit_at(out, inst->u.pair.dst);
                buf_push_byte(out, ','); buf_push_u64(out, dw);
                buf_push_byte(out, ','); emit_at(out, inst->u.pair.src);
                buf_push_byte(out, ','); buf_push_u64(out, sw);
                buf_push_byte(out, ','); buf_push_u64(out, inst->span.start);
                buf_push_cstr(out, ");");
            }
            break;
        }
        case MIR_BINARY:
            emit_binary_op(out, inst); break;
        case MIR_CHECKED_BINARY:
            buf_push_cstr(out, "checked("); buf_push_cstr(out, bin_name((BinOp)inst->sub0));
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.bin.left.width);
            buf_push_byte(out, ','); emit_at(out, inst->u.bin.dst);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.bin.dst.width);
            buf_push_byte(out, ','); emit_at(out, inst->u.bin.left);
            buf_push_byte(out, ','); emit_at(out, inst->u.bin.right);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.bin.right.width);
            buf_push_byte(out, ','); buf_push_u64(out, inst->u.bin.payload_offset);
            buf_push_cstr(out, ");"); break;
        case MIR_CMP:
            buf_push_cstr(out, "F["); buf_push_u64(out, inst->u.bin.dst.offset);
            buf_push_cstr(out, "]="); buf_push_cstr(out, ld_name(inst->u.bin.left.width));
            emit_at(out, inst->u.bin.left); buf_push_byte(out, ')');
            buf_push_cstr(out, cmp_name((CmpOp)inst->sub0));
            buf_push_cstr(out, ld_name(inst->u.bin.right.width));
            emit_at(out, inst->u.bin.right); buf_push_cstr(out, ");"); break;
        case MIR_WRAP_SOME: {
            uint32_t w = inst->u.unary_off.src.width;
            uint32_t sz = w > 0 ? w : 1u;
            buf_push_cstr(out, "{u8 T["); buf_push_u64(out, sz);
            buf_push_cstr(out, "];memcpy(T,"); emit_at(out, inst->u.unary_off.src);
            buf_push_byte(out, ','); buf_push_u64(out, w);
            buf_push_cstr(out, ");memset("); emit_at(out, inst->u.unary_off.dst);
            buf_push_cstr(out, ",0,"); buf_push_u64(out, inst->u.unary_off.dst.width);
            buf_push_cstr(out, ");F["); buf_push_u64(out, inst->u.unary_off.dst.offset);
            buf_push_cstr(out, "]=1;memcpy("); emit_at(out, inst->u.unary_off.dst);
            buf_push_byte(out, '+'); buf_push_u64(out, inst->u.unary_off.offset);
            buf_push_cstr(out, ",T,"); buf_push_u64(out, w);
            buf_push_cstr(out, ");}"); break;
        }
        case MIR_IS_SOME:
            buf_push_cstr(out, "F["); buf_push_u64(out, inst->u.pair.dst.offset);
            buf_push_cstr(out, "]=F["); buf_push_u64(out, inst->u.pair.src.offset);
            buf_push_cstr(out, "]!=0;"); break;
        case MIR_UNWRAP_SOME:
            emit_copy_f(out, inst->u.unary_off.dst.offset,
                        inst->u.unary_off.src.offset + inst->u.unary_off.offset,
                        inst->u.unary_off.dst.width);
            break;
        case MIR_STORE_SLICE:
            buf_push_cstr(out, "put_slice("); emit_at(out, inst->u.store_slice.place);
            buf_push_cstr(out, ",0,"); buf_push_u64(out, inst->u.store_slice.offset);
            buf_push_cstr(out, "ull,"); buf_push_u64(out, inst->u.store_slice.len);
            buf_push_cstr(out, "ull);"); break;
        case MIR_STORE_BYTES:
            buf_push_cstr(out, "memcpy("); emit_at(out, inst->u.store_bytes.place);
            buf_push_cstr(out, ",at(0,"); buf_push_u64(out, inst->u.store_bytes.offset);
            buf_push_cstr(out, "ull),"); buf_push_u64(out, inst->u.store_bytes.len);
            buf_push_cstr(out, ");"); break;
        case MIR_PTR_OFFSET:
        case MIR_LOAD_PTR:
        case MIR_STORE_PTR:
            emit_ptr_op(out, inst); break;
        case MIR_SLICE_LEN:
        case MIR_SUB_SLICE:
        case MIR_SLICE_INDEX:
        case MIR_SLICE_ELEM_ADDR:
        case MIR_SLICE_STORE:
        case MIR_FRAME_SLICE:
        case MIR_PTR_SLICE:
        case MIR_BUFFER_AS_SLICE:
            emit_slice_op(out, inst); break;
        case MIR_HEAP_RESERVE:
        case MIR_HEAP_GROW:
        case MIR_HEAP_PUSH:
        case MIR_HEAP_EXTEND:
        case MIR_HEAP_POP:
        case MIR_HEAP_FREE:
        case MIR_CLOSURE_FREE:
        case MIR_CLOSURE_HEAP:
            emit_heap_op(out, inst); break;
        case MIR_SYS:
            emit_sys(out, fn, inst); break;
        case MIR_CALL:
        case MIR_CALL_INDIRECT:
        case MIR_CALL_OBJECT:
            emit_call_op(out, fn, inst); break;
    }
}

static void emit_function(Buf *out, uint32_t index, const MirFunction *fn) {
    uint32_t size = fn->frame_size > 0 ? fn->frame_size : 1u;
    buf_push_cstr(out, "void f"); buf_push_u64(out, index);
    buf_push_cstr(out, "(u8*ret,const u8*const*args){_Alignas(16) u8 F[");
    buf_push_u64(out, size);
    buf_push_cstr(out, "];\n");
    for (uint32_t i = 0; i < fn->param_count; i++) {
        uint32_t w = fn->params[i].width;
        if (w == 0) continue;
        if (w == 1) {
            buf_push_cstr(out, "F["); buf_push_u64(out, fn->params[i].offset);
            buf_push_cstr(out, "]=*args["); buf_push_u64(out, i); buf_push_cstr(out, "];\n");
        } else if (w == 2 || w == 4 || w == 8) {
            buf_push_cstr(out, st_name(w)); emit_at(out, fn->params[i]);
            buf_push_byte(out, ','); buf_push_cstr(out, ld_name(w));
            buf_push_cstr(out, "args["); buf_push_u64(out, i); buf_push_cstr(out, "]));\n");
        } else {
            buf_push_cstr(out, "memcpy("); emit_at(out, fn->params[i]);
            buf_push_cstr(out, ",args["); buf_push_u64(out, i);
            buf_push_cstr(out, "],"); buf_push_u64(out, w); buf_push_cstr(out, ");\n");
        }
    }
    for (uint32_t b = 0; b < fn->block_count; b++) {
        const MirBlock *blk = &fn->blocks[b];
        buf_push_byte(out, 'b'); buf_push_u64(out, b); buf_push_cstr(out, ":;\n");
        const MirInst *insts = fn->insts + blk->inst_start;
        for (uint32_t i = 0; i < blk->inst_len; i++) {
            emit_inst(out, fn, &insts[i]);
            buf_push_byte(out, '\n');
        }
        switch ((TermKind)blk->term.kind) {
            case TERM_RETURN:
                if (blk->term.has_value) {
                    uint32_t w = blk->term.place.width;
                    if (w == 0) {
                        buf_push_cstr(out, "return;\n");
                    } else if (w == 1) {
                        buf_push_cstr(out, "if(ret)*ret=F["); buf_push_u64(out, blk->term.place.offset);
                        buf_push_cstr(out, "];return;\n");
                    } else if (w == 2 || w == 4 || w == 8) {
                        buf_push_cstr(out, "if(ret)"); buf_push_cstr(out, st_name(w));
                        buf_push_cstr(out, "ret,"); buf_push_cstr(out, ld_name(w));
                        emit_at(out, blk->term.place); buf_push_cstr(out, "));return;\n");
                    } else {
                        buf_push_cstr(out, "if(ret)memcpy(ret,"); emit_at(out, blk->term.place);
                        buf_push_byte(out, ','); buf_push_u64(out, w);
                        buf_push_cstr(out, ");return;\n");
                    }
                } else {
                    buf_push_cstr(out, "return;\n");
                }
                break;
            case TERM_GOTO:
                buf_push_cstr(out, "goto b"); buf_push_u64(out, blk->term.target);
                buf_push_cstr(out, ";\n");
                break;
            case TERM_BRANCH:
                buf_push_cstr(out, "if(F["); buf_push_u64(out, blk->term.place.offset);
                buf_push_cstr(out, "])goto b"); buf_push_u64(out, blk->term.target);
                buf_push_cstr(out, ";goto b"); buf_push_u64(out, blk->term.else_target);
                buf_push_cstr(out, ";\n");
                break;
        }
    }
    buf_push_cstr(out, "}\n");
}

void native_emit_runtime(const Program *prog, Buf *out) {
    buf_clear(out);
    buf_push_cstr(out, "#define SEED_PART0 1\n");
    buf_push_cstr(out, "#define SEED_WATCH \"(while kill -0 \\\"$1\\\"; do sleep 0.2; done; rm -rf -- \\\"$2\\\") </dev/null >/dev/null 2>&1 &\"\n");
    buf_push_bytes(out, SEED_PRELUDE, SEED_PRELUDE_LEN);
    for (uint32_t i = 0; i < prog->fn_count; i++) {
        if (prog->functions[i].is_placeholder) continue;
        buf_push_cstr(out, "Fun f"); buf_push_u64(out, i); buf_push_cstr(out, ";\n");
    }
    buf_push_cstr(out, "const u64 seed_rodata[]={");
    size_t rlen = prog->rodata.len;
    for (size_t i = 0; i < rlen; i += 8) {
        uint8_t word[8] = {0};
        size_t chunk = (rlen - i) < 8 ? (rlen - i) : 8;
        memcpy(word, prog->rodata.data + i, chunk);
        uint64_t v;
        memcpy(&v, word, 8);
        buf_push_hex64(out, v);
        buf_push_cstr(out, "ull,");
    }
    buf_push_cstr(out, "0};\nFun *const seed_functions[]={");
    for (uint32_t i = 0; i < prog->fn_count; i++) {
        if (prog->functions[i].is_placeholder) {
            buf_push_cstr(out, "f_stub,");
        } else {
            buf_push_byte(out, 'f');
            buf_push_u64(out, i);
            buf_push_byte(out, ',');
        }
    }
    buf_push_cstr(out, "};\nconst u8 seed_has_env[]={");
    for (uint32_t i = 0; i < prog->fn_count; i++) {
        buf_push_byte(out, prog->functions[i].has_env ? '1' : '0');
        buf_push_byte(out, ',');
    }
    buf_push_cstr(out, "};\n#define SEED_ENTRY ");
    buf_push_u64(out, prog->entry);
    buf_push_cstr(out, SEED_ENTRY_CODE);
}

void native_emit_fn_part(const Program *prog, const uint32_t *fn_ids, uint32_t fn_count, Buf *out) {
    buf_clear(out);
    buf_push_bytes(out, SEED_PRELUDE, SEED_PRELUDE_LEN);

    uint8_t *needed = xcalloc(prog->fn_count > 0 ? prog->fn_count : 1u, 1);
    for (uint32_t idx = 0; idx < fn_count; idx++) {
        const MirFunction *fn = &prog->functions[fn_ids[idx]];
        for (uint32_t k = 0; k < fn->inst_count; k++) {
            if (fn->insts[k].op == MIR_CALL) {
                FnId c = fn->insts[k].u.call.callee;
                if (c < prog->fn_count) needed[c] = 1;
            }
        }
    }
    for (uint32_t i = 0; i < prog->fn_count; i++) {
        if (needed[i]) {
            buf_push_cstr(out, "Fun f"); buf_push_u64(out, i); buf_push_cstr(out, ";\n");
        }
    }
    free(needed);

    for (uint32_t idx = 0; idx < fn_count; idx++) {
        uint32_t fid = fn_ids[idx];
        emit_function(out, fid, &prog->functions[fid]);
    }
}
