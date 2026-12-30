#include "check.h"
#include <limits.h>

void program_free(Program *p) {
    arena_free(&p->arena);
    buf_free(&p->rodata);
    free(p->functions);
    p->functions = NULL;
    p->fn_count = 0;
}

MirFunction make_placeholder_fn(void) {
    static MirBlock empty_block = {0, 0, {TERM_RETURN, false, {0, 0}, 0, 0}};
    MirFunction f;
    memset(&f, 0, sizeof(f));
    f.blocks = &empty_block;
    f.block_count = 1;
    f.is_placeholder = true;
    return f;
}

Str state_source_slice(const CompileState *st, SourceRef ref) {
    const ModuleEnv *m = &st->modules.data[ref.module_id];
    Str s = {m->source.ptr + ref.start, ref.end - ref.start};
    return s;
}

void state_set_pending_fn(CompileState *st, FnId id, PendingFunction pf) {
    if (id >= st->pending_fn_cap) {
        uint32_t ncap = st->pending_fn_cap ? st->pending_fn_cap * 2 : 256;
        while (ncap <= id) ncap *= 2;
        st->pending_fns = (PendingFunction *)xrealloc(st->pending_fns, ncap * sizeof(PendingFunction));
        st->pending_fn_active = (uint8_t *)xrealloc(st->pending_fn_active, ncap * sizeof(uint8_t));
        memset(st->pending_fn_active + st->pending_fn_cap, 0, ncap - st->pending_fn_cap);
        st->pending_fn_cap = ncap;
    }
    st->pending_fns[id] = pf;
    st->pending_fn_active[id] = 1;
}

bool state_take_pending_fn(CompileState *st, FnId id, PendingFunction *out) {
    if (id >= st->pending_fn_cap || !st->pending_fn_active[id]) return false;
    st->pending_fn_active[id] = 0;
    *out = st->pending_fns[id];
    return true;
}

void state_set_pending_struct(CompileState *st, uint32_t sid, ModuleId mid, SourceRef src) {
    if (sid >= st->pending_struct_cap) {
        uint32_t ncap = st->pending_struct_cap ? st->pending_struct_cap * 2 : 128;
        while (ncap <= sid) ncap *= 2;
        st->pending_structs = (PendingType *)xrealloc(st->pending_structs, ncap * sizeof(PendingType));
        memset(st->pending_structs + st->pending_struct_cap, 0, (ncap - st->pending_struct_cap) * sizeof(PendingType));
        st->pending_struct_cap = ncap;
    }
    st->pending_structs[sid] = (PendingType){true, mid, src};
}

bool state_take_pending_struct(CompileState *st, uint32_t sid, ModuleId *mid, SourceRef *src) {
    if (sid >= st->pending_struct_cap || !st->pending_structs[sid].active) return false;
    st->pending_structs[sid].active = false;
    *mid = st->pending_structs[sid].module_id;
    *src = st->pending_structs[sid].src;
    return true;
}

void state_set_pending_enum(CompileState *st, uint32_t eid, ModuleId mid, SourceRef src) {
    if (eid >= st->pending_enum_cap) {
        uint32_t ncap = st->pending_enum_cap ? st->pending_enum_cap * 2 : 128;
        while (ncap <= eid) ncap *= 2;
        st->pending_enums = (PendingType *)xrealloc(st->pending_enums, ncap * sizeof(PendingType));
        memset(st->pending_enums + st->pending_enum_cap, 0, (ncap - st->pending_enum_cap) * sizeof(PendingType));
        st->pending_enum_cap = ncap;
    }
    st->pending_enums[eid] = (PendingType){true, mid, src};
}

bool state_take_pending_enum(CompileState *st, uint32_t eid, ModuleId *mid, SourceRef *src) {
    if (eid >= st->pending_enum_cap || !st->pending_enums[eid].active) return false;
    st->pending_enums[eid].active = false;
    *mid = st->pending_enums[eid].module_id;
    *src = st->pending_enums[eid].src;
    return true;
}

const FnSigEntry *mod_find_sig(const ModuleEnv *env, Sym name) {
    uint32_t idx = 0;
    if (!u64map_get(&env->sig_map, name, &idx)) return NULL;
    return &env->sigs[idx];
}

const GenEntry *mod_find_gen(const ModuleEnv *env, Sym name) {
    uint32_t idx = 0;
    if (!u64map_get(&env->gen_map, name, &idx)) return NULL;
    return &env->generics[idx];
}

ConstEntry *mod_find_const(ModuleEnv *env, Sym name) {
    uint32_t idx = 0;
    if (!u64map_get(&env->const_map, name, &idx)) return NULL;
    return &env->consts[idx];
}

bool mod_find_alias(const ModuleEnv *env, Sym alias, ModuleId *out) {
    for (uint32_t i = 0; i < env->alias_count; i++) {
        if (env->module_aliases[i].alias == alias) {
            *out = env->module_aliases[i].mod_id;
            return true;
        }
    }
    return false;
}

static void mod_add_alias(ModuleEnv *env, Sym alias, ModuleId mod_id) {
    for (uint32_t i = 0; i < env->alias_count; i++) {
        if (env->module_aliases[i].alias == alias) {
            env->module_aliases[i].mod_id = mod_id;
            return;
        }
    }
    if (env->alias_count >= env->alias_cap) {
        env->alias_cap = env->alias_cap ? env->alias_cap * 2 : 8;
        env->module_aliases = (ModAliasEntry *)xrealloc(env->module_aliases, env->alias_cap * sizeof(ModAliasEntry));
    }
    env->module_aliases[env->alias_count++] = (ModAliasEntry){alias, mod_id};
}

