#ifndef SEED_AST_H
#define SEED_AST_H

#include "../seed.h"
#include "../tables.h"

typedef enum {
    TOK_FUN = 0,
    TOK_TYPE,
    TOK_IMPORT_KW,
    TOK_PUB,
    TOK_RETURN,
    TOK_LET,
    TOK_IMPL,
    TOK_TRAIT,
    TOK_FOR,
    TOK_IN,
    TOK_IF,
    TOK_ELSE,
    TOK_IS,
    TOK_OR,
    TOK_MATCH,
    TOK_ENUM,
    TOK_STRUCT,
    TOK_ERROR,
    TOK_DEFER,
    TOK_WITH,
    TOK_BREAK,
    TOK_CONTINUE,
    TOK_COMPTIME,
    TOK_NONE_LIT,
    TOK_TRUE,
    TOK_FALSE,
    TOK_IMPORT,
    TOK_CAST,
    TOK_AT_INTERNALS,
    TOK_AT_INTERNAL,
    TOK_AT_INLINE,
    TOK_AT_COLD,
    TOK_AT_CLAYOUT,
    TOK_HAS_FEATURE,
    TOK_INTRINSIC,
    TOK_IDENT,
    TOK_INTEGER,
    TOK_BYTE_LIT,
    TOK_CHAR_LIT,
    TOK_STRING,
    TOK_ARROW,
    TOK_COLON_EQ,
    TOK_DOT_DOT,
    TOK_DOT_DOT_EQ,
    TOK_EQ_EQ,
    TOK_BANG_EQ,
    TOK_LESS_EQ,
    TOK_GREATER_EQ,
    TOK_SHL,
    TOK_SHR,
    TOK_AND_AND,
    TOK_OR_OR,
    TOK_PIPE,
    TOK_CARET,
    TOK_EQ,
    TOK_LESS,
    TOK_GREATER,
    TOK_BANG,
    TOK_QUESTION,
    TOK_COLON,
    TOK_COMMA,
    TOK_SEMI,
    TOK_DOT,
    TOK_AMP,
    TOK_PLUS,
    TOK_MINUS,
    TOK_STAR,
    TOK_SLASH,
    TOK_PERCENT,
    TOK_LPAREN,
    TOK_RPAREN,
    TOK_LBRACE,
    TOK_RBRACE,
    TOK_LBRACKET,
    TOK_RBRACKET,
    TOK_EOF
} TokenKind;

typedef struct {
    TokenKind kind;
    Span span;
} Token;

typedef struct {
    const char *source;
    uint32_t len;
    uint32_t offset;
} Lexer;

const char *tok_desc(TokenKind k);
bool lexer_next(Lexer *lx, Token *out, Diag *diag);
Str lexer_string_text(Str spelling);
uint8_t lexer_decode_byte(Str spelling);
uint32_t lexer_decode_char(Str spelling);
void lexer_decode_string(Str contents, Buf *out);

/* AST Types */
typedef enum {
    FUN_PLAIN = 0,
    FUN_REF = 1,
    FUN_HEAP = 2
} FunFlavor;

typedef struct TypeExpr TypeExpr;
typedef struct Expr Expr;
typedef struct Stmt Stmt;
typedef struct MatchPat MatchPat;

typedef struct {
    Text name;
    bool is_const;
} GenericParam;

typedef struct {
    Str param_name;
    Str *bounds;
    uint32_t bound_count;
} TypeParamBound;

typedef struct {
    Text name;
    TypeExpr *ty; /* NULL if omitted */
} ClosureParam;

typedef struct {
    Text name;
    TypeExpr *ty;
} Parameter;

typedef struct {
    Text name;
    TypeExpr *ty;
    uint8_t bit_width;
} StructFieldDecl;

typedef struct {
    Text name;
    StructFieldDecl *fields;
    uint32_t field_count;
    TypeExpr *payload; /* NULL if none */
    Expr *value;       /* NULL if none */
} EnumVariantDecl;

typedef struct {
    Text name;
    Span span;
} ImplMethod;

typedef enum {
    TE_NAMED = 0,
    TE_FUN,
    TE_GENERIC,
    TE_OPTIONAL,
    TE_MUT_REF,
    TE_BORROWED_SLICE,
    TE_MUT_SLICE,
    TE_VEC_BUFFER,
    TE_RESULT,
    TE_ARRAY,
    TE_TUPLE,
    TE_CONST_ARG
} TypeExprKind;

