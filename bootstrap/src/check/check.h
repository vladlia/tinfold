#ifndef SEED_CHECK_H
#define SEED_CHECK_H

#include "../seed.h"
#include "../tables.h"
#include "../layout.h"
#include "../mir.h"
#include "../syntax/ast.h"

/* Function signature */
typedef struct {
    FnId index;
    Type *params;
    uint32_t param_count;
    Type return_type;
} Signature;

typedef struct {
    Sym name;
    Signature sig;
    bool is_pub;
} FnSigEntry;

typedef struct {
    Sym name;
    uint32_t template_id;
    bool is_pub;
} GenEntry;

typedef enum {
    CONST_PENDING = 0,
    CONST_READY
} ConstKind;

typedef struct {
    Sym name;
    ConstKind kind;
    SourceRef src;
    Type ty;
    uint8_t *bytes;
    uint32_t byte_len;
} ConstEntry;

typedef struct {
    Sym alias;
    ModuleId mod_id;
} ModAliasEntry;

typedef struct {
    Str source;           /* immutable module source buffer in meta arena */
    Sym namespace_sym;
    Str library_path;     /* len==0 if not in library */
    bool local_drop_trait;

    ModAliasEntry *module_aliases;
    uint32_t alias_count;
    uint32_t alias_cap;

    FnSigEntry *sigs;
    uint32_t sig_count;
    uint32_t sig_cap;
    U64Map sig_map;       /* Sym -> index into sigs */

    GenEntry *generics;
    uint32_t gen_count;
    uint32_t gen_cap;
    U64Map gen_map;       /* Sym -> index into generics */

    ConstEntry *consts;
    uint32_t const_count;
    uint32_t const_cap;
    U64Map const_map;     /* Sym -> index into consts */

    U64Map private_fns;   /* Sym -> 1 */
} ModuleEnv;

typedef struct {
    Sym name;
    bool *param_is_const;
    uint32_t param_count;
    SourceRef src;
} GenericTemplate;

typedef struct {
    ModuleId module_id;
    Sym name;
    SourceRef src;
} PendingFunction;

typedef struct {
    bool active;
    ModuleId module_id;
    SourceRef src;
} PendingType;

/* Trait TypePattern (allocated in meta arena) */
typedef enum {
    TP_NAMED = 0,
    TP_GENERIC,
    TP_OPTIONAL,
    TP_MUT_REF,
    TP_BORROWED_SLICE,
    TP_MUT_SLICE,
    TP_VEC_BUFFER,
    TP_RESULT,
    TP_UNSUPPORTED
} TypePatKind;

typedef struct TypePattern TypePattern;
struct TypePattern {
    TypePatKind kind;
    union {
        Str named;
        struct {
            Str name;
            TypePattern **args;
            uint32_t arg_count;
        } generic;
        TypePattern *inner;
        struct {
            TypePattern *ok;
            TypePattern *err;
        } result;
    } u;
};

typedef struct {
    Sym name;
    SourceRef src;
} ImplMethodRef;

typedef struct {
    ModuleId module_id;
    Str trait_name;
    Sym *type_params;
    uint32_t type_param_count;
    TypeParamBoundEntry *bounds;
    uint32_t bound_count;
    TypePattern *target;
    ImplMethodRef *methods;
    uint32_t method_count;
} ImplDef;

/* Method-name -> declaration-ordered candidate impl IDs */
typedef struct {
    uint32_t *impl_ids;
    uint32_t len;
    uint32_t cap;
} ImplCandList;

typedef struct {
    uint32_t template_id;
    GenericArg *args;
    uint32_t arg_count;
    Signature sig;
} MonoEntry;

typedef struct {
    uint32_t impl_id;
    Sym method;
    Type self_ty;
    Signature sig;
} ImplMonoEntry;

typedef struct {
    Sym name;
    Type ty;
    uint8_t *bytes;
    uint32_t byte_len;
} ComptimeBinding;