static void mod_add_sig(ModuleEnv *env, Sym name, Signature sig, bool is_pub) {
    uint32_t idx = 0;
    if (u64map_get(&env->sig_map, name, &idx)) {
        env->sigs[idx] = (FnSigEntry){name, sig, is_pub};
    } else {
        if (env->sig_count >= env->sig_cap) {
            env->sig_cap = env->sig_cap ? env->sig_cap * 2 : 16;
            env->sigs = (FnSigEntry *)xrealloc(env->sigs, env->sig_cap * sizeof(FnSigEntry));
        }
        idx = env->sig_count++;
        env->sigs[idx] = (FnSigEntry){name, sig, is_pub};
        u64map_put(&env->sig_map, name, idx);
    }
    if (!is_pub) u64map_put(&env->private_fns, name, 1);
}

static void mod_add_gen(ModuleEnv *env, Sym name, uint32_t tmpl_id, bool is_pub) {
    uint32_t idx = 0;
    if (u64map_get(&env->gen_map, name, &idx)) {
        env->generics[idx] = (GenEntry){name, tmpl_id, is_pub};
    } else {
        if (env->gen_count >= env->gen_cap) {
            env->gen_cap = env->gen_cap ? env->gen_cap * 2 : 8;
            env->generics = (GenEntry *)xrealloc(env->generics, env->gen_cap * sizeof(GenEntry));
        }
        idx = env->gen_count++;
        env->generics[idx] = (GenEntry){name, tmpl_id, is_pub};
        u64map_put(&env->gen_map, name, idx);
    }
    if (!is_pub) u64map_put(&env->private_fns, name, 1);
}

static void mod_add_const(ModuleEnv *env, Sym name, SourceRef src) {
    uint32_t idx = 0;
    ConstEntry ce = {name, CONST_PENDING, src, TYPE_NONE, NULL, 0};
    if (u64map_get(&env->const_map, name, &idx)) {
        env->consts[idx] = ce;
    } else {
        if (env->const_count >= env->const_cap) {
            env->const_cap = env->const_cap ? env->const_cap * 2 : 8;
            env->consts = (ConstEntry *)xrealloc(env->consts, env->const_cap * sizeof(ConstEntry));
        }
        idx = env->const_count++;
        env->consts[idx] = ce;
        u64map_put(&env->const_map, name, idx);
    }
}

void state_push_comptime_frame(CompileState *st) {
    ComptimeFrame f = {NULL, 0, 0};
    VEC_PUSH(&st->comptime_env, f);
}

void state_pop_comptime_frame(CompileState *st) {
    if (st->comptime_env.len == 0) return;
    ComptimeFrame *f = &st->comptime_env.data[--st->comptime_env.len];
    for (uint32_t i = 0; i < f->count; i++) free(f->items[i].bytes);
    free(f->items);
}

void state_add_comptime_binding(CompileState *st, Sym name, Type ty, const uint8_t *bytes, uint32_t len) {
    ComptimeFrame *f = &st->comptime_env.data[st->comptime_env.len - 1];
    uint8_t *copy = NULL;
    if (len > 0) {
        copy = (uint8_t *)xmalloc(len);
        memcpy(copy, bytes, len);
    }
    for (uint32_t i = 0; i < f->count; i++) {
        if (f->items[i].name == name) {
            free(f->items[i].bytes);
            f->items[i].ty = ty;
            f->items[i].bytes = copy;
            f->items[i].byte_len = len;
            return;
        }
    }
    if (f->count >= f->cap) {
        f->cap = f->cap ? f->cap * 2 : 8;
        f->items = (ComptimeBinding *)xrealloc(f->items, f->cap * sizeof(ComptimeBinding));
    }
    f->items[f->count++] = (ComptimeBinding){name, ty, copy, len};
}

bool state_lookup_comptime(const CompileState *st, Sym name, Type *out_ty, const uint8_t **out_bytes, uint32_t *out_len) {
    for (int64_t i = (int64_t)st->comptime_env.len - 1; i >= 0; i--) {
        const ComptimeFrame *f = &st->comptime_env.data[i];
        for (uint32_t j = 0; j < f->count; j++) {
            if (f->items[j].name == name) {
                if (out_ty) *out_ty = f->items[j].ty;
                if (out_bytes) *out_bytes = f->items[j].bytes;
                if (out_len) *out_len = f->items[j].byte_len;
                return true;
            }
        }
    }
    return false;
}

/* Monomorph cache helpers */
static uint32_t hash_mono(uint32_t tmpl_id, const GenericArg *args, uint32_t n) {
    uint64_t h = hash_u64(tmpl_id);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t v = args[i].is_const ? (args[i].u.val ^ 0x9e3779b97f4a7c15ull) : (uint64_t)args[i].u.ty;
        h = hash_u64(h ^ v);
    }
    return (uint32_t)h | 1u;
}

static bool mono_eq(const MonoEntry *e, uint32_t tmpl_id, const GenericArg *args, uint32_t n) {
    if (e->template_id != tmpl_id || e->arg_count != n) return false;
    for (uint32_t i = 0; i < n; i++) {
        if (e->args[i].is_const != args[i].is_const) return false;
        if (args[i].is_const) {
            if (e->args[i].u.val != args[i].u.val) return false;
        } else {
            if (e->args[i].u.ty != args[i].u.ty) return false;
        }
    }
    return true;
}

static void grow_mono_slots(CompileState *st) {
    uint32_t ncap = st->mono_slot_cap ? st->mono_slot_cap * 2 : 64;
    IdxSlot *ns = (IdxSlot *)xcalloc(ncap, sizeof(IdxSlot));
    uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < st->mono_cache.len; i++) {
        const MonoEntry *e = &st->mono_cache.data[i];
        uint32_t h = hash_mono(e->template_id, e->args, e->arg_count);
        uint32_t idx = h & mask;
        while (ns[idx].val) idx = (idx + 1) & mask;
        ns[idx].hash = h;
        ns[idx].val = i + 1;
    }
    free(st->mono_slots);
    st->mono_slots = ns;
    st->mono_slot_cap = ncap;
}