struct TypeExpr {
    TypeExprKind kind;
    Span span;
    union {
        Text named;
        struct {
            FunFlavor flavor;
            TypeExpr **params;
            uint32_t param_count;
            TypeExpr *ret; /* NULL if void */
        } fun;
        struct {
            Text name;
            TypeExpr **args;
            uint32_t arg_count;
        } generic;
        TypeExpr *inner; /* OPTIONAL, MUT_REF, BORROWED_SLICE, MUT_SLICE, VEC_BUFFER */
        struct {
            TypeExpr *ok;
            TypeExpr *err;
        } result;
        struct {
            TypeExpr *elem;
            Expr *len;
        } array;
        struct {
            TypeExpr **elems;
            uint32_t count;
        } tuple;
        Expr *const_arg;
    } u;
};

typedef enum {
    EB_ADD = 0,
    EB_SUB,
    EB_MUL,
    EB_DIV,
    EB_REM,
    EB_BITAND,
    EB_BITXOR,
    EB_BITOR,
    EB_SHL,
    EB_SHR,
    EB_EQ,
    EB_NE,
    EB_LT,
    EB_LE,
    EB_GT,
    EB_GE,
    EB_AND,
    EB_OR
} ExprBinOp;

typedef struct {
    Text name;
    Expr *value;
} FieldInit;

typedef struct {
    Text field;
    Text binding;
} NamePair;

typedef enum {
    EX_INT = 0,
    EX_BYTE,
    EX_CHAR,
    EX_TUPLE,
    EX_BOOL,
    EX_NONE,
    EX_STRING,
    EX_VAR,
    EX_STRUCT_INIT,
    EX_NOT,
    EX_DEREF,
    EX_BORROW,
    EX_BORROW_MUT,
    EX_BORROW_FIELD,
    EX_BORROW_INDEX,
    EX_MUST,
    EX_TRY,
    EX_CAST,
    EX_FIELD,
    EX_QUAL_CALL,
    EX_INDEX,
    EX_SLICE,
    EX_BINARY,
    EX_OR_BLOCK,
    EX_OR_VALUE,
    EX_IS,
    EX_CALL,
    EX_ARRAY_LIT,
    EX_CLOSURE,
    EX_VALUE_CALL,
    EX_ARRAY_REPEAT,
    EX_COMPTIME
} ExprKind;

struct Expr {
    ExprKind kind;
    Span span;
    union {
        Text text; /* INT, STRING, VAR, BORROW, BORROW_MUT */
        uint8_t byte_val;
        uint32_t char_val;
        bool bool_val;
        struct {
            Expr **elems;
            uint32_t count;
            TypeExpr *annotation;
        } list; /* TUPLE, ARRAY_LIT */
        struct {
            Text name;
            TypeExpr **type_args;
            uint32_t type_arg_count;
            FieldInit *fields;
            uint32_t field_count;
        } struct_init;
        Expr *unary; /* NOT, DEREF, MUST, TRY, COMPTIME */
        struct {
            Text base;
            Text field;
            bool is_mut;
        } borrow_field;
        struct {
            Expr *target;
            Expr *index;
            bool is_mut;
        } borrow_index;
        struct {
            TypeExpr *ty;
            Expr *value;
        } cast;
        struct {
            Expr *target;
            Text field;
        } field;
        struct {
            Expr *target;
            Text member;
            TypeExpr **type_args;
            uint32_t type_arg_count;
            Expr **args;
            uint32_t arg_count;
        } qual_call;
        struct {
            Expr *target;
            Expr *index;
        } index;
        struct {
            Expr *target;
            Expr *start; /* NULL if omitted */
            Expr *end;   /* NULL if omitted */
            bool is_mut;
        } slice;
        struct {
            ExprBinOp op;
            Expr *left;
            Expr *right;
        } binary;
        struct {
            Expr *expr;
            bool has_binding;
            Text binding;
            Stmt **stmts;
            uint32_t stmt_count;
        } or_block;
        struct {
            Expr *expr;
            bool has_binding;
            Text binding;
            Expr *fallback;
        } or_value;
        struct {
            Expr *scrutinee;
            MatchPat *pats;
            uint32_t pat_count;
        } is_expr;
        struct {
            Text callee;
            TypeExpr **type_args;
            uint32_t type_arg_count;
            Expr **args;
            uint32_t arg_count;
        } call;
        struct {
            ClosureParam *params;
            uint32_t param_count;
            TypeExpr *ret; /* NULL if omitted */
            bool is_block;
            Expr *body_expr;
            Stmt **body_stmts;
            uint32_t body_stmt_count;
        } closure;
        struct {
            Expr *callee;
            Expr **args;
            uint32_t arg_count;
        } value_call;
        struct {
            Expr *value;
            Expr *len;
            TypeExpr *annotation;
        } array_repeat;
    } u;
};

typedef enum {
    PAT_LIT_INT = 0,
    PAT_LIT_BYTE,
    PAT_LIT_CHAR,
    PAT_LIT_BOOL
} PatLitKind;