typedef struct {
    ComptimeBinding *items;
    uint32_t count;
    uint32_t cap;
} ComptimeFrame;

typedef enum {
    DROP_UNRESOLVED = 0,
    DROP_NONE,
    DROP_FN
} DropState;

typedef struct {
    uint8_t state; /* DropState */
    FnId fn_id;
} DropEntry;

VEC_DEF(ModuleEnvVec, ModuleEnv);
VEC_DEF(GenericTmplVec, GenericTemplate);
VEC_DEF(ImplDefVec, ImplDef);
VEC_DEF(ImplCandVec, ImplCandList);
VEC_DEF(MirFnVec, MirFunction);
VEC_DEF(FnIdVec, FnId);
VEC_DEF(MonoVec, MonoEntry);
VEC_DEF(ImplMonoVec, ImplMonoEntry);
VEC_DEF(ComptimeFrameVec, ComptimeFrame);
VEC_DEF(DropEntryVec, DropEntry);

typedef struct {
    Arena meta;
    Arena prog;
    Arena scratch;
    Intern intern;
    TypeTable types;
    Diag *diag;

    Buf rodata;
    MirFnVec functions;
    ModuleEnvVec modules;
    U64Map ns_to_module;  /* Sym namespace -> ModuleId */

    GenericTmplVec generics;

    MonoVec mono_cache;
    IdxSlot *mono_slots;
    uint32_t mono_slot_cap;

    ImplDefVec impls;
    ImplCandVec impl_cands;
    U64Map method_to_cands; /* Sym method -> index into impl_cands */

    ImplMonoVec impl_mono_cache;
    IdxSlot *impl_mono_slots;
    uint32_t impl_mono_slot_cap;

    DropEntryVec drops; /* dense indexed by Type */

    /* Pending functions indexed by FnId */
    PendingFunction *pending_fns;
    uint8_t *pending_fn_active;
    uint32_t pending_fn_cap;

    FnIdVec referenced;

    /* Pending structs/enums indexed by struct_id / enum_id */
    PendingType *pending_structs;
    uint32_t pending_struct_cap;
    PendingType *pending_enums;
    uint32_t pending_enum_cap;

    ComptimeFrameVec comptime_env;

    /* Module path loading & cycle tracking */
    U64Map loaded_by_path; /* pair_key(standard, canonical_path) -> ModuleId */
    U64Map loading;        /* pair_key(standard, canonical_path) -> 1 */
    char program_root[4096];
    char std_root[4096];
    Str program_namespace;
} CompileState;

/* Lowerer state (lives on stack / scratch arena for one function) */
typedef struct {
    Place place;
    Type ty;
} Local;

typedef struct {
    Sym name;
    Local local;
} ScopeBinding;

typedef struct {
    Place place;
    Place live;
    FnId callee;
    Span span;
} Owner;

typedef enum {
    CLEANUP_DEFER = 0,
    CLEANUP_DROP
} CleanupKind;

typedef struct {
    CleanupKind kind;
    union {
        Stmt *defer_stmt;
        Owner owner;
    } u;
} Cleanup;

typedef struct {
    uint32_t continue_target;
    uint32_t exit_target;
    uint32_t defer_depth;
} LoopCtx;

typedef struct {
    Local src;
    uint32_t offset;
} Capture;

typedef struct {
    ScopeBinding *outer_bindings;
    uint32_t outer_count;
    Place env;
    Capture *captures;
    uint32_t capture_count;
    uint32_t capture_cap;
    uint32_t size;
} ClosureEnv;

typedef struct {
    MirInst *insts;
    uint32_t len;
    uint32_t cap;
    Terminator term;
} BuildBlock;

typedef enum {
    CALLEE_DIRECT = 0,
    CALLEE_INDIRECT,
    CALLEE_OBJECT
} CalleeKind;

typedef struct {
    CalleeKind kind;
    FnId fn_id;
    Place place;
} Callee;

