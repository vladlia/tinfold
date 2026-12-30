#ifndef SEED_LAYOUT_H
#define SEED_LAYOUT_H

#include "seed.h"
#include "tables.h"
#include "syntax/ast.h"

#define SLICE_WIDTH 24u
#define BUFFER_WIDTH 24u
#define PTR_WIDTH 16u
#define ANY_PTR_OFFSET 8u
#define ANY_WIDTH (ANY_PTR_OFFSET + PTR_WIDTH)
#define SEGMENT_DOT '\0'

typedef enum {
    TK_NONE = 0,
    TK_U8,
    TK_U16,
    TK_U32,
    TK_USIZE,
    TK_BOOL,
    TK_ANY,
    TK_VOID,
    TK_ERROR,
    TK_SLICE,
    TK_MUT_SLICE,
    TK_BUFFER,
    TK_OPTIONAL,
    TK_MUT_REF,
    TK_RESULT,
    TK_FUN,
    TK_ARRAY,
    TK_STRUCT,
    TK_ENUM
} TypeKind;

enum {
    TF_COMPLETE = 1u << 0,
    TF_TARGET_CACHED = 1u << 1
};

typedef struct {
    uint8_t kind;
    uint8_t flags;
    uint32_t payload; /* inner Type for unary wrappers, or index into structs/enums/errors/results/funs/arrays */
    uint32_t size;
    uint32_t align;
    uint32_t target_size;
    uint32_t target_align;
} TypeInfo;

typedef struct {
    Sym name;
    Type payload; /* TYPE_NONE if none */
    bool is_struct;
    uint64_t value;
} EnumVariantDef;

typedef struct {
    Sym name;
    Type self_ty;
    IntType repr;
    Type tag_type;
    uint32_t size;
    uint32_t align;
    uint32_t payload_offset;
    EnumVariantDef *variants;
    uint32_t variant_count;
    bool laid_out;
} EnumDef;

typedef struct {
    Sym name;
    Type ty;
    uint32_t offset;
    uint8_t bit_width, bit_shift;
} StructFieldDef;

typedef struct {
    Sym name;
    StructFieldDef *fields;
    uint32_t field_count;
    uint32_t size;
    uint32_t align;
    bool is_c_layout;
    bool laid_out;
    Type bit_word;
} StructDef;

typedef struct {
    Sym name;
    Sym *variants;
    uint32_t variant_count;
} ErrorDef;

typedef struct {
    FunFlavor flavor;
    Type *params;
    uint32_t param_count;
    Type ret;
} FunTypeDef;

typedef struct {
    Type elem;
    uint32_t len;
    uint32_t size;
    uint32_t align;
} ArrayDef;

typedef struct {
    Type ok;
    Type err;
    uint32_t payload_offset;
    uint32_t size;
    uint32_t align;
} ResultDef;

typedef struct {
    bool is_const;
    union {
        Type ty;
        uint64_t val;
    } u;
} GenericArg;

typedef struct {
    ModuleId module_id;
    uint32_t start;
    uint32_t end;
} SourceRef;

typedef struct {
    Sym namespace_sym;
    ModuleId module_id;
    bool *param_is_const;
    uint32_t param_count;
    SourceRef src;
} TypeTemplate;

typedef struct {
    Sym owner_ns;
    Str target;
} AliasEntry;

typedef struct {
    uint32_t template_id;
    GenericArg *args;
    uint32_t arg_count;
    Type result_ty;
} TypeInstance;

typedef struct {
    Sym param;
    Type ty;
} TypeParamBinding;

typedef struct {
    Sym param;
    Str *bounds;
    uint32_t bound_count;
} TypeParamBoundEntry;

typedef struct {
    TypeParamBinding *bindings;
    uint32_t binding_count;
    TypeParamBoundEntry *bounds;
    uint32_t bound_count;
} TypeParamFrame;

/* Generic structural hash table entry */
typedef struct {
    uint32_t hash;
    uint32_t val; /* 1-based or index+1; 0 = empty */
} IdxSlot;

VEC_DEF(TypeInfoVec, TypeInfo);
VEC_DEF(EnumDefVec, EnumDef);
VEC_DEF(StructDefVec, StructDef);
VEC_DEF(ErrorDefVec, ErrorDef);
VEC_DEF(FunTypeDefVec, FunTypeDef);
VEC_DEF(ArrayDefVec, ArrayDef);
VEC_DEF(ResultDefVec, ResultDef);
VEC_DEF(TypeTemplateVec, TypeTemplate);
VEC_DEF(AliasVec, AliasEntry);
VEC_DEF(TypeInstanceVec, TypeInstance);
VEC_DEF(TypeParamFrameVec, TypeParamFrame);

typedef struct {
    Arena *meta;
    Intern *intern;

    TypeInfoVec infos; /* 1-indexed by Type; index 0 is TYPE_NONE */
    EnumDefVec enums;
    StructDefVec structs;
    ErrorDefVec errors;
    FunTypeDefVec fun_types;
    ArrayDefVec arrays;
    ResultDefVec results;
    TypeTemplateVec templates;

    Sym cur_ns;
    U64Map imports;             /* pair_key(scope_ns, alias_sym) -> mod_ns */
    U64Map aliases_map;         /* dest_key_sym -> index into aliases */
    AliasVec aliases;

    U64Map by_name_scoped;      /* pair_key(ns_sym, name_sym) -> Type */
    U64Map by_name_bare;        /* name_sym -> Type */
    U64Map library_bare;        /* name_sym -> 1 if from std.* */

    U64Map tmpl_scoped;         /* pair_key(ns_sym, name_sym) -> tmpl_id */
    U64Map tmpl_bare;           /* name_sym -> tmpl_id */

    TypeInstanceVec instances;
    IdxSlot *instance_slots;
    uint32_t instance_slot_cap;
    U64Map instance_origin;     /* Type -> index into instances */

    /* Type interning tables */
    U64Map unary_intern;        /* pair_key(kind, inner_ty) -> Type */
    U64Map result_intern;       /* pair_key(ok, err) -> Type */
    U64Map array_intern;        /* pair_key(elem, len) -> Type */

    IdxSlot *fun_slots;
    uint32_t fun_slot_cap;

    Type *tuple_types;          /* indices of tuple Type IDs */
    uint32_t tuple_count;
    uint32_t tuple_cap;
    IdxSlot *tuple_slots;
    uint32_t tuple_slot_cap;

    U64Map any_tags;            /* Type -> tag (u32, cast to u64) */
    uint32_t next_any_tag;

    TypeParamFrameVec param_stack;
} TypeTable;

