#include "layout.h"

static Type add_type_info(TypeTable *tt, TypeInfo info) {
    Type id = tt->infos.len;
    VEC_PUSH(&tt->infos, info);
    return id;
}

void types_init(TypeTable *tt, Arena *meta, Intern *intern) {
    memset(tt, 0, sizeof(*tt));
    tt->meta = meta;
    tt->intern = intern;

    VEC_INIT(&tt->infos);
    VEC_INIT(&tt->enums);
    VEC_INIT(&tt->structs);
    VEC_INIT(&tt->errors);
    VEC_INIT(&tt->fun_types);
    VEC_INIT(&tt->arrays);
    VEC_INIT(&tt->results);
    VEC_INIT(&tt->templates);
    VEC_INIT(&tt->aliases);
    VEC_INIT(&tt->instances);
    VEC_INIT(&tt->param_stack);

    u64map_init(&tt->imports, 64);
    u64map_init(&tt->aliases_map, 32);
    u64map_init(&tt->by_name_scoped, 512);
    u64map_init(&tt->by_name_bare, 512);
    u64map_init(&tt->library_bare, 256);
    u64map_init(&tt->tmpl_scoped, 64);
    u64map_init(&tt->tmpl_bare, 64);
    u64map_init(&tt->instance_origin, 128);
    u64map_init(&tt->unary_intern, 512);
    u64map_init(&tt->result_intern, 256);
    u64map_init(&tt->array_intern, 64);
    u64map_init(&tt->any_tags, 32);

    /* Index 0 = TYPE_NONE */
    TypeInfo none_info = {TK_NONE, 0, 0, 0, 1, 0, 1};
    VEC_PUSH(&tt->infos, none_info);

    /* Fixed primitive IDs TY_U8..TY_VOID */
    TypeInfo prims[] = {
        {TK_U8,    TF_COMPLETE | TF_TARGET_CACHED, 0, 1, 1, 1, 1}, /* TY_U8 = 1 */
        {TK_U16,   TF_COMPLETE | TF_TARGET_CACHED, 0, 2, 2, 2, 2}, /* TY_U16 = 2 */
        {TK_U32,   TF_COMPLETE | TF_TARGET_CACHED, 0, 4, 4, 4, 4}, /* TY_U32 = 3 */
        {TK_USIZE, TF_COMPLETE | TF_TARGET_CACHED, 0, 8, 8, 8, 8}, /* TY_USIZE = 4 */
        {TK_BOOL,  TF_COMPLETE | TF_TARGET_CACHED, 0, 1, 1, 1, 1}, /* TY_BOOL = 5 */
        {TK_ANY,   TF_COMPLETE | TF_TARGET_CACHED, 0, ANY_WIDTH, 8, 16, 8}, /* TY_ANY = 6 */
        {TK_VOID,  TF_COMPLETE | TF_TARGET_CACHED, 0, 0, 1, 0, 1}, /* TY_VOID = 7 */
    };
    for (size_t i = 0; i < sizeof(prims) / sizeof(prims[0]); i++) {
        VEC_PUSH(&tt->infos, prims[i]);
    }

    /* Built-in errors: TY_ALLOC_ERR = 8 (err id 0), TY_IO_ERR = 9 (err id 1) */
    for (size_t i = 0; i < SEED_ERRORS_LEN; i++) {
        Sym ename = intern_cstr(intern, SEED_ERRORS[i].name);
        Sym *v = ARENA_ARR_RAW(meta, Sym, 1);
        v[0] = intern_cstr(intern, SEED_ERRORS[i].variant);
        ErrorDef ed = {ename, v, 1};
        uint32_t eid = tt->errors.len;
        VEC_PUSH(&tt->errors, ed);
        TypeInfo ei = {TK_ERROR, TF_COMPLETE | TF_TARGET_CACHED, eid, 2, 2, 2, 2};
        Type ty = add_type_info(tt, ei);
        u64map_put(&tt->by_name_bare, ename, ty);
    }

    /* TY_SLICE_U8 = 10: &Slice[u8] */
    TypeInfo sl0 = {TK_SLICE, TF_COMPLETE | TF_TARGET_CACHED, TY_U8, SLICE_WIDTH, 8, 24, 8};
    Type sl_ty = add_type_info(tt, sl0);
    u64map_put(&tt->unary_intern, pair_key(TK_SLICE, TY_U8), sl_ty);
}

void types_free(TypeTable *tt) {
    VEC_FREE(&tt->infos);
    VEC_FREE(&tt->enums);
    VEC_FREE(&tt->structs);
    VEC_FREE(&tt->errors);
    VEC_FREE(&tt->fun_types);
    VEC_FREE(&tt->arrays);
    VEC_FREE(&tt->results);
    VEC_FREE(&tt->templates);
    VEC_FREE(&tt->aliases);
    VEC_FREE(&tt->instances);
    VEC_FREE(&tt->param_stack);
    u64map_free(&tt->imports);
    u64map_free(&tt->aliases_map);
    u64map_free(&tt->by_name_scoped);
    u64map_free(&tt->by_name_bare);
    u64map_free(&tt->library_bare);
    u64map_free(&tt->tmpl_scoped);
    u64map_free(&tt->tmpl_bare);
    u64map_free(&tt->instance_origin);
    u64map_free(&tt->unary_intern);
    u64map_free(&tt->result_intern);
    u64map_free(&tt->array_intern);
    u64map_free(&tt->any_tags);
    free(tt->instance_slots);
    free(tt->fun_slots);
    free(tt->tuple_types);
    free(tt->tuple_slots);
}

Sym types_module_name(TypeTable *tt, Str relative) {
    char stack_buf[256];
    char *dst = relative.len <= sizeof(stack_buf) ? stack_buf : (char *)xmalloc(relative.len);
    for (uint32_t i = 0; i < relative.len; i++) {
        char c = relative.ptr[i];
        if (c == '/') dst[i] = '.';
        else if (c == '.') dst[i] = SEGMENT_DOT;
        else dst[i] = c;
    }
    Sym s = intern_str(tt->intern, dst, relative.len);
    if (dst != stack_buf) free(dst);
    return s;
}