static bool mono_cache_get(const CompileState *st, uint32_t tmpl_id, const GenericArg *args, uint32_t n, Signature *out) {
    if (!st->mono_slot_cap) return false;
    uint32_t h = hash_mono(tmpl_id, args, n);
    uint32_t mask = st->mono_slot_cap - 1;
    uint32_t idx = h & mask;
    while (st->mono_slots[idx].val) {
        if (st->mono_slots[idx].hash == h) {
            const MonoEntry *e = &st->mono_cache.data[st->mono_slots[idx].val - 1];
            if (mono_eq(e, tmpl_id, args, n)) {
                *out = e->sig;
                return true;
            }
        }
        idx = (idx + 1) & mask;
    }
    return false;
}

static void mono_cache_put(CompileState *st, uint32_t tmpl_id, const GenericArg *args, uint32_t n, Signature sig) {
    if ((st->mono_cache.len + 1) * 10 >= st->mono_slot_cap * 7) grow_mono_slots(st);
    GenericArg *copy = n ? ARENA_ARR_RAW(&st->meta, GenericArg, n) : NULL;
    if (n) memcpy(copy, args, n * sizeof(GenericArg));
    uint32_t pos = st->mono_cache.len;
    MonoEntry me = {tmpl_id, copy, n, sig};
    VEC_PUSH(&st->mono_cache, me);
    uint32_t h = hash_mono(tmpl_id, copy, n);
    uint32_t mask = st->mono_slot_cap - 1;
    uint32_t idx = h & mask;
    while (st->mono_slots[idx].val) idx = (idx + 1) & mask;
    st->mono_slots[idx].hash = h;
    st->mono_slots[idx].val = pos + 1;
}

static bool resolve_signature(
    CompileState *st, ModuleId mod_id,
    const Parameter *params, uint32_t param_count, const TypeExpr *ret_ty_expr,
    Type **out_params, Type *out_ret
) {
    Type *pt = param_count ? ARENA_ARR_RAW(&st->meta, Type, param_count) : NULL;
    for (uint32_t i = 0; i < param_count; i++) {
        if (!ct_resolve_value_type(st, mod_id, params[i].ty, &pt[i])) return false;
    }
    Type ret = TY_VOID;
    if (ret_ty_expr) {
        if (!ct_resolve_return_type(st, mod_id, ret_ty_expr, &ret)) return false;
    }
    *out_params = pt;
    *out_ret = ret;
    return true;
}

bool monomorphize(CompileState *st, uint32_t template_id, const GenericArg *args, uint32_t arg_count, Span call_span, Signature *out) {
    uint32_t expected = st->generics.data[template_id].param_count;
    if (arg_count != expected) {
        Str gname = intern_get(&st->intern, st->generics.data[template_id].name);
        diag_set(st->diag, "ARITY_MISMATCH", call_span,
                 "generic function `%.*s` expects %u generic argument(s), found %u",
                 (int)gname.len, gname.ptr, expected, arg_count);
        return false;
    }
    if (mono_cache_get(st, template_id, args, arg_count, out)) return true;

    SourceRef src_ref = st->generics.data[template_id].src;
    ModuleId mod_id = src_ref.module_id;
    Sym gname_sym = st->generics.data[template_id].name;

    ArenaMark mark = arena_mark(&st->scratch);
    DeclList decls = {0};
    if (!parse_source(&st->scratch, state_source_slice(st, src_ref), true, &decls, st->diag)) {
        arena_restore(&st->scratch, mark);
        return false;
    }
    const Decl *fn = &decls.items[0];
    uint32_t tp_cnt = fn->u.fn_decl.type_param_count;
    TypeParamBinding *tbinds = tp_cnt ? ARENA_ARR_RAW(&st->scratch, TypeParamBinding, tp_cnt) : NULL;
    uint32_t tbc = 0;
    state_push_comptime_frame(st);
    for (uint32_t i = 0; i < tp_cnt; i++) {
        Sym psym = intern_str(&st->intern, fn->u.fn_decl.type_params[i].name.text.ptr,
                              fn->u.fn_decl.type_params[i].name.text.len);
        if (args[i].is_const) {
            uint8_t le[8];
            uint64_t v = args[i].u.val;
            memcpy(le, &v, 8);
            state_add_comptime_binding(st, psym, TY_USIZE, le, 8);
        } else {
            tbinds[tbc++] = (TypeParamBinding){psym, args[i].u.ty};
        }
    }
    uint32_t bcnt = fn->u.fn_decl.bound_count;
    TypeParamBoundEntry *bnds = bcnt ? ARENA_ARR_RAW(&st->scratch, TypeParamBoundEntry, bcnt) : NULL;
    for (uint32_t i = 0; i < bcnt; i++) {
        bnds[i].param = intern_str(&st->intern, fn->u.fn_decl.bounds[i].param_name.ptr,
                                   fn->u.fn_decl.bounds[i].param_name.len);
        bnds[i].bounds = fn->u.fn_decl.bounds[i].bounds;
        bnds[i].bound_count = fn->u.fn_decl.bounds[i].bound_count;
    }

    Sym prev_ns = st->types.cur_ns;
    st->types.cur_ns = st->modules.data[mod_id].namespace_sym;
    types_push_params(&st->types, tbinds, tbc, bnds, bcnt);

    Type *ptypes = NULL;
    Type ret_ty = TY_VOID;
    bool ok = resolve_signature(st, mod_id, fn->u.fn_decl.params, fn->u.fn_decl.param_count,
                                fn->u.fn_decl.return_type, &ptypes, &ret_ty);
    Signature sig = {0};
    if (ok) {
        FnId index = st->functions.len;
        VEC_PUSH(&st->functions, make_placeholder_fn());
        sig = (Signature){index, ptypes, fn->u.fn_decl.param_count, ret_ty};
        mono_cache_put(st, template_id, args, arg_count, sig);
        Str gn = intern_get(&st->intern, gname_sym);
        MirFunction mf;
        ok = lower_function(st, mod_id, fn->u.fn_decl.params, ptypes, fn->u.fn_decl.param_count,
                            ret_ty, fn->u.fn_decl.body, fn->u.fn_decl.body_count, false, gn.ptr, &mf);
        if (ok) st->functions.data[index] = mf;
    }

    state_pop_comptime_frame(st);
    types_pop_params(&st->types);
    st->types.cur_ns = prev_ns;
    arena_restore(&st->scratch, mark);
    if (ok) *out = sig;
    return ok;
}

