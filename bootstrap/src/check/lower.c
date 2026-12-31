#include "check.h"

void lowerer_init(Lowerer *l, CompileState *st, ModuleId mod_id, Type ret_ty, bool ephemeral) {
    memset(l, 0, sizeof(*l));
    l->st = st;
    l->module_id = mod_id;
    l->return_type = ret_ty;
    l->ephemeral = ephemeral;
    l_push_scope(l);
    l_new_block(l);
}

void lowerer_free(Lowerer *l) {
    for (uint32_t i = 0; i < l->block_len; i++) {
        free(l->blocks[i].insts);
    }
    free(l->blocks);
    free(l->bindings);
    free(l->scope_marks);
    free(l->cleanups);
    free(l->defer_marks);
    free(l->loops);
    free(l->prologue);
    free(l->args_pool);
}

MirFunction lowerer_finalize(Lowerer *l, const Place *params, uint32_t param_count, bool has_env, const char *name_opt) {
    Arena *dst = l->ephemeral ? &l->st->scratch : &l->st->prog;
    uint32_t total_insts = l->prologue_len;
    for (uint32_t i = 0; i < l->block_len; i++) total_insts += l->blocks[i].len;

    MirFunction mf;
    memset(&mf, 0, sizeof(mf));
    mf.frame_size = l->frame_size;
    mf.has_env = has_env;
    mf.is_placeholder = false;
    mf.block_count = l->block_len;
    mf.inst_count = total_insts;
    mf.arg_count = l->args_len;
    mf.param_count = param_count;

    if (seed_verbose() && name_opt && !l->ephemeral) {
        mf.name = arena_strdup(dst, name_opt, strlen(name_opt));
    }
    if (l->block_len > 0) {
        mf.blocks = ARENA_ARR_RAW(dst, MirBlock, l->block_len);
    }
    if (total_insts > 0) {
        mf.insts = ARENA_ARR_RAW(dst, MirInst, total_insts);
    }
    if (l->args_len > 0) {
        mf.args = ARENA_ARR_RAW(dst, Place, l->args_len);
        memcpy(mf.args, l->args_pool, l->args_len * sizeof(Place));
    }
    if (param_count > 0) {
        mf.params = ARENA_ARR_RAW(dst, Place, param_count);
        memcpy(mf.params, params, param_count * sizeof(Place));
    }

    uint32_t pos = 0;
    for (uint32_t i = 0; i < l->block_len; i++) {
        uint32_t start = pos;
        if (i == 0 && l->prologue_len > 0) {
            /* Emit closure capture loads in reverse discovery order to match Rust blocks[0].insert(0, ...) */
            for (int64_t k = (int64_t)l->prologue_len - 1; k >= 0; k--) {
                mf.insts[pos++] = l->prologue[k];
            }
        }
        if (l->blocks[i].len > 0) {
            memcpy(mf.insts + pos, l->blocks[i].insts, l->blocks[i].len * sizeof(MirInst));
            pos += l->blocks[i].len;
        }
        mf.blocks[i].inst_start = start;
        mf.blocks[i].inst_len = pos - start;
        mf.blocks[i].term = l->blocks[i].term;
    }
    return mf;
}

void l_finish_body(Lowerer *l) {
    if (l->terminated) return;
    if (type_kind(&l->st->types, l->return_type) == TK_RESULT) {
        uint32_t rid = type_payload(&l->st->types, l->return_type);
        if (l->st->types.results.data[rid].ok == TY_VOID) {
            Place p = l_alloc_place(l, l->return_type);
            MirInst z = {.op = MIR_ZERO};
            z.u.store.place = p;
            l_emit(l, z);
            l_terminate(l, (Terminator){TERM_RETURN, true, p, 0, 0});
            return;
        }
    }
    l_terminate(l, (Terminator){TERM_RETURN, false, {0, 0}, 0, 0});
}

void l_push_scope(Lowerer *l) {
    if (l->scope_depth >= l->scope_cap) {
        uint32_t nc = l->scope_cap ? l->scope_cap * 2 : 16;
        l->scope_marks = (uint32_t *)xrealloc(l->scope_marks, nc * sizeof(uint32_t));
        l->defer_marks = (uint32_t *)xrealloc(l->defer_marks, nc * sizeof(uint32_t));
        l->scope_cap = nc;
    }
    l->scope_marks[l->scope_depth] = l->binding_len;
    l->defer_marks[l->scope_depth] = l->cleanup_len;
    l->scope_depth++;
}