Str types_path_key_buf(Str path, Buf *tmp) {
    buf_clear(tmp);
    bool quoted = false;
    for (uint32_t i = 0; i < path.len; i++) {
        uint8_t c = (uint8_t)path.ptr[i];
        if (c == '`') {
            quoted = !quoted;
        } else if (c == '.' && quoted) {
            buf_push_byte(tmp, (uint8_t)SEGMENT_DOT);
        } else if (quoted || !(c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
            buf_push_byte(tmp, c);
        }
    }
    return (Str){(const char *)tmp->data, (uint32_t)tmp->len};
}

Sym types_path_key_sym(TypeTable *tt, Str path) {
    Buf tmp;
    buf_init(&tmp, path.len + 1);
    Str k = types_path_key_buf(path, &tmp);
    Sym s = intern_str(tt->intern, k.ptr, k.len);
    buf_free(&tmp);
    return s;
}

static bool ns_is_std(const TypeTable *tt, Sym ns) {
    if (!ns) return false;
    Str s = intern_get(tt->intern, ns);
    size_t rlen = strlen(NAME_STD_ROOT);
    if (s.len == rlen && memcmp(s.ptr, NAME_STD_ROOT, rlen) == 0) return true;
    return s.len > rlen + 1u && memcmp(s.ptr, NAME_STD_ROOT, rlen) == 0 && s.ptr[rlen] == '.';
}

void types_register_name(TypeTable *tt, Sym name, Type ty) {
    u64map_put(&tt->by_name_scoped, pair_key(tt->cur_ns, name), ty);
    bool lib = ns_is_std(tt, tt->cur_ns);
    bool replaces = !lib && u64map_del(&tt->library_bare, name);
    uint32_t existing = 0;
    if (replaces || !u64map_get(&tt->by_name_bare, name, &existing)) {
        u64map_put(&tt->by_name_bare, name, ty);
        if (lib) u64map_put(&tt->library_bare, name, 1);
    }
}

static Str strip_leading_dots(Str s) {
    while (s.len > 0 && s.ptr[0] == '.') {
        s.ptr++;
        s.len--;
    }
    return s;
}

static bool rsplit_once_dot(Str s, Str *left, Str *right) {
    for (uint32_t i = s.len; i > 0; i--) {
        if (s.ptr[i - 1] == '.') {
            left->ptr = s.ptr;
            left->len = i - 1;
            right->ptr = s.ptr + i;
            right->len = s.len - i;
            return true;
        }
    }
    return false;
}

void types_register_alias(TypeTable *tt, Str dest_spelling, Str target_spelling) {
    Buf tmp;
    buf_init(&tmp, dest_spelling.len + 1);
    Str k = strip_leading_dots(types_path_key_buf(dest_spelling, &tmp));
    Sym dest_sym = intern_str(tt->intern, k.ptr, k.len);
    buf_free(&tmp);
    AliasEntry entry;
    entry.owner_ns = tt->cur_ns;
    entry.target.ptr = arena_strdup(tt->meta, target_spelling.ptr, target_spelling.len);
    entry.target.len = target_spelling.len;
    uint32_t idx = tt->aliases.len;
    VEC_PUSH(&tt->aliases, entry);
    u64map_put(&tt->aliases_map, dest_sym, idx);
}

void types_register_import(TypeTable *tt, Sym scope_ns, Sym alias, Sym target_ns) {
    u64map_put(&tt->imports, pair_key(scope_ns, alias), target_ns);
}

static bool resolve_module_path(TypeTable *tt, Sym scope, Str path, uint32_t depth, Sym *out) {
    if (depth > tt->aliases.len) return false;
    Buf tmp;
    buf_init(&tmp, path.len + 1);
    Str key = types_path_key_buf(path, &tmp);
    bool leading_dot = (key.len > 0 && key.ptr[0] == '.');
    Str name = strip_leading_dots(key);
    Sym name_sym = intern_str(tt->intern, name.ptr, name.len);
    buf_free(&tmp);

    if (!leading_dot) {
        uint32_t mod_ns = 0;
        if (u64map_get(&tt->imports, pair_key(scope, name_sym), &mod_ns)) {
            *out = (Sym)mod_ns;
            return true;
        }
    }
    uint32_t aidx = 0;
    if (u64map_get(&tt->aliases_map, name_sym, &aidx)) {
        AliasEntry ae = tt->aliases.data[aidx];
        return resolve_module_path(tt, ae.owner_ns, ae.target, depth + 1, out);
    }
    *out = name_sym;
    return true;
}

bool types_function_path(TypeTable *tt, Str spelling, Sym *out_mod_ns, Sym *out_member, bool *out_aliased) {
    Sym scope = tt->cur_ns;
    Str path = spelling;
    Buf tmp;
    buf_init(&tmp, spelling.len + 16);
    for (uint32_t hops = 0; hops <= tt->aliases.len; hops++) {
        Str key = types_path_key_buf(path, &tmp);
        Str name = strip_leading_dots(key);
        Sym name_sym = intern_str(tt->intern, name.ptr, name.len);
        uint32_t aidx = 0;
        if (u64map_get(&tt->aliases_map, name_sym, &aidx)) {
            scope = tt->aliases.data[aidx].owner_ns;
            path = tt->aliases.data[aidx].target;
            continue;
        }
        Str mod_part, mem_part;
        if (rsplit_once_dot(key, &mod_part, &mem_part)) {
            Sym mem_sym = intern_str(tt->intern, mem_part.ptr, mem_part.len);
            Sym mod_ns = SYM_NONE;
            bool ok = resolve_module_path(tt, scope, mod_part, 0, &mod_ns);
            buf_free(&tmp);
            if (!ok) return false;
            *out_mod_ns = mod_ns;
            *out_member = mem_sym;
            *out_aliased = (hops != 0);
            return true;
        }
        buf_free(&tmp);
        *out_mod_ns = scope;
        *out_member = name_sym;
        *out_aliased = (hops != 0);
        return true;
    }
    buf_free(&tmp);
    return false;
}

Type types_primitive(TypeTable *tt, Str spelling) {
    Str path = spelling;
    Buf tmp;
    buf_init(&tmp, spelling.len + 16);
    for (uint32_t hops = 0; hops <= tt->aliases.len; hops++) {
        const PrimSpec *spec = tables_prim_str(tables_builtin_name(path));
        if (spec) {
            buf_free(&tmp);
            return spec->ty;
        }
        Str name = strip_leading_dots(types_path_key_buf(path, &tmp));
        Sym name_sym = intern_str(tt->intern, name.ptr, name.len);
        uint32_t aidx = 0;
        if (!u64map_get(&tt->aliases_map, name_sym, &aidx)) break;
        path = tt->aliases.data[aidx].target;
    }
    buf_free(&tmp);
    return TYPE_NONE;
}

static bool resolve_name_maps(
    TypeTable *tt,
    const U64Map *scoped_map,
    const U64Map *bare_map,
    Str spelling,
    uint32_t *out
) {
    Sym scope = tt->cur_ns;
    Str path = spelling;
    Buf tmp;
    buf_init(&tmp, spelling.len + 16);
    for (uint32_t hops = 0; hops <= tt->aliases.len; hops++) {
        Str norm = types_path_key_buf(path, &tmp);
        bool leading_dot = (norm.len > 0 && norm.ptr[0] == '.');
        Str name = strip_leading_dots(norm);
        Sym name_sym = intern_str(tt->intern, name.ptr, name.len);
        if (!leading_dot) {
            if (u64map_get(scoped_map, pair_key(scope, name_sym), out)) {
                buf_free(&tmp);
                return true;
            }
            Str prefix, member;
            if (rsplit_once_dot(norm, &prefix, &member)) {
                Sym member_sym = intern_str(tt->intern, member.ptr, member.len);
                Sym mod_ns = SYM_NONE;
                if (resolve_module_path(tt, scope, prefix, 0, &mod_ns) &&
                    u64map_get(scoped_map, pair_key(mod_ns, member_sym), out)) {
                    buf_free(&tmp);
                    return true;
                }
            }
        }
        uint32_t aidx = 0;
        if (u64map_get(&tt->aliases_map, name_sym, &aidx)) {
            scope = tt->aliases.data[aidx].owner_ns;
            path = tt->aliases.data[aidx].target;
            continue;
        }
        /* Try bare name, or full ns.member key if `name` has a dot */
        if (u64map_get(bare_map, name_sym, out)) {
            buf_free(&tmp);
            return true;
        }
        Str pfx, mem;
        if (rsplit_once_dot(name, &pfx, &mem)) {
            Sym ps = intern_str(tt->intern, pfx.ptr, pfx.len);
            Sym ms = intern_str(tt->intern, mem.ptr, mem.len);
            if (u64map_get(scoped_map, pair_key(ps, ms), out)) {
                buf_free(&tmp);
                return true;
            }
        }
        Str bname = tables_builtin_name(path);
        Sym bsym = intern_str(tt->intern, bname.ptr, bname.len);
        bool found = u64map_get(bare_map, bsym, out);
        buf_free(&tmp);
        return found;
    }
    buf_free(&tmp);
    return false;
}

Type types_named(TypeTable *tt, Str spelling) {
    uint32_t ty = 0;
    if (resolve_name_maps(tt, &tt->by_name_scoped, &tt->by_name_bare, spelling, &ty)) {
        return (Type)ty;
    }
    return TYPE_NONE;
}

bool types_resolve_template(TypeTable *tt, Str spelling, uint32_t *out_id) {
    return resolve_name_maps(tt, &tt->tmpl_scoped, &tt->tmpl_bare, spelling, out_id);
}

Type types_type_param(const TypeTable *tt, Sym name) {
    if (tt->param_stack.len == 0) return TYPE_NONE;
    const TypeParamFrame *f = &tt->param_stack.data[tt->param_stack.len - 1];
    for (uint32_t i = 0; i < f->binding_count; i++) {
        if (f->bindings[i].param == name) return f->bindings[i].ty;
    }
    return TYPE_NONE;
}

const TypeParamBoundEntry *types_type_param_bounds(const TypeTable *tt, Sym name) {
    if (tt->param_stack.len == 0) return NULL;
    const TypeParamFrame *f = &tt->param_stack.data[tt->param_stack.len - 1];
    for (uint32_t i = 0; i < f->bound_count; i++) {
        if (f->bounds[i].param == name) return &f->bounds[i];
    }
    return NULL;
}

void types_push_params(TypeTable *tt, TypeParamBinding *b, uint32_t bc, TypeParamBoundEntry *bnds, uint32_t bndc) {
    TypeParamFrame f = {b, bc, bnds, bndc};
    VEC_PUSH(&tt->param_stack, f);
}

void types_pop_params(TypeTable *tt) {
    if (tt->param_stack.len > 0) tt->param_stack.len--;
}

uint32_t types_add_template(TypeTable *tt, Sym name, const bool *param_is_const, uint32_t param_count, SourceRef src) {
    uint32_t id = tt->templates.len;
    uint32_t existing = 0;
    if (!u64map_get(&tt->tmpl_bare, name, &existing)) {
        u64map_put(&tt->tmpl_bare, name, id);
    }
    u64map_put(&tt->tmpl_scoped, pair_key(tt->cur_ns, name), id);
    bool *flags = NULL;
    if (param_count > 0) {
        flags = ARENA_ARR_RAW(tt->meta, bool, param_count);
        memcpy(flags, param_is_const, param_count * sizeof(bool));
    }
    TypeTemplate t = {tt->cur_ns, src.module_id, flags, param_count, src};
    VEC_PUSH(&tt->templates, t);
    return id;
}

static uint32_t hash_instance_key(uint32_t tmpl_id, const GenericArg *args, uint32_t n) {
    uint64_t h = hash_u64(tmpl_id);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t v = args[i].is_const ? (args[i].u.val ^ 0x9e3779b97f4a7c15ull) : (uint64_t)args[i].u.ty;
        h = hash_u64(h ^ v);
    }
    return (uint32_t)h | 1u;
}