/* Path helpers */
static bool path_starts_with_dir(const char *path, const char *dir) {
    size_t dlen = strlen(dir);
    if (dlen == 0) return false;
    if (strncmp(path, dir, dlen) != 0) return false;
    if (dir[dlen - 1] == '/') return true;
    return path[dlen] == '\0' || path[dlen] == '/';
}

static bool strip_prefix_dir(const char *path, const char *dir, char *out, size_t cap) {
    if (!path_starts_with_dir(path, dir)) return false;
    size_t dlen = strlen(dir);
    const char *rest = path + dlen;
    if (*rest == '/') rest++;
    size_t rlen = strlen(rest);
    if (rlen + 1 > cap) return false;
    memcpy(out, rest, rlen + 1);
    return true;
}

static void strip_tin_ext(char *s) {
    size_t len = strlen(s);
    size_t slen = strlen(NAME_SOURCE_SUFFIX);
    if (len > slen && strcmp(s + len - slen, NAME_SOURCE_SUFFIX) == 0) s[len - slen] = '\0';
}

static bool is_std_rel_path(const char *rel) {
    size_t rlen = strlen(NAME_STD_ROOT);
    if (strncmp(rel, NAME_STD_ROOT, rlen) != 0) return false;
    return rel[rlen] == '/' || strcmp(rel + rlen, NAME_SOURCE_SUFFIX) == 0;
}

static void parent_dir(const char *path, char *out, size_t cap) {
    const char *sl = strrchr(path, '/');
    if (!sl) {
        snprintf(out, cap, ".");
        return;
    }
    size_t n = (sl == path) ? 1 : (size_t)(sl - path);
    if (n + 1 > cap) n = cap - 1;
    memcpy(out, path, n);
    out[n] = '\0';
}

static bool normalize_import(Text path, char *out_rel, size_t cap, bool *out_lib_only, Diag *diag) {
    Str sp = path.text;
    bool lib_only = false;
    if (str_starts_with(sp, NAME_LIB_PREFIX)) {
        size_t plen = strlen(NAME_LIB_PREFIX);
        sp.ptr += plen;
        sp.len -= (uint32_t)plen;
        lib_only = true;
    }
    if (sp.len > 0 && sp.ptr[0] == '/') {
        diag_set(diag, "UNKNOWN_MODULE", path.span, "unknown module `%.*s`", (int)path.text.len, path.text.ptr);
        return false;
    }
    size_t pos = 0;
    uint32_t i = 0;
    while (i < sp.len) {
        uint32_t start = i;
        while (i < sp.len && sp.ptr[i] != '/') i++;
        uint32_t slen = i - start;
        if (i < sp.len) i++;
        if (slen == 0 || (slen == 1 && sp.ptr[start] == '.')) continue;
        if (slen == 2 && sp.ptr[start] == '.' && sp.ptr[start + 1] == '.') {
            diag_set(diag, "UNKNOWN_MODULE", path.span, "unknown module `%.*s`", (int)path.text.len, path.text.ptr);
            return false;
        }
        if (pos > 0 && pos + 1 < cap) out_rel[pos++] = '/';
        if (pos + slen >= cap) return false;
        memcpy(out_rel + pos, sp.ptr + start, slen);
        pos += slen;
    }
    if (pos == 0) {
        diag_set(diag, "UNKNOWN_MODULE", path.span, "unknown module `%.*s`", (int)path.text.len, path.text.ptr);
        return false;
    }
    out_rel[pos] = '\0';
    size_t suflen = strlen(NAME_SOURCE_SUFFIX);
    if (pos < suflen || strcmp(out_rel + pos - suflen, NAME_SOURCE_SUFFIX) != 0) {
        if (pos + suflen >= cap) return false;
        memcpy(out_rel + pos, NAME_SOURCE_SUFFIX, suflen + 1u);
    }
    *out_lib_only = lib_only;
    return true;
}

static bool resolve_module_path(const CompileState *st, Text path, const char *base_dir, char *out_canon, size_t cap) {
    char rel[PATH_MAX];
    bool explicit_lib = false;
    if (!normalize_import(path, rel, sizeof(rel), &explicit_lib, st->diag)) return false;
    bool standard = is_std_rel_path(rel);
    bool installed = (base_dir && st->library_root[0] && path_starts_with_dir(base_dir, st->library_root));
    char candidate[PATH_MAX], found[PATH_MAX];
    if (!standard && !installed && !explicit_lib) {
        int n = snprintf(candidate, sizeof(candidate), "%s/%s", st->program_root, rel);
        if (n > 0 && (size_t)n < sizeof(candidate) &&
            os_realpath(candidate, found, sizeof(found)) &&
            path_starts_with_dir(found, st->program_root) &&
            !(st->library_root[0] && path_starts_with_dir(found, st->library_root)) &&
            !os_is_dir(found)) {
            snprintf(out_canon, cap, "%s", found);
            return true;
        }
    }
    if (st->library_root[0]) {
        int n = snprintf(candidate, sizeof(candidate), "%s/%s", st->library_root, rel);
        if (n > 0 && (size_t)n < sizeof(candidate) && os_realpath(candidate, found, sizeof(found))) {
            char sub[PATH_MAX];
            if (strip_prefix_dir(found, st->library_root, sub, sizeof(sub)) && !os_is_dir(found)) {
                bool sub_std = is_std_rel_path(sub);
                if (!standard || sub_std) {
                    snprintf(out_canon, cap, "%s", found);
                    return true;
                }
            }
        }
    }
    diag_set(st->diag, "UNKNOWN_MODULE", path.span, "unknown module `%.*s`", (int)path.text.len, path.text.ptr);
    return false;
}