void types_init(TypeTable *tt, Arena *meta, Intern *intern);
void types_free(TypeTable *tt);

/* Path / namespace utilities */
Sym types_module_name(TypeTable *tt, Str relative);
Sym types_path_key_sym(TypeTable *tt, Str path);
Str types_path_key_buf(Str path, Buf *tmp);

static inline bool type_is_integer(Type ty) {
    return ty == TY_U8 || ty == TY_U16 || ty == TY_U32 || ty == TY_USIZE;
}

static inline bool type_to_int_type(Type ty, IntType *out) {
    switch (ty) {
        case TY_U8: *out = INT_U8; return true;
        case TY_U16: *out = INT_U16; return true;
        case TY_U32: *out = INT_U32; return true;
        case TY_USIZE: *out = INT_USIZE; return true;
        default: return false;
    }
}

static inline TypeKind type_kind(const TypeTable *tt, Type ty) {
    return (TypeKind)tt->infos.data[ty].kind;
}

static inline Type type_inner(const TypeTable *tt, Type ty) {
    return (Type)tt->infos.data[ty].payload;
}

static inline uint32_t type_payload(const TypeTable *tt, Type ty) {
    return tt->infos.data[ty].payload;
}

static inline Type type_unwrap_optional(const TypeTable *tt, Type ty) {
    return type_kind(tt, ty) == TK_OPTIONAL ? type_inner(tt, ty) : TYPE_NONE;
}

void types_register_name(TypeTable *tt, Sym name, Type ty);
void types_register_alias(TypeTable *tt, Str dest_spelling, Str target_spelling);
void types_register_import(TypeTable *tt, Sym scope_ns, Sym alias, Sym target_ns);

bool types_function_path(TypeTable *tt, Str spelling, Sym *out_mod_ns, Sym *out_member, bool *out_aliased);
Type types_primitive(TypeTable *tt, Str spelling);
Type types_named(TypeTable *tt, Str spelling);
bool types_resolve_template(TypeTable *tt, Str spelling, uint32_t *out_id);

Type types_type_param(const TypeTable *tt, Sym name);
const TypeParamBoundEntry *types_type_param_bounds(const TypeTable *tt, Sym name);
void types_push_params(TypeTable *tt, TypeParamBinding *b, uint32_t bc, TypeParamBoundEntry *bnds, uint32_t bndc);
void types_pop_params(TypeTable *tt);

uint32_t types_add_template(TypeTable *tt, Sym name, const bool *param_is_const, uint32_t param_count, SourceRef src);
Type types_find_instance(const TypeTable *tt, uint32_t tmpl_id, const GenericArg *args, uint32_t arg_count);
void types_insert_instance(TypeTable *tt, uint32_t tmpl_id, const GenericArg *args, uint32_t arg_count, Type inst_ty);
const TypeInstance *types_get_origin(const TypeTable *tt, Type ty);

Type types_new_struct(TypeTable *tt, Sym name);
Type types_add_struct(TypeTable *tt, Sym name);
void types_finish_struct_layout(TypeTable *tt, uint32_t struct_id, const Sym *fnames, const Type *ftys, uint32_t count, bool is_c_layout);

Type types_new_enum_shell(TypeTable *tt, Sym name);
Type types_add_error(TypeTable *tt, Sym name, const Sym *variants, uint32_t count);

Type types_intern_slice(TypeTable *tt, Type elem);
Type types_intern_mut_slice(TypeTable *tt, Type elem);
Type types_intern_buffer(TypeTable *tt, Type elem);
Type types_intern_optional(TypeTable *tt, Type inner);
Type types_intern_mut_ref(TypeTable *tt, Type inner);
Type types_intern_fun(TypeTable *tt, FunFlavor flavor, const Type *params, uint32_t param_count, Type ret);
Type types_intern_array(TypeTable *tt, Type elem, uint32_t len);
Type types_intern_tuple(TypeTable *tt, const Type *elems, uint32_t count);
Type types_intern_result(TypeTable *tt, Type ok, Type err);

uint64_t types_any_tag(TypeTable *tt, Type ty);
uint32_t types_width(const TypeTable *tt, Type ty);
uint32_t types_align(const TypeTable *tt, Type ty);
uint32_t types_payload_offset(const TypeTable *tt, Type ty);
uint32_t types_target_size(TypeTable *tt, Type ty);
uint32_t types_target_align(TypeTable *tt, Type ty);

int32_t struct_find_field(const StructDef *def, Sym name);
int32_t enum_find_variant(const EnumDef *def, Sym name);
int32_t error_find_variant(const ErrorDef *def, Sym name);

void types_format_name(const TypeTable *tt, Type ty, Buf *out);
const char *types_name_cstr(const TypeTable *tt, Type ty, Buf *tmp);
Sym types_instance_name(TypeTable *tt, Str base_name, const GenericArg *args, uint32_t arg_count);

#endif /* SEED_LAYOUT_H */