static bool instance_key_eq(const TypeInstance *a, uint32_t tmpl_id, const GenericArg *args, uint32_t n) {
    if (a->template_id != tmpl_id || a->arg_count != n) return false;
    for (uint32_t i = 0; i < n; i++) {
        if (a->args[i].is_const != args[i].is_const) return false;
        if (args[i].is_const) {
            if (a->args[i].u.val != args[i].u.val) return false;
        } else {
            if (a->args[i].u.ty != args[i].u.ty) return false;
        }
    }
    return true;
}

static void grow_instance_slots(TypeTable *tt) {
    uint32_t ncap = tt->instance_slot_cap ? tt->instance_slot_cap * 2 : 64;
    IdxSlot *ns = (IdxSlot *)xcalloc(ncap, sizeof(IdxSlot));
    uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < tt->instances.len; i++) {
        const TypeInstance *ti = &tt->instances.data[i];
        uint32_t h = hash_instance_key(ti->template_id, ti->args, ti->arg_count);
        uint32_t idx = h & mask;
        while (ns[idx].val) idx = (idx + 1) & mask;
        ns[idx].hash = h;
        ns[idx].val = i + 1;
    }
    free(tt->instance_slots);
    tt->instance_slots = ns;
    tt->instance_slot_cap = ncap;
}