typedef struct {
    PatLitKind kind;
    Span span;
    union {
        Text text;
        uint8_t byte_val;
        uint32_t char_val;
        bool bool_val;
    } u;
} PatLiteral;

typedef enum {
    MP_WILDCARD = 0,
    MP_VARIANT,
    MP_TYPE,
    MP_LITERAL,
    MP_RANGE
} MatchPatKind;

struct MatchPat {
    MatchPatKind kind;
    Span span;
    union {
        struct {
            Text variant_name;
            NamePair *fields;
            uint32_t field_count;
            bool has_binding;
            Text binding;
        } variant;
        struct {
            TypeExpr *ty;
            bool has_binding;
            Text binding;
        } ty;
        PatLiteral lit;
        struct {
            PatLiteral lo;
            PatLiteral hi;
            bool inclusive;
        } range;
    } u;
};

typedef struct {
    MatchPat *pats;
    uint32_t pat_count;
    Stmt **body;
    uint32_t body_count;
    Span span;
} MatchArm;

typedef enum {
    ST_COMPTIME_IF = 0,
    ST_COMPTIME_FOR,
    ST_LOCAL,
    ST_ASSIGN,
    ST_DEREF_ASSIGN,
    ST_FIELD_ASSIGN,
    ST_INDEX_ASSIGN,
    ST_CALL,
    ST_EXPR,
    ST_IF,
    ST_IF_LET,
    ST_DEFER,
    ST_BLOCK,
    ST_DESTRUCTURE,
    ST_FOR_RANGE,
    ST_FOR_WHILE,
    ST_MATCH,
    ST_RETURN,
    ST_BREAK,
    ST_CONTINUE
} StmtKind;

struct Stmt {
    StmtKind kind;
    Span span;
    union {
        struct {
            Expr *cond;
            Stmt **then_body;
            uint32_t then_count;
            bool has_else;
            Stmt **else_body;
            uint32_t else_count;
        } if_stmt; /* IF, COMPTIME_IF */
        struct {
            bool has_index;
            Text index;
            Text var;
            bool is_range;
            bool inclusive;
            Expr *start; /* or seq if !is_range */
            Expr *end;   /* if is_range */
            Stmt **body;
            uint32_t body_count;
        } comptime_for;
        struct {
            Text name;
            TypeExpr *ty; /* NULL if inferred */
            Expr *value;
        } local;
        struct {
            Text name;
            Expr *value;
        } assign; /* ASSIGN, DEREF_ASSIGN */
        struct {
            Text target;
            Text field;
            Expr *value;
        } field_assign;
        struct {
            Expr *target;
            Expr *index;
            Expr *value;
        } index_assign;
        struct {
            Text callee;
            TypeExpr **type_args;
            uint32_t type_arg_count;
            Expr **args;
            uint32_t arg_count;
        } call;
        Expr *expr;
        struct {
            Text name;
            Expr *value;
            Stmt **then_body;
            uint32_t then_count;
            bool has_else;
            Stmt **else_body;
            uint32_t else_count;
        } if_let;
        Stmt *defer_stmt;
        struct {
            Stmt **stmts;
            uint32_t count;
        } block;
        struct {
            Text owner;
            NamePair *fields;
            uint32_t field_count;
        } destructure;
        struct {
            Text var;
            Expr *start;
            Expr *end;
            Stmt **body;
            uint32_t body_count;
        } for_range;
        struct {
            Expr *cond;
            Stmt **body;
            uint32_t body_count;
        } for_while;
        struct {
            Expr *scrutinee;
            MatchArm *arms;
            uint32_t arm_count;
        } match_stmt;
        Expr *ret_value; /* NULL if bare return */
    } u;
};

typedef enum {
    DECL_TRAIT = 0,
    DECL_NAMESPACE,
    DECL_ALIAS,
    DECL_IMPORT,
    DECL_CONST,
    DECL_IMPL,
    DECL_ENUM,
    DECL_STRUCT,
    DECL_ERROR,
    DECL_FUNCTION
} DeclKind;