typedef enum {
    EXT_COPY_OFFSET = 0,
    EXT_UNWRAP_SOME,
    EXT_LOAD_ANY_PTR
} ExtractKind;

typedef struct {
    bool active;
    Text name;
    Type payload_ty;
    ExtractKind kind;
    uint32_t offset;
    Place opt_place;
} PatBinding;

typedef struct {
    CompileState *st;
    ModuleId module_id;
    bool ephemeral; /* true for comptime wrapper -> finalize into scratch */

    ScopeBinding *bindings;
    uint32_t binding_len;
    uint32_t binding_cap;
    uint32_t *scope_marks;
    uint32_t scope_depth;
    uint32_t scope_cap;

    Cleanup *cleanups;
    uint32_t cleanup_len;
    uint32_t cleanup_cap;
    uint32_t *defer_marks;

    LoopCtx *loops;
    uint32_t loop_len;
    uint32_t loop_cap;

    BuildBlock *blocks;
    uint32_t block_len;
    uint32_t block_cap;
    uint32_t cur_block;
    bool terminated;

    /* Dedicated prologue for closure capture loads (prepended in reverse order to block 0) */
    MirInst *prologue;
    uint32_t prologue_len;
    uint32_t prologue_cap;

    /* Flat args builder for calls/sys */
    Place *args_pool;
    uint32_t args_len;
    uint32_t args_cap;

    uint32_t frame_size;
    Type return_type;
    ClosureEnv *closure; /* NULL if not a closure body */
} Lowerer;

/* Top-level entry point */
void check_set_std_root(const char *path);
bool check_compile(Str source, const char *base_dir, const char *entry_path, Program *out_prog, Diag *diag);

/* module.c */
MirFunction make_placeholder_fn(void);
void state_set_pending_fn(CompileState *st, FnId id, PendingFunction pf);
bool state_take_pending_fn(CompileState *st, FnId id, PendingFunction *out);
void state_set_pending_struct(CompileState *st, uint32_t sid, ModuleId mid, SourceRef src);
bool state_take_pending_struct(CompileState *st, uint32_t sid, ModuleId *mid, SourceRef *src);
void state_set_pending_enum(CompileState *st, uint32_t eid, ModuleId mid, SourceRef src);
bool state_take_pending_enum(CompileState *st, uint32_t eid, ModuleId *mid, SourceRef *src);
bool monomorphize(CompileState *st, uint32_t template_id, const GenericArg *args, uint32_t arg_count, Span call_span, Signature *out);
const FnSigEntry *mod_find_sig(const ModuleEnv *env, Sym name);
const GenEntry *mod_find_gen(const ModuleEnv *env, Sym name);
ConstEntry *mod_find_const(ModuleEnv *env, Sym name);
bool mod_find_alias(const ModuleEnv *env, Sym alias, ModuleId *out);
bool state_lookup_comptime(const CompileState *st, Sym name, Type *out_ty, const uint8_t **out_bytes, uint32_t *out_len);
void state_push_comptime_frame(CompileState *st);
void state_pop_comptime_frame(CompileState *st);
void state_add_comptime_binding(CompileState *st, Sym name, Type ty, const uint8_t *bytes, uint32_t len);
Str state_source_slice(const CompileState *st, SourceRef ref);