bool l_pop_scope(Lowerer *l) {
    uint32_t d = l->scope_depth - 1;
    uint32_t c_start = l->defer_marks[d];
    uint32_t c_end = l->cleanup_len;
    bool ok = true;
    if (!l->terminated && c_end > c_start) {
        uint32_t n = c_end - c_start;
        Cleanup stack_c[16];
        Cleanup *copy = n <= 16 ? stack_c : (Cleanup *)xmalloc(n * sizeof(Cleanup));
        memcpy(copy, l->cleanups + c_start, n * sizeof(Cleanup));
        for (int64_t i = (int64_t)n - 1; i >= 0; i--) {
            if (l->terminated) break;
            if (!l_run_cleanup(l, copy[i])) { ok = false; break; }
        }
        if (copy != stack_c) free(copy);
    }
    l->cleanup_len = c_start;
    l->binding_len = l->scope_marks[d];
    l->scope_depth = d;
    return ok;
}

bool l_run_defers_from(Lowerer *l, uint32_t depth) {
    uint32_t saved_bind_len = l->binding_len;
    uint32_t c_start = l->defer_marks[depth];
    uint32_t c_end = l->cleanup_len;
    if (c_end <= c_start) return true;
    uint32_t n = c_end - c_start;
    Cleanup stack_c[32];
    Cleanup *copy = n <= 32 ? stack_c : (Cleanup *)xmalloc(n * sizeof(Cleanup));
    memcpy(copy, l->cleanups + c_start, n * sizeof(Cleanup));
    bool ok = true;
    for (int64_t i = (int64_t)n - 1; i >= 0; i--) {
        if (l->terminated) break;
        if (!l_run_cleanup(l, copy[i])) { ok = false; break; }
    }
    if (copy != stack_c) free(copy);
    l->binding_len = saved_bind_len;
    return ok;
}

bool l_run_all_defers(Lowerer *l) {
    return l_run_defers_from(l, 0);
}

uint32_t l_new_block(Lowerer *l) {
    if (l->block_len >= l->block_cap) {
        l->block_cap = l->block_cap ? l->block_cap * 2 : 16;
        l->blocks = (BuildBlock *)xrealloc(l->blocks, l->block_cap * sizeof(BuildBlock));
    }
    uint32_t id = l->block_len++;
    memset(&l->blocks[id], 0, sizeof(BuildBlock));
    l->blocks[id].term.kind = TERM_RETURN;
    return id;
}

void l_emit(Lowerer *l, MirInst inst) {
    if (inst.op == MIR_CALL) {
        VEC_PUSH(&l->st->referenced, inst.u.call.callee);
    }
    BuildBlock *bb = &l->blocks[l->cur_block];
    if (bb->len >= bb->cap) {
        bb->cap = bb->cap ? bb->cap * 2 : 16;
        bb->insts = (MirInst *)xrealloc(bb->insts, bb->cap * sizeof(MirInst));
    }
    bb->insts[bb->len++] = inst;
}

uint32_t l_push_args(Lowerer *l, const Place *args, uint32_t count) {
    uint32_t start = l->args_len;
    if (count == 0) return start;
    if (l->args_len + count > l->args_cap) {
        uint32_t nc = l->args_cap ? l->args_cap * 2 : 16;
        while (nc < l->args_len + count) nc *= 2;
        l->args_pool = (Place *)xrealloc(l->args_pool, nc * sizeof(Place));
        l->args_cap = nc;
    }
    memcpy(l->args_pool + l->args_len, args, count * sizeof(Place));
    l->args_len += count;
    return start;
}

void l_terminate(Lowerer *l, Terminator term) {
    l->blocks[l->cur_block].term = term;
    l->terminated = true;
}

void l_switch_to(Lowerer *l, uint32_t bb) {
    l->cur_block = bb;
    l->terminated = false;
}

Place l_alloc_place(Lowerer *l, Type ty) {
    uint32_t width = types_width(&l->st->types, ty);
    uint32_t align = types_align(&l->st->types, ty);
    uint32_t offset = align_up_u32(l->frame_size, align);
    l->frame_size = offset + (width > 0 ? width : 1u);
    return (Place){offset, width};
}

uint32_t l_alloc_array(Lowerer *l, Type ty, uint32_t count) {
    uint32_t width = types_width(&l->st->types, ty);
    uint32_t align = types_align(&l->st->types, ty);
    uint32_t offset = align_up_u32(l->frame_size, align);
    l->frame_size = offset + width * count;
    return offset;
}