Type types_find_instance(const TypeTable *tt, uint32_t tmpl_id, const GenericArg *args, uint32_t arg_count) {
    if (!tt->instance_slot_cap) return TYPE_NONE;
    uint32_t h = hash_instance_key(tmpl_id, args, arg_count);
    uint32_t mask = tt->instance_slot_cap - 1;
    uint32_t idx = h & mask;
    while (tt->instance_slots[idx].val) {
        if (tt->instance_slots[idx].hash == h) {
            const TypeInstance *ti = &tt->instances.data[tt->instance_slots[idx].val - 1];
            if (instance_key_eq(ti, tmpl_id, args, arg_count)) return ti->result_ty;
        }
        idx = (idx + 1) & mask;
    }
    return TYPE_NONE;
}

void types_insert_instance(TypeTable *tt, uint32_t tmpl_id, const GenericArg *args, uint32_t arg_count, Type inst_ty) {
    if ((tt->instances.len + 1) * 10 >= tt->instance_slot_cap * 7) {
        grow_instance_slots(tt);
    }
    GenericArg *copy = NULL;
    if (arg_count > 0) {
        copy = ARENA_ARR_RAW(tt->meta, GenericArg, arg_count);
        memcpy(copy, args, arg_count * sizeof(GenericArg));
    }
    uint32_t idx_in_vec = tt->instances.len;
    TypeInstance ti = {tmpl_id, copy, arg_count, inst_ty};
    VEC_PUSH(&tt->instances, ti);
    uint32_t h = hash_instance_key(tmpl_id, copy, arg_count);
    uint32_t mask = tt->instance_slot_cap - 1;
    uint32_t s = h & mask;
    while (tt->instance_slots[s].val) s = (s + 1) & mask;
    tt->instance_slots[s].hash = h;
    tt->instance_slots[s].val = idx_in_vec + 1;
    u64map_put(&tt->instance_origin, inst_ty, idx_in_vec);
}

const TypeInstance *types_get_origin(const TypeTable *tt, Type ty) {
    uint32_t idx = 0;
    if (!u64map_get(&tt->instance_origin, ty, &idx)) return NULL;
    return &tt->instances.data[idx];
}

/* Exact stable descending power-of-2 alignment layout matching layout.rs:421 */
static void layout_offsets(
    const uint32_t *widths, const uint32_t *aligns, uint32_t count,
    bool is_c_layout, uint32_t *out_offsets, uint32_t *out_size, uint32_t *out_align
) {
    uint32_t max_align = 1;
    for (uint32_t i = 0; i < count; i++) {
        if (aligns[i] > max_align) max_align = aligns[i];
    }
    uint32_t offset = 0;
    if (is_c_layout) {
        for (uint32_t i = 0; i < count; i++) {
            offset = align_up_u32(offset, aligns[i]);
            out_offsets[i] = offset;
            offset += widths[i];
        }
    } else {
        for (uint32_t cur = max_align; cur > 0; cur >>= 1) {
            for (uint32_t i = 0; i < count; i++) {
                if (aligns[i] == cur) {
                    offset = align_up_u32(offset, cur);
                    out_offsets[i] = offset;
                    offset += widths[i];
                }
            }
        }
    }
    *out_size = align_up_u32(offset, max_align);
    *out_align = max_align;
}

Type types_new_struct(TypeTable *tt, Sym name) {
    uint32_t sid = tt->structs.len;
    StructDef sd = {.name = name, .align = 1};
    VEC_PUSH(&tt->structs, sd);
    TypeInfo ti = {TK_STRUCT, 0, sid, 0, 1, 0, 1};
    return add_type_info(tt, ti);
}

Type types_add_struct(TypeTable *tt, Sym name) {
    Type ty = types_new_struct(tt, name);
    types_register_name(tt, name, ty);
    return ty;
}

void types_finish_struct_layout(TypeTable *tt, uint32_t struct_id, const Sym *fnames, const Type *ftys, uint32_t count, bool is_c_layout) {
    uint32_t stack_w[32], stack_a[32], stack_o[32];
    uint32_t *w = count <= 32 ? stack_w : (uint32_t *)xmalloc(count * sizeof(uint32_t));
    uint32_t *a = count <= 32 ? stack_a : (uint32_t *)xmalloc(count * sizeof(uint32_t));
    uint32_t *o = count <= 32 ? stack_o : (uint32_t *)xmalloc(count * sizeof(uint32_t));
    for (uint32_t i = 0; i < count; i++) {
        w[i] = types_width(tt, ftys[i]);
        a[i] = types_align(tt, ftys[i]);
    }
    uint32_t size = 0, max_align = 1;
    layout_offsets(w, a, count, is_c_layout, o, &size, &max_align);
    StructFieldDef *fdefs = count ? ARENA_ARR_RAW(tt->meta, StructFieldDef, count) : NULL;
    for (uint32_t i = 0; i < count; i++) {
        fdefs[i].name = fnames[i];
        fdefs[i].ty = ftys[i];
        fdefs[i].offset = o[i];
        fdefs[i].bit_width = fdefs[i].bit_shift = 0;
    }
    if (w != stack_w) { free(w); free(a); free(o); }
    StructDef *def = &tt->structs.data[struct_id];
    def->fields = fdefs;
    def->field_count = count;
    def->size = size;
    def->align = max_align;
    def->is_c_layout = is_c_layout;
    def->laid_out = true;
}