/* lower.c */
void lowerer_init(Lowerer *l, CompileState *st, ModuleId mod_id, Type ret_ty, bool ephemeral);
void lowerer_free(Lowerer *l);
MirFunction lowerer_finalize(Lowerer *l, const Place *params, uint32_t param_count, bool has_env, const char *name_opt);
bool lower_function(
    CompileState *st, ModuleId mod_id,
    const Parameter *params, const Type *param_types, uint32_t param_count,
    Type ret_ty, Stmt *const *body, uint32_t body_count,
    bool destructor, const char *name_opt, MirFunction *out
);
void l_finish_body(Lowerer *l);
void l_push_scope(Lowerer *l);
bool l_pop_scope(Lowerer *l);
bool l_run_all_defers(Lowerer *l);
bool l_run_defers_from(Lowerer *l, uint32_t depth);
uint32_t l_new_block(Lowerer *l);
void l_emit(Lowerer *l, MirInst inst);
void l_store_bits(Lowerer *l, Type word, StructFieldDef f, Place target, bool ptr, Place value);
Place l_read_bits(Lowerer *l, Type word, StructFieldDef f, Place target, bool ptr);
uint32_t l_push_args(Lowerer *l, const Place *args, uint32_t count);
void l_terminate(Lowerer *l, Terminator term);
void l_switch_to(Lowerer *l, uint32_t bb);
Place l_alloc_place(Lowerer *l, Type ty);
uint32_t l_alloc_array(Lowerer *l, Type ty, uint32_t count);
Place l_emit_const_bytes(Lowerer *l, Type ty, const uint8_t *bytes, uint32_t len);
bool l_lookup_local(Lowerer *l, Sym name, Local *out);
bool l_lookup_local_checked(Lowerer *l, Text name, Local *out);
bool l_define_local(Lowerer *l, Text name, Local local);
bool l_wrap_if_needed(Lowerer *l, Place place, Type actual, Type expected, Span span, Place *out_p, Type *out_ty);
bool parse_integer_lit(Type ty, Text value, uint64_t *out, Diag *diag);

/* cleanup.c */
bool l_register_drop(Lowerer *l, Local local, Span span);
bool l_run_cleanup(Lowerer *l, Cleanup c);
void l_moved(Lowerer *l, Place local);
bool l_source_local(const Lowerer *l, const Expr *expr, Local *out);
bool l_temporary_drop(Lowerer *l, const Expr *expr, Type ty, bool *has_drop, FnId *out_fn);
bool l_branch_pattern(Lowerer *l, const Expr *expr, Local value, Place cond, bool binds, uint32_t false_bb);
bool l_lower_take(Lowerer *l, const Expr *expr, Type expected, Place *out_p, Type *out_ty);
bool l_discard(Lowerer *l, const Expr *expr);
uint32_t l_pending_start(const Lowerer *l);
bool l_hold_until_last(Lowerer *l, Local local, Span span, uint32_t index, uint32_t len);
void l_commit_pending(Lowerer *l, uint32_t start);
void l_replace_local(Lowerer *l, Place dst, Place src, Span span);

/* destroy.c */
void l_call_drop(Lowerer *l, FnId callee, Place place, Span span);
bool l_destructor(Lowerer *l, Type ty, Span span, bool *has_drop, FnId *out_fn);

/* stmt.c */
bool l_lower_block(Lowerer *l, Stmt *const *stmts, uint32_t count);
bool l_lower_statement(Lowerer *l, const Stmt *st);
bool l_lower_cond_with_bindings(Lowerer *l, const Expr *cond, uint32_t false_bb);
bool l_print_local_bytes(Lowerer *l, Text borrowed);

/* loops.c */
bool l_lower_for_range(Lowerer *l, Text var, const Expr *start, const Expr *end, Stmt *const *body, uint32_t count);
bool l_lower_for_while(Lowerer *l, const Expr *cond, Stmt *const *body, uint32_t count);
bool l_lower_comptime_if(Lowerer *l, const Expr *cond, Stmt *const *tb, uint32_t tc, bool has_e, Stmt *const *eb, uint32_t ec);
bool l_lower_comptime_for(Lowerer *l, bool has_idx, Text idx, Text var, bool is_range, bool inc, const Expr *start, const Expr *end, Stmt *const *body, uint32_t count);
bool l_lower_loop_exit(Lowerer *l, bool is_break, Span span);