static bool compile_module(
    CompileState *st, Str source, const char *base_dir,
    const char *logical_path, const char *relative_path, bool is_root,
    ModuleId *out_mod, bool *out_has_entry, FnId *out_entry
);

static bool load_sibling_module(CompileState *st, Text path, const char *canonical, ModuleId *out_mod) {
    Sym csym = intern_cstr(&st->intern, canonical);
    uint32_t existing = 0;
    if (u64map_get(&st->loaded_by_path, csym, &existing)) {
        *out_mod = existing;
        return true;
    }
    if (u64map_get(&st->loading, csym, &existing)) {
        diag_set(st->diag, "IMPORT_CYCLE", path.span, "cyclic import `%.*s`", (int)path.text.len, path.text.ptr);
        return false;
    }
    Str src = {0};
    char err[128];
    if (!os_read_file(&st->meta, canonical, &src, err, sizeof(err))) {
        diag_set(st->diag, "UNKNOWN_MODULE", path.span, "could not read module `%.*s`", (int)path.text.len, path.text.ptr);
        return false;
    }
    if (!os_valid_utf8((const uint8_t *)src.ptr, src.len, NULL, NULL)) {
        diag_set(st->diag, "LEX_INVALID_UTF8", path.span, "module `%.*s` must be valid UTF-8", (int)path.text.len, path.text.ptr);
        return false;
    }
    u64map_put(&st->loading, csym, 1);

    char inst_rel[PATH_MAX], prog_rel[PATH_MAX], pdir[PATH_MAX];
    const char *logical = NULL;
    const char *relative = "";
    if (st->library_root[0] && strip_prefix_dir(canonical, st->library_root, inst_rel, sizeof(inst_rel))) {
        strip_tin_ext(inst_rel);
        logical = inst_rel;
        relative = inst_rel;
    } else if (strip_prefix_dir(canonical, st->program_root, prog_rel, sizeof(prog_rel))) {
        strip_tin_ext(prog_rel);
        relative = prog_rel;
    } else {
        snprintf(prog_rel, sizeof(prog_rel), "%s", canonical);
        strip_tin_ext(prog_rel);
        relative = prog_rel;
    }
    parent_dir(canonical, pdir, sizeof(pdir));
    ModuleId mid = 0;
    bool ok = compile_module(st, src, pdir, logical, relative, false, &mid, NULL, NULL);
    u64map_del(&st->loading, csym);
    if (!ok) return false;
    u64map_put(&st->loaded_by_path, csym, mid);
    *out_mod = mid;
    return true;
}

static bool known_types_ok(CompileState *st, bool on_demand, bool ok) {
    if (ok) return true;
    if (on_demand && st->diag->active && st->diag->code && strcmp(st->diag->code, "UNKNOWN_TYPE") == 0) {
        st->diag->active = false;
        return true;
    }
    return false;
}