typedef struct {
    DeclKind kind;
    Span span;
    union {
        Text trait_name;
        Text ns_name;
        struct {
            Text dest;
            Text target;
        } alias;
        struct {
            Text alias;
            Text path;
        } import_decl;
        struct {
            Text name;
            TypeExpr *ty;
            Expr *value;
        } const_decl;
        struct {
            GenericParam *type_params;
            uint32_t type_param_count;
            TypeParamBound *bounds;
            uint32_t bound_count;
            Text trait_name;
            TypeExpr *target_type;
            ImplMethod *methods;
            uint32_t method_count;
        } impl_decl;
        struct {
            Text name;
            GenericParam *type_params;
            uint32_t type_param_count;
            TypeExpr *repr; /* NULL if default */
            EnumVariantDecl *variants;
            uint32_t variant_count;
        } enum_decl;
        struct {
            Text name;
            GenericParam *type_params;
            uint32_t type_param_count;
            StructFieldDecl *fields;
            uint32_t field_count;
            bool is_c_layout;
            TypeExpr *bit_word;
        } struct_decl;
        struct {
            Text name;
            Text *variants;
            uint32_t variant_count;
        } error_decl;
        struct {
            bool is_pub;
            Text name;
            GenericParam *type_params;
            uint32_t type_param_count;
            TypeParamBound *bounds;
            uint32_t bound_count;
            Parameter *params;
            uint32_t param_count;
            TypeExpr *return_type; /* NULL if void */
            Stmt **body;
            uint32_t body_count;
        } fn_decl;
    } u;
} Decl;

typedef struct {
    Decl *items;
    uint32_t count;
} DeclList;

/* Parser internal state (shared across parser.c, stmt.c, expr.c) */
typedef struct {
    Lexer lexer;
    Token current;
    bool has_peeked;
    Token peeked;
} ParserSave;

typedef struct {
    Arena *arena;
    Diag *diag;
    Lexer lexer;
    Token current;
    bool has_peeked;
    Token peeked;
    bool allow_struct_literal;
    bool bodies;
} Parser;

/* Public parse entry points */
bool parse_source(Arena *arena, Str source, bool bodies, DeclList *out, Diag *diag);

/* Internal parser helpers */
static inline ParserSave parser_save(const Parser *p) {
    ParserSave s = {p->lexer, p->current, p->has_peeked, p->peeked};
    return s;
}

static inline void parser_restore(Parser *p, ParserSave s) {
    p->lexer = s.lexer;
    p->current = s.current;
    p->has_peeked = s.has_peeked;
    p->peeked = s.peeked;
}

bool p_expect(Parser *p, TokenKind expected, Token *out);
bool p_text(Parser *p, TokenKind kind, Text *out);
bool p_peek_kind(Parser *p, TokenKind *out);
bool p_unexpected(Parser *p, const char *expected);
bool p_has_word(const Parser *p, const char *word);
bool p_at_wildcard(const Parser *p);
bool p_name_path(Parser *p, Text *out);
bool p_feature_query(Parser *p, bool *out);
TypeExpr *p_type_expr(Parser *p);
bool p_try_type_args_before(Parser *p, TokenKind follow, TypeExpr ***out_args, uint32_t *out_count);
bool p_try_type_args_before_call(Parser *p, TypeExpr ***out_args, uint32_t *out_count);

/* stmt.c */
bool p_block(Parser *p, Stmt ***out_stmts, uint32_t *out_count);
Stmt *p_statement(Parser *p);
bool p_parse_match_pats(Parser *p, bool allow_fields, MatchPat **out_pats, uint32_t *out_count);
Expr *p_finish_fallible_tail(Parser *p, Expr *expr);

/* expr.c */
bool p_arguments(Parser *p, Expr ***out_args, uint32_t *out_count, uint32_t *out_end);
Expr *p_expr(Parser *p);
Expr *p_expr_no_struct(Parser *p);
Expr *p_or_tail(Parser *p, Expr *expr, bool allow_value);
Expr *p_closure(Parser *p);

/* Stack-backed small list helper that copies into Arena on finish */
#define SLIST_DECL(T, name, N) \
    T name##_inl[N];           \
    T *name##_buf = name##_inl;\
    uint32_t name##_len = 0;   \
    uint32_t name##_cap = (N)

#define SLIST_PUSH(name, val) do { \
    if (name##_len >= name##_cap) { \
        uint32_t _nc = name##_cap * 2u; \
        void *_np = (name##_buf == name##_inl) \
            ? memcpy(xmalloc((size_t)_nc * sizeof(*name##_buf)), name##_inl, (size_t)name##_len * sizeof(*name##_buf)) \
            : xrealloc(name##_buf, (size_t)_nc * sizeof(*name##_buf)); \
        name##_buf = _np; \
        name##_cap = _nc; \
    } \
    name##_buf[name##_len++] = (val); \
} while (0)

#define SLIST_FREE(name) do { \
    if (name##_buf != name##_inl) free(name##_buf); \
} while (0)

#define SLIST_TO_ARENA(arena, T, name, dst_ptr, dst_len) do { \
    (dst_len) = name##_len; \
    if (name##_len > 0) { \
        (dst_ptr) = ARENA_ARR_RAW((arena), T, name##_len); \
        memcpy((dst_ptr), name##_buf, (size_t)name##_len * sizeof(T)); \
    } else { \
        (dst_ptr) = NULL; \
    } \
    SLIST_FREE(name); \
} while (0)

#endif /* SEED_AST_H */