/* match.c */
bool l_lower_match(Lowerer *l, const Expr *scrut, const MatchArm *arms, uint32_t arm_count);
bool l_emit_pats_test(Lowerer *l, Place scrut_p, Type scrut_ty, const MatchPat *pats, uint32_t pat_count, Place *out_cond, PatBinding *out_bind);
bool l_bind_pattern_fields(Lowerer *l, Place place, Type ty, const MatchPat *pats, uint32_t pat_count);
bool l_emit_bind_payload(Lowerer *l, PatBinding bind);

/* expr.c */
Type l_integer_hint(const Expr *expr, Type fallback);
bool l_lower_expr(Lowerer *l, const Expr *expr, Type expected, Place *out_p, Type *out_ty);
bool l_lower_field(Lowerer *l, const Expr *target, Text field, Type expected, Span span, Place *out_p, Type *out_ty);
bool l_generic_enum_target(Lowerer *l, const Expr *target, bool *found, Text *out_name, uint32_t *out_enum_id);
bool l_lower_int_binary(Lowerer *l, BinOp op, const Expr *left, const Expr *right, Type value_expected, Type expected, Span span, Place *out_p, Type *out_ty);

/* call.c */
bool l_lower_stmt_call(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt, Expr *const *args, uint32_t acnt, Span span);
bool l_lower_expr_call(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt, Expr *const *args, uint32_t acnt, Type val_exp, Type exp, Span span, Place *out_p, Type *out_ty);
bool l_lower_qualified_call(Lowerer *l, const Expr *target, Text member, TypeExpr *const *targs, uint32_t tcnt, Expr *const *args, uint32_t acnt, Type exp, Span span, Place *out_p, Type *out_ty);
bool l_lower_call(Lowerer *l, Text callee, TypeExpr *const *targs, uint32_t tcnt, Expr *const *args, uint32_t acnt, Span span, Callee *out_target, Place **out_args, uint32_t *out_arg_cnt, Type *out_ret);
bool l_lower_call_args(Lowerer *l, const char *display, const Signature *sig, Expr *const *args, uint32_t acnt, Span span, Place **out_places, uint32_t *out_cnt);
void l_emit_call(Lowerer *l, Callee target, const Place *args, uint32_t acnt, bool has_dst, Place dst, Span span);
bool l_lower_fun_value(Lowerer *l, const Signature *sig, Type expected, Span span, Place *out_p, Type *out_ty);
Place l_begin_enum_ctor(Lowerer *l, uint32_t enum_id, uint32_t vidx);
bool l_lower_enum_ctor(Lowerer *l, Str type_name, uint32_t enum_id, Text member, Expr *const *args, uint32_t acnt, Type exp, Span span, Place *out_p, Type *out_ty);
bool l_lower_sys_call(Lowerer *l, Text callee, Expr *const *args, uint32_t acnt, Type expected, Span span, Place *out_p, Type *out_ty);

/* closure.c */
bool l_capture(Lowerer *l, Sym name, Local *out);
bool l_is_local(const Lowerer *l, Sym name);
bool l_lower_closure(Lowerer *l, const ClosureParam *params, uint32_t pcnt, const TypeExpr *ret, bool is_block, const Expr *body_expr, Stmt *const *body_stmts, uint32_t bcnt, Type expected, Span span, Place *out_p, Type *out_ty);
bool l_coerce_fun(Lowerer *l, Place place, Type actual, Type expected, Place *out_p, Type *out_ty);
bool l_lower_closure_heap(Lowerer *l, Expr *const *args, uint32_t acnt, Type expected, Span span, Place *out_p, Type *out_ty);
bool l_call_value(Lowerer *l, Place place, Type ty, Expr *const *args, uint32_t acnt, Type expected, Span span, Place *out_p, Type *out_ty);
bool l_value_callee(Lowerer *l, Place place, Type ty, Text name, Expr *const *args, uint32_t acnt, Span span, Callee *out_target, Place **out_args, uint32_t *out_arg_cnt, Type *out_ret);
bool l_index_local_place(Lowerer *l, Local local, Place index, Span span, Place *out_p, Type *out_ty);
bool l_index_local(Lowerer *l, Local local, Text index, Span span, Place *out_p, Type *out_ty);
bool l_lower_value_call(Lowerer *l, const Expr *callee, Expr *const *args, uint32_t acnt, Type expected, Span span, Place *out_p, Type *out_ty);