Place l_emit_const_bytes(Lowerer *l, Type ty, const uint8_t *bytes, uint32_t len) {
    Place place = l_alloc_place(l, ty);
    if (len > 0) {
        uint64_t off = (uint64_t)l->st->rodata.len;
        buf_push_bytes(&l->st->rodata, bytes, len);
        MirInst inst = {.op = MIR_STORE_BYTES};
        inst.u.store_bytes.place = place;
        inst.u.store_bytes.offset = off;
        inst.u.store_bytes.len = len;
        l_emit(l, inst);
    }
    return place;
}

bool l_lookup_local(Lowerer *l, Sym name, Local *out) {
    for (int64_t i = (int64_t)l->binding_len - 1; i >= 0; i--) {
        if (l->bindings[i].name == name) {
            if (out) *out = l->bindings[i].local;
            return true;
        }
    }
    return l_capture(l, name, out);
}

bool l_lookup_local_checked(Lowerer *l, Text name, Local *out) {
    Sym sym = intern_str(&l->st->intern, name.text.ptr, name.text.len);
    if (!l_lookup_local(l, sym, out)) {
        diag_set(l->st->diag, "UNKNOWN_LOCAL", name.span, "unknown local `%.*s`", (int)name.text.len, name.text.ptr);
        return false;
    }
    return true;
}

static void push_binding(Lowerer *l, Sym name, Local local) {
    if (l->binding_len >= l->binding_cap) {
        l->binding_cap = l->binding_cap ? l->binding_cap * 2 : 32;
        l->bindings = (ScopeBinding *)xrealloc(l->bindings, l->binding_cap * sizeof(ScopeBinding));
    }
    l->bindings[l->binding_len++] = (ScopeBinding){name, local};
}

bool l_define_local(Lowerer *l, Text name, Local local) {
    if (!l_register_drop(l, local, name.span)) return false;
    Sym sym = intern_str(&l->st->intern, name.text.ptr, name.text.len);
    push_binding(l, sym, local);
    return true;
}

static Place wrap_any(Lowerer *l, Place place, Type actual) {
    Place copy = l_alloc_place(l, actual);
    if (copy.width > 0) {
        MirInst ci = {.op = MIR_COPY};
        ci.u.pair.dst = copy;
        ci.u.pair.src = place;
        l_emit(l, ci);
    }
    Place dst = l_alloc_place(l, TY_ANY);
    uint64_t tag = types_any_tag(&l->st->types, actual);
    MirInst st = {.op = MIR_STORE, .sub0 = INT_USIZE};
    st.u.store.place = (Place){dst.offset, 8};
    st.u.store.val = tag;
    l_emit(l, st);
    MirInst ao = {.op = MIR_ADDR_OF};
    ao.u.pair.dst = (Place){dst.offset + ANY_PTR_OFFSET, ANY_WIDTH - ANY_PTR_OFFSET};
    ao.u.pair.src = copy;
    l_emit(l, ao);
    return dst;
}