Type types_new_enum_shell(TypeTable *tt, Sym name) {
    uint32_t eid = tt->enums.len;
    EnumDef ed = {name, TYPE_NONE, INT_U8, TY_U8, 1, 1, 1, NULL, 0, false};
    VEC_PUSH(&tt->enums, ed);
    TypeInfo ti = {TK_ENUM, 0, eid, 1, 1, 1, 1};
    Type ty = add_type_info(tt, ti);
    tt->enums.data[eid].self_ty = ty;
    return ty;
}

Type types_add_error(TypeTable *tt, Sym name, const Sym *variants, uint32_t count) {
    uint32_t eid = tt->errors.len;
    Sym *copy = count ? ARENA_ARR_RAW(tt->meta, Sym, count) : NULL;
    if (count) memcpy(copy, variants, count * sizeof(Sym));
    ErrorDef ed = {name, copy, count};
    VEC_PUSH(&tt->errors, ed);
    TypeInfo ti = {TK_ERROR, TF_COMPLETE | TF_TARGET_CACHED, eid, 2, 2, 2, 2};
    Type ty = add_type_info(tt, ti);
    types_register_name(tt, name, ty);
    return ty;
}

static Type intern_unary(TypeTable *tt, TypeKind kind, Type inner, uint32_t size, uint32_t align, uint32_t tsize, uint32_t talign) {
    uint64_t k = pair_key((uint32_t)kind, inner);
    uint32_t existing = 0;
    if (u64map_get(&tt->unary_intern, k, &existing)) return (Type)existing;
    TypeInfo ti = {(uint8_t)kind, (uint8_t)(size || kind == TK_OPTIONAL ? 0 : 0), inner, size, align, tsize, talign};
    if (kind != TK_OPTIONAL) ti.flags = TF_COMPLETE | TF_TARGET_CACHED;
    Type ty = add_type_info(tt, ti);
    u64map_put(&tt->unary_intern, k, ty);
    return ty;
}

Type types_intern_slice(TypeTable *tt, Type elem) {
    return intern_unary(tt, TK_SLICE, elem, SLICE_WIDTH, 8, 24, 8);
}

Type types_intern_mut_slice(TypeTable *tt, Type elem) {
    return intern_unary(tt, TK_MUT_SLICE, elem, SLICE_WIDTH, 8, 24, 8);
}

Type types_intern_buffer(TypeTable *tt, Type elem) {
    return intern_unary(tt, TK_BUFFER, elem, BUFFER_WIDTH, 8, 32, 8);
}

Type types_intern_mut_ref(TypeTable *tt, Type inner) {
    return intern_unary(tt, TK_MUT_REF, inner, PTR_WIDTH, 8, 8, 8);
}

Type types_intern_optional(TypeTable *tt, Type inner) {
    uint64_t k = pair_key(TK_OPTIONAL, inner);
    uint32_t existing = 0;
    if (u64map_get(&tt->unary_intern, k, &existing)) return (Type)existing;
    TypeInfo ti = {TK_OPTIONAL, 0, inner, 0, 1, 0, 1};
    Type ty = add_type_info(tt, ti);
    u64map_put(&tt->unary_intern, k, ty);
    return ty;
}

static uint32_t hash_fun_type(FunFlavor fl, const Type *params, uint32_t n, Type ret) {
    uint64_t h = hash_u64(((uint64_t)fl << 32) | ret);
    for (uint32_t i = 0; i < n; i++) h = hash_u64(h ^ params[i]);
    return (uint32_t)h | 1u;
}

static void grow_fun_slots(TypeTable *tt) {
    uint32_t ncap = tt->fun_slot_cap ? tt->fun_slot_cap * 2 : 64;
    IdxSlot *ns = (IdxSlot *)xcalloc(ncap, sizeof(IdxSlot));
    uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < tt->fun_slot_cap; i++) {
        if (!tt->fun_slots[i].val) continue;
        uint32_t idx = tt->fun_slots[i].hash & mask;
        while (ns[idx].val) idx = (idx + 1) & mask;
        ns[idx] = tt->fun_slots[i];
    }
    free(tt->fun_slots);
    tt->fun_slots = ns;
    tt->fun_slot_cap = ncap;
}

Type types_intern_fun(TypeTable *tt, FunFlavor flavor, const Type *params, uint32_t param_count, Type ret) {
    uint32_t h = hash_fun_type(flavor, params, param_count, ret);
    if (tt->fun_slot_cap) {
        uint32_t mask = tt->fun_slot_cap - 1;
        uint32_t idx = h & mask;
        while (tt->fun_slots[idx].val) {
            if (tt->fun_slots[idx].hash == h) {
                Type cand = (Type)tt->fun_slots[idx].val;
                const FunTypeDef *f = &tt->fun_types.data[type_payload(tt, cand)];
                if (f->flavor == flavor && f->ret == ret && f->param_count == param_count &&
                    (param_count == 0 || memcmp(f->params, params, param_count * sizeof(Type)) == 0)) {
                    return cand;
                }
            }
            idx = (idx + 1) & mask;
        }
    }
    if ((tt->fun_types.len + 1) * 10 >= tt->fun_slot_cap * 7) grow_fun_slots(tt);
    Type *pcopy = param_count ? ARENA_ARR_RAW(tt->meta, Type, param_count) : NULL;
    if (param_count) memcpy(pcopy, params, param_count * sizeof(Type));
    uint32_t fid = tt->fun_types.len;
    FunTypeDef fd = {flavor, pcopy, param_count, ret};
    VEC_PUSH(&tt->fun_types, fd);
    uint32_t w = (flavor == FUN_PLAIN) ? 8 : PTR_WIDTH;
    TypeInfo ti = {TK_FUN, TF_COMPLETE | TF_TARGET_CACHED, fid, w, 8, 8, 8};
    Type ty = add_type_info(tt, ti);
    uint32_t mask = tt->fun_slot_cap - 1;
    uint32_t idx = h & mask;
    while (tt->fun_slots[idx].val) idx = (idx + 1) & mask;
    tt->fun_slots[idx].hash = h;
    tt->fun_slots[idx].val = ty;
    return ty;
}