static bool compile_module(
    CompileState *st, Str source, const char *base_dir,
    const char *logical_path, const char *relative_path, bool is_root,
    ModuleId *out_mod, bool *out_has_entry, FnId *out_entry
) {
    bool in_library = (logical_path != NULL);
    bool on_demand = !is_root;

    ArenaMark mark = arena_mark(&st->scratch);
    DeclList decls = {0};
    if (!parse_source(&st->scratch, source, !on_demand, &decls, st->diag)) {
        arena_restore(&st->scratch, mark);
        return false;
    }

    if (is_root && decls.count > 0 && decls.items[0].kind == DECL_NAMESPACE) {
        Str ns_txt = decls.items[0].u.ns_name.text;
        st->program_namespace.ptr = arena_strdup(&st->meta, ns_txt.ptr, ns_txt.len);
        st->program_namespace.len = ns_txt.len;
    }

    Sym ns_sym;
    if (in_library) {
        ns_sym = types_module_name(&st->types, str_from_cstr(relative_path));
    } else {
        Buf nb;
        buf_init(&nb, 64);
        Buf tmp;
        buf_init(&tmp, 32);
        Str pkey = types_path_key_buf(st->program_namespace, &tmp);
        Sym mname = types_module_name(&st->types, str_from_cstr(relative_path));
        Str ms = intern_get(&st->intern, mname);
        buf_push_bytes(&nb, pkey.ptr, pkey.len);
        buf_push_byte(&nb, '.');
        buf_push_bytes(&nb, ms.ptr, ms.len);
        ns_sym = intern_str(&st->intern, (const char *)nb.data, (uint32_t)nb.len);
        buf_free(&tmp);
        buf_free(&nb);
    }

    Sym prev_ns = st->types.cur_ns;
    st->types.cur_ns = ns_sym;
    ModuleId mod_id = st->modules.len;
    seed_log("parsed module %u (%u bytes, %u declarations)", mod_id, source.len, decls.count);

    ModuleEnv env;
    memset(&env, 0, sizeof(env));
    env.source = source;
    env.namespace_sym = ns_sym;
    if (logical_path) {
        size_t ll = strlen(logical_path);
        env.library_path.ptr = arena_strdup(&st->meta, logical_path, ll);
        env.library_path.len = (uint32_t)ll;
    }
    for (uint32_t i = 0; i < decls.count; i++) {
        if (decls.items[i].kind == DECL_TRAIT && str_eq_cstr(decls.items[i].u.trait_name.text, NAME_DROP_TRAIT)) {
            env.local_drop_trait = true;
            break;
        }
    }
    u64map_init(&env.sig_map, 16);
    u64map_init(&env.gen_map, 8);
    u64map_init(&env.const_map, 8);
    u64map_init(&env.private_fns, 16);
    VEC_PUSH(&st->modules, env);
    u64map_put(&st->ns_to_module, ns_sym, mod_id);

    /* Register declarations */
    SLIST_DECL(uint32_t, struct_ids, 32);
    SLIST_DECL(uint32_t, enum_ids, 32);
    SLIST_DECL(Sym, const_names, 32);
    typedef struct { Sym name; FnId idx; } FnItem;
    SLIST_DECL(FnItem, fn_items, 64);

    bool ok = true;
    for (uint32_t i = 0; i < decls.count && ok; i++) {
        const Decl *d = &decls.items[i];
        switch (d->kind) {
            case DECL_IMPORT: {
                char canon[PATH_MAX];
                if (!resolve_module_path(st, d->u.import_decl.path, base_dir, canon, sizeof(canon))) {
                    ok = false; break;
                }
                ModuleId child = 0;
                if (!load_sibling_module(st, d->u.import_decl.path, canon, &child)) {
                    ok = false; break;
                }
                Sym asym = intern_str(&st->intern, d->u.import_decl.alias.text.ptr, d->u.import_decl.alias.text.len);
                mod_add_alias(&st->modules.data[mod_id], asym, child);
                types_register_import(&st->types, ns_sym, asym, st->modules.data[child].namespace_sym);
                break;
            }
            case DECL_ENUM: {
                Sym name = intern_str(&st->intern, d->u.enum_decl.name.text.ptr, d->u.enum_decl.name.text.len);
                SourceRef sr = {mod_id, d->span.start, d->span.end};
                if (d->u.enum_decl.type_param_count == 0) {
                    Type ety = types_new_enum_shell(&st->types, name);
                    types_register_name(&st->types, name, ety);
                    uint32_t eid = type_payload(&st->types, ety);
                    state_set_pending_enum(st, eid, mod_id, sr);
                    SLIST_PUSH(enum_ids, eid);
                } else {
                    bool flags[16];
                    uint32_t n = d->u.enum_decl.type_param_count;
                    bool *fp = n <= 16 ? flags : (bool *)xmalloc(n * sizeof(bool));
                    for (uint32_t k = 0; k < n; k++) fp[k] = d->u.enum_decl.type_params[k].is_const;
                    types_add_template(&st->types, name, fp, n, sr);
                    if (fp != flags) free(fp);
                }
                break;
            }
            case DECL_STRUCT: {
                Sym name = intern_str(&st->intern, d->u.struct_decl.name.text.ptr, d->u.struct_decl.name.text.len);
                SourceRef sr = {mod_id, d->span.start, d->span.end};
                if (d->u.struct_decl.type_param_count == 0) {
                    Type sty = types_add_struct(&st->types, name);
                    uint32_t sid = type_payload(&st->types, sty);
                    state_set_pending_struct(st, sid, mod_id, sr);
                    SLIST_PUSH(struct_ids, sid);
                } else {
                    bool flags[16];
                    uint32_t n = d->u.struct_decl.type_param_count;
                    bool *fp = n <= 16 ? flags : (bool *)xmalloc(n * sizeof(bool));
                    for (uint32_t k = 0; k < n; k++) fp[k] = d->u.struct_decl.type_params[k].is_const;
                    types_add_template(&st->types, name, fp, n, sr);
                    if (fp != flags) free(fp);
                }
                break;
            }
            case DECL_ERROR: {
                Sym name = intern_str(&st->intern, d->u.error_decl.name.text.ptr, d->u.error_decl.name.text.len);
                uint32_t vc = d->u.error_decl.variant_count;
                Sym sv[16];
                Sym *vp = vc <= 16 ? sv : (Sym *)xmalloc(vc * sizeof(Sym));
                for (uint32_t k = 0; k < vc; k++) {
                    vp[k] = intern_str(&st->intern, d->u.error_decl.variants[k].text.ptr,
                                       d->u.error_decl.variants[k].text.len);
                }
                types_add_error(&st->types, name, vp, vc);
                if (vp != sv) free(vp);
                break;
            }
            case DECL_ALIAS:
                types_register_alias(&st->types, d->u.alias.dest.text, d->u.alias.target.text);
                break;
            case DECL_CONST: {
                Sym name = intern_str(&st->intern, d->u.const_decl.name.text.ptr, d->u.const_decl.name.text.len);
                SourceRef sr = {mod_id, d->span.start, d->span.end};
                mod_add_const(&st->modules.data[mod_id], name, sr);
                SLIST_PUSH(const_names, name);
                break;
            }
            case DECL_IMPL: {
                ImplDef imp;
                memset(&imp, 0, sizeof(imp));
                imp.module_id = mod_id;
                imp.trait_name.ptr = arena_strdup(&st->meta, d->u.impl_decl.trait_name.text.ptr,
                                                  d->u.impl_decl.trait_name.text.len);
                imp.trait_name.len = d->u.impl_decl.trait_name.text.len;
                imp.type_param_count = d->u.impl_decl.type_param_count;
                if (imp.type_param_count) {
                    imp.type_params = ARENA_ARR_RAW(&st->meta, Sym, imp.type_param_count);
                    for (uint32_t k = 0; k < imp.type_param_count; k++) {
                        imp.type_params[k] = intern_str(&st->intern, d->u.impl_decl.type_params[k].name.text.ptr,
                                                        d->u.impl_decl.type_params[k].name.text.len);
                    }
                }
                imp.bound_count = d->u.impl_decl.bound_count;
                if (imp.bound_count) {
                    imp.bounds = ARENA_ARR_RAW(&st->meta, TypeParamBoundEntry, imp.bound_count);
                    for (uint32_t k = 0; k < imp.bound_count; k++) {
                        const TypeParamBound *src_b = &d->u.impl_decl.bounds[k];
                        imp.bounds[k].param = intern_str(&st->intern, src_b->param_name.ptr, src_b->param_name.len);
                        imp.bounds[k].bound_count = src_b->bound_count;
                        imp.bounds[k].bounds = ARENA_ARR_RAW(&st->meta, Str, src_b->bound_count);
                        for (uint32_t b = 0; b < src_b->bound_count; b++) {
                            imp.bounds[k].bounds[b].ptr = arena_strdup(&st->meta, src_b->bounds[b].ptr, src_b->bounds[b].len);
                            imp.bounds[k].bounds[b].len = src_b->bounds[b].len;
                        }
                    }
                }
                imp.target = type_pattern_from_expr(&st->meta, d->u.impl_decl.target_type);
                imp.method_count = d->u.impl_decl.method_count;
                if (imp.method_count) {
                    imp.methods = ARENA_ARR_RAW(&st->meta, ImplMethodRef, imp.method_count);
                    for (uint32_t k = 0; k < imp.method_count; k++) {
                        imp.methods[k].name = intern_str(&st->intern, d->u.impl_decl.methods[k].name.text.ptr,
                                                         d->u.impl_decl.methods[k].name.text.len);
                        imp.methods[k].src = (SourceRef){mod_id, d->u.impl_decl.methods[k].span.start,
                                                         d->u.impl_decl.methods[k].span.end};
                    }
                }
                traits_register_impl(st, imp);
                break;
            }
            case DECL_FUNCTION:
                if (d->u.fn_decl.type_param_count > 0) {
                    Sym name = intern_str(&st->intern, d->u.fn_decl.name.text.ptr, d->u.fn_decl.name.text.len);
                    uint32_t n = d->u.fn_decl.type_param_count;
                    bool *flags = ARENA_ARR_RAW(&st->meta, bool, n);
                    for (uint32_t k = 0; k < n; k++) flags[k] = d->u.fn_decl.type_params[k].is_const;
                    uint32_t tid = st->generics.len;
                    GenericTemplate gt = {name, flags, n, {mod_id, d->span.start, d->span.end}};
                    VEC_PUSH(&st->generics, gt);
                    mod_add_gen(&st->modules.data[mod_id], name, tid, d->u.fn_decl.is_pub);
                }
                break;
            case DECL_TRAIT:
            case DECL_NAMESPACE:
                break;
        }
    }

    /* Collect non-generic function signatures */
    for (uint32_t i = 0; i < decls.count && ok; i++) {
        const Decl *d = &decls.items[i];
        if (d->kind != DECL_FUNCTION || d->u.fn_decl.type_param_count > 0) continue;
        Type *ptypes = NULL;
        Type ret_ty = TY_VOID;
        bool sig_ok = resolve_signature(st, mod_id, d->u.fn_decl.params, d->u.fn_decl.param_count,
                                        d->u.fn_decl.return_type, &ptypes, &ret_ty);
        if (!sig_ok) {
            if (known_types_ok(st, on_demand, false)) continue;
            ok = false; break;
        }
        FnId index = st->functions.len;
        VEC_PUSH(&st->functions, make_placeholder_fn());
        Sym name = intern_str(&st->intern, d->u.fn_decl.name.text.ptr, d->u.fn_decl.name.text.len);
        state_set_pending_fn(st, index, (PendingFunction){mod_id, name, {mod_id, d->span.start, d->span.end}});
        Signature sig = {index, ptypes, d->u.fn_decl.param_count, ret_ty};
        mod_add_sig(&st->modules.data[mod_id], name, sig, d->u.fn_decl.is_pub);
        FnItem fi = {name, index};
        SLIST_PUSH(fn_items, fi);
    }

    /* Release this module's AST before resolving bodies/consts (pending refs point into immutable module source) */
    arena_restore(&st->scratch, mark);

    for (uint32_t i = 0; i < enum_ids_len && ok; i++) {
        ok = known_types_ok(st, on_demand, ct_ensure_enum_resolved(st, enum_ids_buf[i]));
    }
    for (uint32_t i = 0; i < struct_ids_len && ok; i++) {
        ok = known_types_ok(st, on_demand, ct_ensure_struct_laid_out(st, struct_ids_buf[i]));
    }
    for (uint32_t i = 0; i < const_names_len && ok; i++) {
        bool found = false;
        ok = known_types_ok(st, on_demand, ct_resolve_const(st, mod_id, const_names_buf[i], &found, NULL, NULL, NULL));
    }

    Sym main_sym = intern_cstr(&st->intern, NAME_ENTRY);
    bool has_entry = false;
    FnId entry = 0;
    for (uint32_t i = 0; i < fn_items_len && ok; i++) {
        if (!on_demand) {
            if (!ct_ensure_function_lowered(st, fn_items_buf[i].idx)) { ok = false; break; }
        }
        if (is_root && fn_items_buf[i].name == main_sym) {
            has_entry = true;
            entry = fn_items_buf[i].idx;
        }
    }

    SLIST_FREE(struct_ids);
    SLIST_FREE(enum_ids);
    SLIST_FREE(const_names);
    SLIST_FREE(fn_items);

    seed_log("lowered module %u (%u functions so far)", mod_id, st->functions.len);
    st->types.cur_ns = prev_ns;
    if (!ok) return false;
    if (out_mod) *out_mod = mod_id;
    if (out_has_entry) *out_has_entry = has_entry;
    if (out_entry) *out_entry = entry;
    return true;
}