bool l_wrap_if_needed(Lowerer *l, Place place, Type actual, Type expected, Span span, Place *out_p, Type *out_ty) {
    if (expected == TYPE_NONE || actual == expected) {
        *out_p = place;
        *out_ty = actual;
        return true;
    }
    Place cp;
    Type cty;
    if (l_coerce_fun(l, place, actual, expected, &cp, &cty)) {
        return l_wrap_if_needed(l, cp, cty, expected, span, out_p, out_ty);
    }
    if (expected == TY_ANY) {
        *out_p = wrap_any(l, place, actual);
        *out_ty = TY_ANY;
        return true;
    }
    if (type_unwrap_optional(&l->st->types, expected) == actual) {
        Place dst = l_alloc_place(l, expected);
        uint32_t poff = types_payload_offset(&l->st->types, expected);
        MirInst ws = {.op = MIR_WRAP_SOME};
        ws.u.unary_off.dst = dst;
        ws.u.unary_off.src = place;
        ws.u.unary_off.offset = poff;
        l_emit(l, ws);
        *out_p = dst;
        *out_ty = expected;
        return true;
    }
    if (type_kind(&l->st->types, expected) == TK_RESULT) {
        uint32_t rid = type_payload(&l->st->types, expected);
        Type ok_ty = l->st->types.results.data[rid].ok;
        Type err_ty = l->st->types.results.data[rid].err;
        uint32_t poff = l->st->types.results.data[rid].payload_offset;
        if (actual == ok_ty || actual == err_ty) {
            uint8_t tag = (actual == ok_ty) ? 0 : 1;
            Place dst = l_alloc_place(l, expected);
            MirInst zi = {.op = MIR_ZERO};
            zi.u.store.place = dst;
            l_emit(l, zi);
            MirInst si = {.op = MIR_STORE, .sub0 = INT_U8};
            si.u.store.place = (Place){dst.offset, 1};
            si.u.store.val = tag;
            l_emit(l, si);
            uint32_t pw = types_width(&l->st->types, actual);
            if (pw > 0) {
                MirInst ci = {.op = MIR_COPY};
                ci.u.pair.dst = (Place){dst.offset + poff, pw};
                ci.u.pair.src = place;
                l_emit(l, ci);
            }
            *out_p = dst;
            *out_ty = expected;
            return true;
        }
        if (type_unwrap_optional(&l->st->types, ok_ty) == actual) {
            Place some_p;
            Type some_ty;
            if (!l_wrap_if_needed(l, place, actual, ok_ty, span, &some_p, &some_ty)) return false;
            return l_wrap_if_needed(l, some_p, ok_ty, expected, span, out_p, out_ty);
        }
    }
    Buf b1, b2;
    buf_init(&b1, 32);
    buf_init(&b2, 32);
    const char *en = types_name_cstr(&l->st->types, expected, &b1);
    const char *an = types_name_cstr(&l->st->types, actual, &b2);
    diag_set(l->st->diag, "TYPE_MISMATCH", span, "expected `%s`, found `%s`", en, an);
    buf_free(&b1);
    buf_free(&b2);
    return false;
}

bool lower_function(
    CompileState *st, ModuleId mod_id,
    const Parameter *params, const Type *param_types, uint32_t param_count,
    Type ret_ty, Stmt *const *body, uint32_t body_count,
    bool destructor, const char *name_opt, MirFunction *out
) {
    Lowerer l;
    lowerer_init(&l, st, mod_id, ret_ty, false);
    Place stack_pp[16];
    Place *pp = param_count <= 16 ? stack_pp : (Place *)xmalloc(param_count * sizeof(Place));
    bool ok = true;
    for (uint32_t i = 0; i < param_count; i++) {
        Place p = l_alloc_place(&l, param_types[i]);
        Local loc = {p, param_types[i]};
        if (destructor && i == 0) {
            Sym psym = intern_str(&st->intern, params[i].name.text.ptr, params[i].name.text.len);
            push_binding(&l, psym, loc);
        } else {
            if (!l_define_local(&l, params[i].name, loc)) { ok = false; break; }
        }
        pp[i] = p;
    }
    if (ok) ok = l_lower_block(&l, body, body_count);
    if (ok) ok = l_pop_scope(&l);
    if (ok) {
        l_finish_body(&l);
        *out = lowerer_finalize(&l, pp, param_count, false, name_opt);
    }
    if (pp != stack_pp) free(pp);
    lowerer_free(&l);
    return ok;
}

bool parse_integer_lit(Type ty, Text value, uint64_t *out, Diag *diag) {
    Str s = value.text;
    tables_integer_suffix(&s);
    uint32_t radix = 10;
    if (str_starts_with(s, NAME_HEX_PREFIX)) {
        s.ptr += 2; s.len -= 2; radix = 16;
    } else if (str_starts_with(s, NAME_BIN_PREFIX)) {
        s.ptr += 2; s.len -= 2; radix = 2;
    }
    const PrimSpec *spec = tables_prim_of(ty);
    uint64_t max_val = (ty == TY_U8) ? UINT8_MAX : (ty == TY_U16) ? UINT16_MAX
                     : (ty == TY_U32) ? UINT32_MAX : UINT64_MAX;
    uint64_t acc = 0;
    bool any_digit = false;
    bool overflow = false;
    for (uint32_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        if (c == '_') continue;
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else { overflow = true; break; }
        if (d >= radix) { overflow = true; break; }
        any_digit = true;
        if (acc > (max_val - d) / radix) { overflow = true; break; }
        acc = acc * radix + d;
    }
    if (!any_digit || overflow) {
        diag_set(diag, spec->range_code, value.span,
                 "integer literal `%.*s` is out of range for `%s`",
                 (int)value.text.len, value.text.ptr, spec->name);
        return false;
    }
    *out = acc;
    return true;
}