Type types_intern_array(TypeTable *tt, Type elem, uint32_t len) {
    uint64_t k = pair_key(elem, len);
    uint32_t existing = 0;
    if (u64map_get(&tt->array_intern, k, &existing)) return (Type)existing;
    uint32_t align = types_align(tt, elem);
    uint32_t size = types_width(tt, elem) * len;
    uint32_t aid = tt->arrays.len;
    ArrayDef ad = {elem, len, size, align};
    VEC_PUSH(&tt->arrays, ad);
    TypeInfo ti = {TK_ARRAY, TF_COMPLETE, aid, size, align, 0, 1};
    Type ty = add_type_info(tt, ti);
    u64map_put(&tt->array_intern, k, ty);
    return ty;
}

static uint32_t hash_tuple(const Type *elems, uint32_t n) {
    uint64_t h = hash_u64(n);
    for (uint32_t i = 0; i < n; i++) h = hash_u64(h ^ elems[i]);
    return (uint32_t)h | 1u;
}

static void grow_tuple_slots(TypeTable *tt) {
    uint32_t ncap = tt->tuple_slot_cap ? tt->tuple_slot_cap * 2 : 32;
    IdxSlot *ns = (IdxSlot *)xcalloc(ncap, sizeof(IdxSlot));
    uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < tt->tuple_slot_cap; i++) {
        if (!tt->tuple_slots[i].val) continue;
        uint32_t idx = tt->tuple_slots[i].hash & mask;
        while (ns[idx].val) idx = (idx + 1) & mask;
        ns[idx] = tt->tuple_slots[i];
    }
    free(tt->tuple_slots);
    tt->tuple_slots = ns;
    tt->tuple_slot_cap = ncap;
}

Type types_intern_tuple(TypeTable *tt, const Type *elems, uint32_t count) {
    uint32_t h = hash_tuple(elems, count);
    if (tt->tuple_slot_cap) {
        uint32_t mask = tt->tuple_slot_cap - 1;
        uint32_t idx = h & mask;
        while (tt->tuple_slots[idx].val) {
            if (tt->tuple_slots[idx].hash == h) {
                Type cand = (Type)tt->tuple_slots[idx].val;
                const StructDef *sd = &tt->structs.data[type_payload(tt, cand)];
                if (sd->field_count == count) {
                    bool eq = true;
                    for (uint32_t i = 0; i < count; i++) {
                        if (sd->fields[i].ty != elems[i]) { eq = false; break; }
                    }
                    if (eq) return cand;
                }
            }
            idx = (idx + 1) & mask;
        }
    }
    if ((tt->tuple_count + 1) * 10 >= tt->tuple_slot_cap * 7) grow_tuple_slots(tt);
    Sym *fnames = count <= 16 ? (Sym[16]){0} : (Sym *)xmalloc(count * sizeof(Sym));
    char num[16];
    for (uint32_t i = 0; i < count; i++) {
        int nl = snprintf(num, sizeof(num), "%u", i);
        fnames[i] = intern_str(tt->intern, num, (uint32_t)nl);
    }
    Type ty = types_new_struct(tt, intern_cstr(tt->intern, NAME_TUPLE_TYPE));
    types_finish_struct_layout(tt, type_payload(tt, ty), fnames, elems, count, false);
    if (count > 16) free(fnames);
    tt->tuple_count++;
    uint32_t mask = tt->tuple_slot_cap - 1;
    uint32_t idx = h & mask;
    while (tt->tuple_slots[idx].val) idx = (idx + 1) & mask;
    tt->tuple_slots[idx].hash = h;
    tt->tuple_slots[idx].val = ty;
    return ty;
}

Type types_intern_result(TypeTable *tt, Type ok, Type err) {
    uint64_t k = pair_key(ok, err);
    uint32_t existing = 0;
    if (u64map_get(&tt->result_intern, k, &existing)) return (Type)existing;
    uint32_t a_ok = types_align(tt, ok), a_err = types_align(tt, err);
    uint32_t max_align = a_ok > a_err ? a_ok : a_err;
    if (max_align < 1) max_align = 1;
    uint32_t w_ok = types_width(tt, ok), w_err = types_width(tt, err);
    uint32_t max_size = w_ok > w_err ? w_ok : w_err;
    uint32_t poff = align_up_u32(1, max_align);
    uint32_t size = align_up_u32(poff + max_size, max_align);
    uint32_t rid = tt->results.len;
    ResultDef rd = {ok, err, poff, size, max_align};
    VEC_PUSH(&tt->results, rd);
    TypeInfo ti = {TK_RESULT, TF_COMPLETE, rid, size, max_align, 0, 1};
    Type ty = add_type_info(tt, ti);
    u64map_put(&tt->result_intern, k, ty);
    return ty;
}

uint64_t types_any_tag(TypeTable *tt, Type ty) {
    uint32_t tag = 0;
    if (u64map_get(&tt->any_tags, ty, &tag)) return (uint64_t)tag;
    tag = tt->next_any_tag++;
    u64map_put(&tt->any_tags, ty, tag);
    return (uint64_t)tag;
}