static char g_library_root_override[PATH_MAX];

void check_set_library_root(const char *path) {
    if (!path || !path[0]) {
        g_library_root_override[0] = '\0';
        return;
    }
    if (!os_realpath(path, g_library_root_override, sizeof(g_library_root_override))) {
        snprintf(g_library_root_override, sizeof(g_library_root_override), "%s", path);
    }
}

static void find_library_root(char *out, size_t cap) {
    out[0] = '\0';
    if (g_library_root_override[0]) {
        snprintf(out, cap, "%s", g_library_root_override);
        return;
    }
    char exe[PATH_MAX], canon[PATH_MAX];
    if (!os_exe_path(exe, sizeof(exe))) return;
    if (!os_realpath(exe, canon, sizeof(canon))) snprintf(canon, sizeof(canon), "%s", exe);
    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", canon);
    for (;;) {
        char probe[PATH_MAX], libdir[PATH_MAX];
        int nl = snprintf(libdir, sizeof(libdir), "%s/%s", cur, NAME_LIB_DIRECTORY);
        if (nl > 0 && (size_t)nl < sizeof(libdir)) {
            int np = snprintf(probe, sizeof(probe), "%s/%s", libdir, NAME_RUNTIME_SOURCE);
            if (np > 0 && (size_t)np < sizeof(probe) && os_file_exists(probe) && !os_is_dir(probe)) {
                if (!os_realpath(libdir, out, cap)) snprintf(out, cap, "%s", libdir);
                return;
            }
        }
        char *sl = strrchr(cur, '/');
        if (!sl || sl == cur) break;
        *sl = '\0';
    }
}