/* traits.c */
TypePattern *type_pattern_from_expr(Arena *meta, const TypeExpr *ty);
bool traits_standard_drop(const ModuleEnv *env, Str path);
bool traits_has_named(const CompileState *st, Str query);
typedef struct {
    Sym name;
    GenericArg arg;
} TraitBinding;
bool traits_find_impl_method(CompileState *st, bool has_filter, Str filter, Type target_ty, Sym method, uint32_t *out_impl, TraitBinding **out_binds, uint32_t *out_bind_cnt);
bool traits_find_destructor(CompileState *st, Type ty, uint32_t *out_impl, TraitBinding **out_binds, uint32_t *out_bind_cnt);
bool traits_monomorphize_method(CompileState *st, uint32_t impl_id, Sym method, Type self_ty, const TraitBinding *binds, uint32_t bind_cnt, Signature *out_sig);
void traits_register_impl(CompileState *st, ImplDef imp);

/* comptime.c */
bool ct_resolve_value_type(CompileState *st, ModuleId mod_id, const TypeExpr *ty, Type *out);
bool ct_resolve_return_type(CompileState *st, ModuleId mod_id, const TypeExpr *ty, Type *out);
bool ct_resolve_generic_args(CompileState *st, ModuleId mod_id, const bool *param_is_const, uint32_t param_count, TypeExpr *const *args, uint32_t arg_count, Str name, Span span, GenericArg **out_args);
bool ct_instantiate_type(CompileState *st, ModuleId mod_id, Text name, TypeExpr *const *args, uint32_t arg_count, Span span, Type *out);
bool ct_lay_out_struct_fields(CompileState *st, ModuleId mod_id, uint32_t sid, const StructFieldDecl *fields, uint32_t fcnt, bool is_c_layout);
bool ct_ensure_struct_laid_out(CompileState *st, uint32_t sid);
bool ct_ensure_enum_resolved(CompileState *st, uint32_t eid);
bool ct_ensure_type_laid_out(CompileState *st, Type ty);
bool ct_resolve_const(CompileState *st, ModuleId mod_id, Sym name, bool *found, Type *out_ty, const uint8_t **out_bytes, uint32_t *out_len);
bool ct_ensure_function_lowered(CompileState *st, FnId fn_id);
bool ct_eval_expr(CompileState *st, ModuleId mod_id, const Expr *expr, Type expected, Type *out_ty, Buf *out_bytes);
bool ct_eval_usize(CompileState *st, ModuleId mod_id, const Expr *expr, uint64_t *out);
bool ct_eval_int_u64(CompileState *st, ModuleId mod_id, const Expr *expr, IntType repr, uint64_t *out);

/* eval/eval.c */
typedef enum {
    EVAL_OK = 0,
    EVAL_TRAP,
    EVAL_IO_ERR,
    EVAL_EXIT
} EvalStatus;

EvalStatus eval_run_program(const Program *prog, int argc, const char *const *argv, FILE *out_fp, FILE *err_fp, uint8_t *out_exit_code, Diag *diag);
bool eval_comptime_function(Buf *rodata, const MirFunction *functions, uint32_t fn_count, FnId entry, Span span, Buf *out_ret, Diag *diag);

/* native/build.c */
bool native_parse_jobs(const char *s, uint32_t *out);
void native_set_jobs(uint32_t jobs);
void native_set_cc(const char *cc);
bool native_resolve_jobs(uint32_t *out, Diag *diag);
bool native_build(const Program *prog, const char *output_path, Diag *diag);

#endif /* SEED_CHECK_H */