uint32_t types_width(const TypeTable *tt, Type ty) {
    const TypeInfo *ti = &tt->infos.data[ty];
    switch ((TypeKind)ti->kind) {
        case TK_OPTIONAL: {
            Type inner = (Type)ti->payload;
            uint32_t al = types_align(tt, inner);
            uint32_t poff = align_up_u32(1, al);
            return align_up_u32(poff + types_width(tt, inner), al);
        }
        case TK_STRUCT: return tt->structs.data[ti->payload].size;
        case TK_ENUM:   return tt->enums.data[ti->payload].size;
        case TK_RESULT: return tt->results.data[ti->payload].size;
        case TK_ARRAY:  return tt->arrays.data[ti->payload].size;
        default:        return ti->size;
    }
}

uint32_t types_align(const TypeTable *tt, Type ty) {
    const TypeInfo *ti = &tt->infos.data[ty];
    switch ((TypeKind)ti->kind) {
        case TK_OPTIONAL: return types_align(tt, (Type)ti->payload);
        case TK_STRUCT:   return tt->structs.data[ti->payload].align;
        case TK_ENUM:     return tt->enums.data[ti->payload].align;
        case TK_RESULT:   return tt->results.data[ti->payload].align;
        case TK_ARRAY:    return tt->arrays.data[ti->payload].align;
        default:          return ti->align;
    }
}

uint32_t types_payload_offset(const TypeTable *tt, Type ty) {
    Type inner = type_unwrap_optional(tt, ty);
    return align_up_u32(1, types_align(tt, inner));
}

/* Native arm64 ABI size & alignment matching compiler/src/check/properties.tin */
uint32_t types_target_align(TypeTable *tt, Type ty) {
    TypeInfo *ti = &tt->infos.data[ty];
    if (ti->flags & TF_TARGET_CACHED) return ti->target_align;
    switch ((TypeKind)ti->kind) {
        case TK_OPTIONAL:
            return types_target_align(tt, (Type)ti->payload);
        case TK_ARRAY:
            return types_target_align(tt, tt->arrays.data[ti->payload].elem);
        case TK_STRUCT: {
            uint32_t sid = ti->payload;
            if (tt->structs.data[sid].bit_word) return tt->structs.data[sid].align;
            uint32_t max_a = 1;
            uint32_t n = tt->structs.data[sid].field_count;
            for (uint32_t i = 0; i < n; i++) {
                Type fty = tt->structs.data[sid].fields[i].ty;
                uint32_t a = types_target_align(tt, fty);
                if (a > max_a) max_a = a;
            }
            return max_a;
        }
        case TK_ENUM: {
            uint32_t eid = ti->payload;
            uint32_t max_a = types_target_align(tt, tt->enums.data[eid].tag_type);
            uint32_t n = tt->enums.data[eid].variant_count;
            for (uint32_t i = 0; i < n; i++) {
                Type p = tt->enums.data[eid].variants[i].payload;
                if (p) {
                    uint32_t a = types_target_align(tt, p);
                    if (a > max_a) max_a = a;
                }
            }
            return max_a;
        }
        case TK_RESULT: {
            uint32_t rid = ti->payload;
            uint32_t a1 = types_target_align(tt, tt->results.data[rid].ok);
            uint32_t a2 = types_target_align(tt, tt->results.data[rid].err);
            return a1 > a2 ? a1 : a2;
        }
        default:
            return ti->target_align;
    }
}

uint32_t types_target_size(TypeTable *tt, Type ty) {
    TypeInfo *ti = &tt->infos.data[ty];
    if (ti->flags & TF_TARGET_CACHED) return ti->target_size;
    switch ((TypeKind)ti->kind) {
        case TK_OPTIONAL: {
            Type inner = (Type)ti->payload;
            uint32_t al = types_target_align(tt, inner);
            uint32_t poff = align_up_u32(1, al);
            return align_up_u32(poff + types_target_size(tt, inner), al);
        }
        case TK_ARRAY: {
            ArrayDef a = tt->arrays.data[ti->payload];
            return types_target_size(tt, a.elem) * a.len;
        }
        case TK_STRUCT: {
            uint32_t sid = ti->payload;
            uint32_t n = tt->structs.data[sid].field_count;
            if (tt->structs.data[sid].bit_word) return tt->structs.data[sid].size;
            bool is_c = tt->structs.data[sid].is_c_layout;
            uint32_t sw[32], sa[32], so[32];
            uint32_t *w = n <= 32 ? sw : (uint32_t *)xmalloc(n * sizeof(uint32_t));
            uint32_t *a = n <= 32 ? sa : (uint32_t *)xmalloc(n * sizeof(uint32_t));
            uint32_t *o = n <= 32 ? so : (uint32_t *)xmalloc(n * sizeof(uint32_t));
            for (uint32_t i = 0; i < n; i++) {
                Type fty = tt->structs.data[sid].fields[i].ty;
                w[i] = types_target_size(tt, fty);
                a[i] = types_target_align(tt, fty);
            }
            uint32_t sz = 0, al = 1;
            layout_offsets(w, a, n, is_c, o, &sz, &al);
            if (w != sw) { free(w); free(a); free(o); }
            if (tt->structs.data[sid].laid_out) {
                tt->infos.data[ty].target_size = sz;
                tt->infos.data[ty].target_align = al;
                tt->infos.data[ty].flags |= TF_TARGET_CACHED;
            }
            return sz;
        }
        case TK_ENUM: {
            uint32_t eid = ti->payload;
            uint32_t tag_sz = types_target_size(tt, tt->enums.data[eid].tag_type);
            uint32_t max_a = tag_sz, max_s = 0;
            uint32_t n = tt->enums.data[eid].variant_count;
            for (uint32_t i = 0; i < n; i++) {
                Type p = tt->enums.data[eid].variants[i].payload;
                if (p) {
                    uint32_t pa = types_target_align(tt, p);
                    uint32_t ps = types_target_size(tt, p);
                    if (pa > max_a) max_a = pa;
                    if (ps > max_s) max_s = ps;
                }
            }
            uint32_t poff = align_up_u32(tag_sz, max_a);
            uint32_t sz = align_up_u32(poff + max_s, max_a);
            if (tt->enums.data[eid].laid_out) {
                tt->infos.data[ty].target_size = sz;
                tt->infos.data[ty].target_align = max_a;
                tt->infos.data[ty].flags |= TF_TARGET_CACHED;
            }
            return sz;
        }
        case TK_RESULT: {
            uint32_t rid = ti->payload;
            Type ok = tt->results.data[rid].ok, err = tt->results.data[rid].err;
            uint32_t a1 = types_target_align(tt, ok), a2 = types_target_align(tt, err);
            uint32_t max_a = a1 > a2 ? a1 : a2;
            if (max_a < 1) max_a = 1;
            uint32_t s1 = types_target_size(tt, ok), s2 = types_target_size(tt, err);
            uint32_t max_s = s1 > s2 ? s1 : s2;
            uint32_t poff = align_up_u32(1, max_a);
            uint32_t sz = align_up_u32(poff + max_s, max_a);
            if ((tt->infos.data[ok].flags & TF_TARGET_CACHED) &&
                (tt->infos.data[err].flags & TF_TARGET_CACHED)) {
                tt->infos.data[ty].target_size = sz;
                tt->infos.data[ty].target_align = max_a;
                tt->infos.data[ty].flags |= TF_TARGET_CACHED;
            }
            return sz;
        }
        default:
            return ti->target_size;
    }
}