static void state_free_compile_only(CompileState *st) {
    for (uint32_t i = 0; i < st->modules.len; i++) {
        ModuleEnv *m = &st->modules.data[i];
        free(m->module_aliases);
        free(m->sigs);
        u64map_free(&m->sig_map);
        free(m->generics);
        u64map_free(&m->gen_map);
        free(m->consts);
        u64map_free(&m->const_map);
        u64map_free(&m->private_fns);
    }
    VEC_FREE(&st->modules);
    u64map_free(&st->ns_to_module);
    VEC_FREE(&st->generics);
    VEC_FREE(&st->mono_cache);
    free(st->mono_slots);
    VEC_FREE(&st->impls);
    for (uint32_t i = 0; i < st->impl_cands.len; i++) free(st->impl_cands.data[i].impl_ids);
    VEC_FREE(&st->impl_cands);
    u64map_free(&st->method_to_cands);
    VEC_FREE(&st->impl_mono_cache);
    free(st->impl_mono_slots);
    VEC_FREE(&st->drops);
    free(st->pending_fns);
    free(st->pending_fn_active);
    VEC_FREE(&st->referenced);
    free(st->pending_structs);
    free(st->pending_enums);
    while (st->comptime_env.len > 0) state_pop_comptime_frame(st);
    VEC_FREE(&st->comptime_env);
    u64map_free(&st->loaded_by_path);
    u64map_free(&st->loading);
    types_free(&st->types);
    intern_free(&st->intern);
    arena_free(&st->scratch);
    arena_free(&st->meta);
}

bool check_compile(Str source, const char *base_dir, const char *entry_path, Program *out_prog, Diag *diag) {
    CompileState st;
    memset(&st, 0, sizeof(st));
    st.diag = diag;
    arena_init(&st.meta, 1 << 18);    /* 256 KiB chunks */
    arena_init(&st.prog, 1 << 18);    /* 256 KiB chunks */
    arena_init(&st.scratch, 1 << 16); /* 64 KiB chunks */
    intern_init(&st.intern, &st.meta);
    types_init(&st.types, &st.meta, &st.intern);
    buf_init(&st.rodata, 4096);
    VEC_INIT(&st.functions);
    VEC_INIT(&st.modules);
    u64map_init(&st.ns_to_module, 128);
    VEC_INIT(&st.generics);
    VEC_INIT(&st.mono_cache);
    VEC_INIT(&st.impls);
    VEC_INIT(&st.impl_cands);
    u64map_init(&st.method_to_cands, 64);
    VEC_INIT(&st.impl_mono_cache);
    VEC_INIT(&st.drops);
    VEC_INIT(&st.referenced);
    VEC_INIT(&st.comptime_env);
    u64map_init(&st.loaded_by_path, 128);
    u64map_init(&st.loading, 32);

    const char *bdir = (base_dir && base_dir[0]) ? base_dir : ".";
    if (!os_realpath(bdir, st.program_root, sizeof(st.program_root))) {
        snprintf(st.program_root, sizeof(st.program_root), ".");
    }
    find_library_root(st.library_root, sizeof(st.library_root));
    st.program_namespace = str_from_cstr(NAME_USER_ROOT);

    /* Copy root source into meta arena so SourceRefs into module 0 stay valid */
    Str root_src;
    root_src.ptr = arena_strdup(&st.meta, source.ptr, source.len);
    root_src.len = source.len;

    char rel[PATH_MAX];
    const char *relative = NAME_ENTRY_STEM;
    if (entry_path && entry_path[0]) {
        Sym esym = intern_cstr(&st.intern, entry_path);
        u64map_put(&st.loading, esym, 1);
        if (strip_prefix_dir(entry_path, st.program_root, rel, sizeof(rel))) {
            strip_tin_ext(rel);
            relative = rel;
        }
    }

    seed_log("compile start");
    bool has_entry = false;
    FnId entry = 0;
    bool ok = compile_module(&st, root_src, base_dir, NULL, relative, true, NULL, &has_entry, &entry);
    while (ok && st.referenced.len > 0) {
        FnId fn = st.referenced.data[--st.referenced.len];
        ok = ct_ensure_function_lowered(&st, fn);
    }
    if (ok && !has_entry) {
        diag_set(diag, "MISSING_MAIN", (Span){source.len, source.len}, "expected an entry function named `main`");
        ok = false;
    }

    if (!ok) {
        state_free_compile_only(&st);
        arena_free(&st.prog);
        buf_free(&st.rodata);
        free(st.functions.data);
        return false;
    }

    seed_log("compile done: %u functions", st.functions.len);
    /* Transfer prog ownership; release all compilation-only state before emission/eval */
    out_prog->arena = st.prog;
    out_prog->rodata = st.rodata;
    out_prog->functions = st.functions.data;
    out_prog->fn_count = st.functions.len;
    out_prog->entry = entry;

    state_free_compile_only(&st);
    return true;
}