int32_t struct_find_field(const StructDef *def, Sym name) {
    for (uint32_t i = 0; i < def->field_count; i++) {
        if (def->fields[i].name == name) return (int32_t)i;
    }
    return -1;
}

int32_t enum_find_variant(const EnumDef *def, Sym name) {
    for (uint32_t i = 0; i < def->variant_count; i++) {
        if (def->variants[i].name == name) return (int32_t)i;
    }
    return -1;
}

int32_t error_find_variant(const ErrorDef *def, Sym name) {
    for (uint32_t i = 0; i < def->variant_count; i++) {
        if (def->variants[i] == name) return (int32_t)i;
    }
    return -1;
}

void types_format_name(const TypeTable *tt, Type ty, Buf *out) {
    const PrimSpec *ps = tables_prim_of(ty);
    if (ps) {
        buf_push_cstr(out, ps->name);
        return;
    }
    const TypeInfo *ti = &tt->infos.data[ty];
    switch ((TypeKind)ti->kind) {
        case TK_SLICE:
            buf_push_cstr(out, "&Slice[");
            types_format_name(tt, (Type)ti->payload, out);
            buf_push_byte(out, ']');
            break;
        case TK_MUT_SLICE:
            buf_push_cstr(out, "&!Slice[");
            types_format_name(tt, (Type)ti->payload, out);
            buf_push_byte(out, ']');
            break;
        case TK_BUFFER:
            buf_push_cstr(out, "VecBuffer[");
            types_format_name(tt, (Type)ti->payload, out);
            buf_push_byte(out, ']');
            break;
        case TK_OPTIONAL:
            buf_push_byte(out, '?');
            types_format_name(tt, (Type)ti->payload, out);
            break;
        case TK_MUT_REF:
            buf_push_cstr(out, "&!");
            types_format_name(tt, (Type)ti->payload, out);
            break;
        case TK_STRUCT: {
            Str s = intern_get(tt->intern, tt->structs.data[ti->payload].name);
            buf_push_bytes(out, s.ptr, s.len);
            break;
        }
        case TK_ENUM: {
            Str s = intern_get(tt->intern, tt->enums.data[ti->payload].name);
            buf_push_bytes(out, s.ptr, s.len);
            break;
        }
        case TK_ERROR: {
            Str s = intern_get(tt->intern, tt->errors.data[ti->payload].name);
            buf_push_bytes(out, s.ptr, s.len);
            break;
        }
        case TK_RESULT: {
            const ResultDef *r = &tt->results.data[ti->payload];
            types_format_name(tt, r->ok, out);
            buf_push_cstr(out, " ! ");
            types_format_name(tt, r->err, out);
            break;
        }
        case TK_FUN: {
            const FunTypeDef *f = &tt->fun_types.data[ti->payload];
            buf_push_cstr(out, f->flavor == FUN_PLAIN ? "fun(" : (f->flavor == FUN_REF ? "&fun(" : "fun<heap>("));
            for (uint32_t i = 0; i < f->param_count; i++) {
                if (i) buf_push_cstr(out, ", ");
                types_format_name(tt, f->params[i], out);
            }
            buf_push_byte(out, ')');
            if (f->ret != TY_VOID) {
                buf_push_cstr(out, " -> ");
                types_format_name(tt, f->ret, out);
            }
            break;
        }
        case TK_ARRAY: {
            const ArrayDef *a = &tt->arrays.data[ti->payload];
            buf_push_byte(out, '[');
            types_format_name(tt, a->elem, out);
            buf_push_cstr(out, "; ");
            buf_push_u64(out, a->len);
            buf_push_byte(out, ']');
            break;
        }
        default:
            buf_push_cstr(out, "<unknown>");
            break;
    }
}

const char *types_name_cstr(const TypeTable *tt, Type ty, Buf *tmp) {
    buf_clear(tmp);
    types_format_name(tt, ty, tmp);
    buf_push_byte(tmp, '\0');
    return (const char *)tmp->data;
}

Sym types_instance_name(TypeTable *tt, Str base_name, const GenericArg *args, uint32_t arg_count) {
    Buf b;
    buf_init(&b, 64);
    buf_push_bytes(&b, base_name.ptr, base_name.len);
    buf_push_byte(&b, '[');
    for (uint32_t i = 0; i < arg_count; i++) {
        if (i) buf_push_cstr(&b, ", ");
        if (args[i].is_const) {
            buf_push_u64(&b, args[i].u.val);
        } else {
            types_format_name(tt, args[i].u.ty, &b);
        }
    }
    buf_push_byte(&b, ']');
    Sym s = intern_str(tt->intern, (const char *)b.data, (uint32_t)b.len);
    buf_free(&b);
    return s;
}
