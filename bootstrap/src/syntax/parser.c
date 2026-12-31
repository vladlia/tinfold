#include "ast.h"

bool p_unexpected(Parser *p, const char *expected) {
    diag_set(p->diag, "PARSE_EXPECTED_TOKEN", p->current.span,
             "expected %s, found %s", expected, tok_desc(p->current.kind));
    return false;
}

bool p_expect(Parser *p, TokenKind expected, Token *out) {
    Token tok = p->current;
    if (tok.kind != expected) {
        return p_unexpected(p, tok_desc(expected));
    }
    if (p->has_peeked) {
        p->current = p->peeked;
        p->has_peeked = false;
    } else {
        if (!lexer_next(&p->lexer, &p->current, p->diag)) return false;
    }
    if (out) *out = tok;
    return true;
}

bool p_text(Parser *p, TokenKind kind, Text *out) {
    Token tok;
    if (!p_expect(p, kind, &tok)) return false;
    out->text = str_slice(p->lexer.source, tok.span.start, tok.span.end);
    out->span = tok.span;
    return true;
}

bool p_peek_kind(Parser *p, TokenKind *out) {
    if (!p->has_peeked) {
        if (!lexer_next(&p->lexer, &p->peeked, p->diag)) return false;
        p->has_peeked = true;
    }
    *out = p->peeked.kind;
    return true;
}

bool p_has_word(const Parser *p, const char *word) {
    if (p->current.kind != TOK_IDENT) return false;
    Str s = str_slice(p->lexer.source, p->current.span.start, p->current.span.end);
    return str_eq_cstr(s, word);
}

bool p_at_wildcard(const Parser *p) {
    return p_has_word(p, "_");
}

bool p_name_path(Parser *p, Text *out) {
    uint32_t start = p->current.span.start;
    if (p->current.kind == TOK_DOT) {
        if (!p_expect(p, TOK_DOT, NULL)) return false;
    }
    Token t;
    if (!p_expect(p, TOK_IDENT, &t)) return false;
    uint32_t end = t.span.end;
    while (p->current.kind == TOK_DOT) {
        if (!p_expect(p, TOK_DOT, NULL)) return false;
        if (!p_expect(p, TOK_IDENT, &t)) return false;
        end = t.span.end;
    }
    out->text = str_slice(p->lexer.source, start, end);
    out->span = (Span){start, end};
    return true;
}

bool p_feature_query(Parser *p, bool *out) {
    if (!p_expect(p, TOK_HAS_FEATURE, NULL)) return false;
    if (!p_expect(p, TOK_LPAREN, NULL)) return false;
    Text raw;
    if (!p_text(p, TOK_STRING, &raw)) return false;
    if (!p_expect(p, TOK_RPAREN, NULL)) return false;
    Str inner = {raw.text.ptr + 1, raw.text.len >= 2 ? raw.text.len - 2 : 0};
    *out = tables_has_feature(inner);
    return true;
}

static bool skip_braced_tokens(Parser *p) {
    if (!p_expect(p, TOK_LBRACE, NULL)) return false;
    uint32_t depth = 1;
    while (depth > 0) {
        if (p->current.kind == TOK_LBRACE) depth++;
        else if (p->current.kind == TOK_RBRACE) depth--;
        else if (p->current.kind == TOK_EOF) return p_unexpected(p, "`}`");
        if (!p_expect(p, p->current.kind, NULL)) return false;
    }
    return true;
}

static bool skip_trait_body(Parser *p) {
    while (p->current.kind != TOK_LBRACE && p->current.kind != TOK_EOF) {
        if (!p_expect(p, p->current.kind, NULL)) return false;
    }
    return skip_braced_tokens(p);
}

static bool storage_names(Parser *p, uint32_t *out_end) {
    if (!p_expect(p, TOK_LESS, NULL)) return false;
    for (;;) {
        Text dummy;
        if (!p_text(p, TOK_IDENT, &dummy)) return false;
        if (p->current.kind == TOK_EQ) {
            if (!p_expect(p, TOK_EQ, NULL)) return false;
            if (!p_text(p, TOK_IDENT, &dummy)) return false;
        }
        if (p->current.kind != TOK_COMMA) break;
        if (!p_expect(p, TOK_COMMA, NULL)) return false;
        if (p->current.kind == TOK_GREATER) break;
    }
    Token gt;
    if (!p_expect(p, TOK_GREATER, &gt)) return false;
    if (out_end) *out_end = gt.span.end;
    return true;
}

static bool skip_loan_tag(Parser *p) {
    if (p->current.kind == TOK_LESS) {
        Text dummy;
        if (!p_expect(p, TOK_LESS, NULL)) return false;
        if (!p_text(p, TOK_IDENT, &dummy)) return false;
        if (!p_expect(p, TOK_GREATER, NULL)) return false;
    }
    return true;
}

static TypeExpr *p_generic_arg(Parser *p) {
    ParserSave saved = parser_save(p);
    if (p->current.kind != TOK_INTEGER && p->current.kind != TOK_BYTE_LIT &&
        p->current.kind != TOK_LPAREN && p->current.kind != TOK_COMPTIME) {
        Diag tmp = {0};
        Diag *old_diag = p->diag;
        p->diag = &tmp;
        TypeExpr *ty = p_type_expr(p);
        p->diag = old_diag;
        if (ty && (p->current.kind == TOK_COMMA || p->current.kind == TOK_RBRACKET)) {
            return ty;
        }
        parser_restore(p, saved);
    }
    Expr *e = p_expr(p);
    if (!e) return NULL;
    TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
    te->kind = TE_CONST_ARG;
    te->span = e->span;
    te->u.const_arg = e;
    return te;
}

static bool p_bracketed_type_args(Parser *p, TypeExpr ***out_args, uint32_t *out_count, uint32_t *out_end) {
    if (!p_expect(p, TOK_LBRACKET, NULL)) return false;
    SLIST_DECL(TypeExpr *, args, 8);
    if (p->current.kind != TOK_RBRACKET) {
        for (;;) {
            TypeExpr *arg = p_generic_arg(p);
            if (!arg) { SLIST_FREE(args); return false; }
            SLIST_PUSH(args, arg);
            if (p->current.kind != TOK_COMMA) break;
            if (!p_expect(p, TOK_COMMA, NULL)) { SLIST_FREE(args); return false; }
        }
    }
    Token rb;
    if (!p_expect(p, TOK_RBRACKET, &rb)) { SLIST_FREE(args); return false; }
    SLIST_TO_ARENA(p->arena, TypeExpr *, args, *out_args, *out_count);
    if (out_end) *out_end = rb.span.end;
    return true;
}

bool p_try_type_args_before(Parser *p, TokenKind follow, TypeExpr ***out_args, uint32_t *out_count) {
    *out_args = NULL;
    *out_count = 0;
    if (p->current.kind != TOK_LBRACKET) return false;
    ParserSave saved = parser_save(p);
    Diag tmp = {0};
    Diag *old_diag = p->diag;
    p->diag = &tmp;
    TypeExpr **args = NULL;
    uint32_t count = 0;
    bool ok = p_bracketed_type_args(p, &args, &count, NULL) && p->current.kind == follow;
    p->diag = old_diag;
    if (ok) {
        *out_args = args;
        *out_count = count;
        return true;
    }
    parser_restore(p, saved);
    return false;
}

bool p_try_type_args_before_call(Parser *p, TypeExpr ***out_args, uint32_t *out_count) {
    return p_try_type_args_before(p, TOK_LPAREN, out_args, out_count);
}

static TypeExpr *p_fun_type_rest(Parser *p, uint32_t start, FunFlavor flavor) {
    if (p->current.kind == TOK_LESS) {
        Text dummy;
        if (!p_expect(p, TOK_LESS, NULL)) return NULL;
        if (!p_text(p, TOK_IDENT, &dummy)) return NULL;
        if (!p_expect(p, TOK_GREATER, NULL)) return NULL;
        flavor = FUN_HEAP;
    }
    if (!p_expect(p, TOK_LPAREN, NULL)) return NULL;
    SLIST_DECL(TypeExpr *, params, 8);
    while (p->current.kind != TOK_RPAREN) {
        TypeExpr *pt = p_type_expr(p);
        if (!pt) { SLIST_FREE(params); return NULL; }
        SLIST_PUSH(params, pt);
        if (p->current.kind != TOK_COMMA) break;
        if (!p_expect(p, TOK_COMMA, NULL)) { SLIST_FREE(params); return NULL; }
    }
    Token rp;
    if (!p_expect(p, TOK_RPAREN, &rp)) { SLIST_FREE(params); return NULL; }
    uint32_t end = rp.span.end;
    TypeExpr *ret = NULL;
    if (p->current.kind == TOK_ARROW) {
        if (!p_expect(p, TOK_ARROW, NULL)) { SLIST_FREE(params); return NULL; }
        ret = p_type_expr(p);
        if (!ret) { SLIST_FREE(params); return NULL; }
        end = ret->span.end;
    }
    TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
    te->kind = TE_FUN;
    te->span = (Span){start, end};
    te->u.fun.flavor = flavor;
    SLIST_TO_ARENA(p->arena, TypeExpr *, params, te->u.fun.params, te->u.fun.param_count);
    te->u.fun.ret = ret;
    return te;
}

static TypeExpr *p_base_type_expr(Parser *p);

static TypeExpr *p_ref_type_expr(Parser *p) {
    Token amp;
    if (!p_expect(p, TOK_AMP, &amp)) return NULL;
    uint32_t start = amp.span.start;
    if (p->current.kind == TOK_FUN) {
        if (!p_expect(p, TOK_FUN, NULL)) return NULL;
        return p_fun_type_rest(p, start, FUN_REF);
    }
    bool is_mut = false;
    if (p->current.kind == TOK_BANG) {
        if (!p_expect(p, TOK_BANG, NULL)) return NULL;
        is_mut = true;
    }
    if (!skip_loan_tag(p)) return NULL;
    ParserSave saved = parser_save(p);
    bool is_slice = false;
    if (p->current.kind == TOK_IDENT || p->current.kind == TOK_DOT) {
        Text container;
        if (!p_name_path(p, &container)) return NULL;
        if (!is_mut && str_eq_cstr(container.text, NAME_STR_TYPE)) {
            Span sp = {start, container.span.end};
            TypeExpr *byte_te = ARENA_NEW(p->arena, TypeExpr);
            byte_te->kind = TE_NAMED;
            byte_te->span = sp;
            byte_te->u.named = (Text){str_from_cstr(NAME_BYTE_TYPE), sp};
            TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
            te->kind = TE_BORROWED_SLICE;
            te->span = sp;
            te->u.inner = byte_te;
            return te;
        }
        is_slice = str_eq_cstr(tables_builtin_name(container.text), NAME_SLICE_TYPE) &&
                   p->current.kind == TOK_LBRACKET;
    }
    if (!is_slice) {
        parser_restore(p, saved);
        TypeExpr *inner = p_base_type_expr(p);
        if (!inner) return NULL;
        TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
        te->kind = TE_MUT_REF;
        te->span = (Span){start, inner->span.end};
        te->u.inner = inner;
        return te;
    }
    if (!p_expect(p, TOK_LBRACKET, NULL)) return NULL;
    TypeExpr *elem = p_base_type_expr(p);
    if (!elem) return NULL;
    Token rb;
    if (!p_expect(p, TOK_RBRACKET, &rb)) return NULL;
    TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
    te->kind = is_mut ? TE_MUT_SLICE : TE_BORROWED_SLICE;
    te->span = (Span){start, rb.span.end};
    te->u.inner = elem;
    return te;
}

static TypeExpr *p_base_type_expr(Parser *p) {
    switch (p->current.kind) {
        case TOK_LPAREN: {
            Token lp;
            if (!p_expect(p, TOK_LPAREN, &lp)) return NULL;
            TypeExpr *inner = p_type_expr(p);
            if (!inner) return NULL;
            if (p->current.kind != TOK_COMMA) {
                if (!p_expect(p, TOK_RPAREN, NULL)) return NULL;
                return inner;
            }
            SLIST_DECL(TypeExpr *, elems, 8);
            SLIST_PUSH(elems, inner);
            while (p->current.kind == TOK_COMMA) {
                if (!p_expect(p, TOK_COMMA, NULL)) { SLIST_FREE(elems); return NULL; }
                if (p->current.kind != TOK_RPAREN) {
                    TypeExpr *e = p_type_expr(p);
                    if (!e) { SLIST_FREE(elems); return NULL; }
                    SLIST_PUSH(elems, e);
                }
            }
            Token rp;
            if (!p_expect(p, TOK_RPAREN, &rp)) { SLIST_FREE(elems); return NULL; }
            TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
            te->kind = TE_TUPLE;
            te->span = (Span){lp.span.start, rp.span.end};
            SLIST_TO_ARENA(p->arena, TypeExpr *, elems, te->u.tuple.elems, te->u.tuple.count);
            return te;
        }
        case TOK_QUESTION: {
            Token q;
            if (!p_expect(p, TOK_QUESTION, &q)) return NULL;
            TypeExpr *inner = p_base_type_expr(p);
            if (!inner) return NULL;
            TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
            te->kind = TE_OPTIONAL;
            te->span = (Span){q.span.start, inner->span.end};
            te->u.inner = inner;
            return te;
        }
        case TOK_AMP:
            return p_ref_type_expr(p);
        case TOK_FUN: {
            Token fn;
            if (!p_expect(p, TOK_FUN, &fn)) return NULL;
            return p_fun_type_rest(p, fn.span.start, FUN_PLAIN);
        }
        case TOK_LBRACKET: {
            Token lb;
            if (!p_expect(p, TOK_LBRACKET, &lb)) return NULL;
            TypeExpr *elem = p_type_expr(p);
            if (!elem) return NULL;
            if (!p_expect(p, TOK_SEMI, NULL)) return NULL;
            Expr *len = p_expr(p);
            if (!len) return NULL;
            Token rb;
            if (!p_expect(p, TOK_RBRACKET, &rb)) return NULL;
            TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
            te->kind = TE_ARRAY;
            te->span = (Span){lb.span.start, rb.span.end};
            te->u.array.elem = elem;
            te->u.array.len = len;
            return te;
        }
        default: {
            Text name;
            if (!p_name_path(p, &name)) return NULL;
            if (str_eq_cstr(tables_builtin_name(name.text), NAME_BUFFER_TYPE) &&
                p->current.kind == TOK_LBRACKET) {
                if (!p_expect(p, TOK_LBRACKET, NULL)) return NULL;
                TypeExpr *elem = p_base_type_expr(p);
                if (!elem) return NULL;
                Token rb;
                if (!p_expect(p, TOK_RBRACKET, &rb)) return NULL;
                uint32_t end = rb.span.end;
                if (p->current.kind == TOK_LESS) {
                    if (!storage_names(p, &end)) return NULL;
                }
                TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
                te->kind = TE_VEC_BUFFER;
                te->span = (Span){name.span.start, end};
                te->u.inner = elem;
                return te;
            }
            if (p->current.kind == TOK_LBRACKET) {
                TypeExpr **args = NULL;
                uint32_t count = 0, end = 0;
                if (!p_bracketed_type_args(p, &args, &count, &end)) return NULL;
                if (p->current.kind == TOK_LESS) {
                    if (!storage_names(p, &end)) return NULL;
                }
                TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
                te->kind = TE_GENERIC;
                te->span = (Span){name.span.start, end};
                te->u.generic.name = name;
                te->u.generic.args = args;
                te->u.generic.arg_count = count;
                return te;
            }
            if (p->current.kind == TOK_LESS) {
                if (!storage_names(p, NULL)) return NULL;
            }
            TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
            te->kind = TE_NAMED;
            te->span = name.span;
            te->u.named = name;
            return te;
        }
    }
}

TypeExpr *p_type_expr(Parser *p) {
    TypeExpr *base = p_base_type_expr(p);
    if (!base) return NULL;
    if (p->current.kind == TOK_BANG) {
        if (!p_expect(p, TOK_BANG, NULL)) return NULL;
        TypeExpr *err = p_base_type_expr(p);
        if (!err) return NULL;
        TypeExpr *te = ARENA_NEW(p->arena, TypeExpr);
        te->kind = TE_RESULT;
        te->span = (Span){base->span.start, err->span.end};
        te->u.result.ok = base;
        te->u.result.err = err;
        return te;
    }
    return base;
}

static bool p_type_params_with_bounds(
    Parser *p,
    GenericParam **out_params, uint32_t *out_param_count,
    TypeParamBound **out_bounds, uint32_t *out_bound_count
) {
    *out_params = NULL;
    *out_param_count = 0;
    if (out_bounds) *out_bounds = NULL;
    if (out_bound_count) *out_bound_count = 0;
    if (p->current.kind != TOK_LBRACKET) return true;
    if (!p_expect(p, TOK_LBRACKET, NULL)) return false;
    SLIST_DECL(GenericParam, params, 8);
    SLIST_DECL(TypeParamBound, bounds_list, 8);
    if (p->current.kind != TOK_RBRACKET) {
        for (;;) {
            TokenKind pk = TOK_EOF;
            if (p_has_word(p, NAME_CONST_WORD) && p_peek_kind(p, &pk) && pk == TOK_IDENT) {
                if (!p_expect(p, TOK_IDENT, NULL)) goto fail;
                Text param;
                if (!p_text(p, TOK_IDENT, &param)) goto fail;
                if (!p_expect(p, TOK_COLON, NULL)) goto fail;
                if (!p_type_expr(p)) goto fail;
                GenericParam gp = {param, true};
                SLIST_PUSH(params, gp);
            } else {
                Text param;
                if (!p_text(p, TOK_IDENT, &param)) goto fail;
                SLIST_DECL(Str, bnds, 4);
                if (p->current.kind == TOK_COLON) {
                    if (!p_expect(p, TOK_COLON, NULL)) { SLIST_FREE(bnds); goto fail; }
                    for (;;) {
                        Text bound;
                        if (!p_name_path(p, &bound)) { SLIST_FREE(bnds); goto fail; }
                        if (!str_eq_cstr(bound.text, NAME_COPY_TRAIT)) SLIST_PUSH(bnds, bound.text);
                        if (p->current.kind != TOK_PLUS) break;
                        if (!p_expect(p, TOK_PLUS, NULL)) { SLIST_FREE(bnds); goto fail; }
                    }
                }
                if (bnds_len > 0 && out_bounds) {
                    TypeParamBound tb;
                    tb.param_name = param.text;
                    SLIST_TO_ARENA(p->arena, Str, bnds, tb.bounds, tb.bound_count);
                    SLIST_PUSH(bounds_list, tb);
                } else {
                    SLIST_FREE(bnds);
                }
                GenericParam gp = {param, false};
                SLIST_PUSH(params, gp);
            }
            if (p->current.kind != TOK_COMMA) break;
            if (!p_expect(p, TOK_COMMA, NULL)) goto fail;
        }
    }
    if (!p_expect(p, TOK_RBRACKET, NULL)) goto fail;
    SLIST_TO_ARENA(p->arena, GenericParam, params, *out_params, *out_param_count);
    if (out_bounds && out_bound_count) {
        SLIST_TO_ARENA(p->arena, TypeParamBound, bounds_list, *out_bounds, *out_bound_count);
    } else {
        SLIST_FREE(bounds_list);
    }
    return true;
fail:
    SLIST_FREE(params);
    SLIST_FREE(bounds_list);
    return false;
}

static bool p_struct_fields(Parser *p, StructFieldDecl **out_fields, uint32_t *out_count, uint32_t *out_end) {
    if (!p_expect(p, TOK_LBRACE, NULL)) return false;
    SLIST_DECL(StructFieldDecl, fields, 16);
    while (p->current.kind != TOK_RBRACE && p->current.kind != TOK_EOF) {
        TokenKind pk = TOK_EOF;
        if (p_has_word(p, NAME_WHERE_WORD) && p_peek_kind(p, &pk) && pk == TOK_FOR) {
            while (p->current.kind != TOK_LBRACE && p->current.kind != TOK_EOF) {
                if (!p_expect(p, p->current.kind, NULL)) { SLIST_FREE(fields); return false; }
            }
            if (!skip_braced_tokens(p)) { SLIST_FREE(fields); return false; }
            continue;
        }
        if (p_has_word(p, NAME_WHERE_WORD) && p_peek_kind(p, &pk) && pk == TOK_IDENT) {
            while (p->current.kind != TOK_SEMI && p->current.kind != TOK_EOF) {
                if (!p_expect(p, p->current.kind, NULL)) { SLIST_FREE(fields); return false; }
            }
            if (!p_expect(p, TOK_SEMI, NULL)) { SLIST_FREE(fields); return false; }
            continue;
        }
        if (p_has_word(p, NAME_PRIV_WORD) && p_peek_kind(p, &pk) && pk == TOK_IDENT) {
            if (!p_expect(p, TOK_IDENT, NULL)) { SLIST_FREE(fields); return false; }
        }
        Text fname;
        if (!p_text(p, TOK_IDENT, &fname)) { SLIST_FREE(fields); return false; }
        if (!p_expect(p, TOK_COLON, NULL)) { SLIST_FREE(fields); return false; }
        TypeExpr *ty = p_type_expr(p);
        if (!ty) { SLIST_FREE(fields); return false; }
        StructFieldDecl fd = {fname, ty, 0};
        if (p->current.kind == TOK_LPAREN) {
            Text width;
            if (!p_expect(p, TOK_LPAREN, NULL) || !p_text(p, TOK_INTEGER, &width) ||
                !p_expect(p, TOK_RPAREN, NULL)) { SLIST_FREE(fields); return false; }
            for (size_t i = 0; i < width.text.len; i++)
                fd.bit_width = (uint8_t)(10 * fd.bit_width + width.text.ptr[i] - '0');
        }
        if (!p_expect(p, TOK_SEMI, NULL)) { SLIST_FREE(fields); return false; }
        SLIST_PUSH(fields, fd);
    }
    Token rb;
    if (!p_expect(p, TOK_RBRACE, &rb)) { SLIST_FREE(fields); return false; }
    SLIST_TO_ARENA(p->arena, StructFieldDecl, fields, *out_fields, *out_count);
    if (out_end) *out_end = rb.span.end;
    return true;
}

static bool p_enum_decl(Parser *p, Text name, GenericParam *tps, uint32_t tp_cnt, Decl *out) {
    if (!p_expect(p, TOK_ENUM, NULL)) return false;
    TypeExpr *repr = NULL;
    if (p->current.kind == TOK_LBRACKET) {
        if (!p_expect(p, TOK_LBRACKET, NULL)) return false;
        repr = p_type_expr(p);
        if (!repr) return false;
        if (!p_expect(p, TOK_RBRACKET, NULL)) return false;
    }
    if (!p_expect(p, TOK_LBRACE, NULL)) return false;
    SLIST_DECL(EnumVariantDecl, vars, 16);
    while (p->current.kind != TOK_RBRACE && p->current.kind != TOK_EOF) {
        EnumVariantDecl v;
        memset(&v, 0, sizeof(v));
        if (!p_text(p, TOK_IDENT, &v.name)) { SLIST_FREE(vars); return false; }
        if (p->current.kind == TOK_COLON) {
            if (!p_expect(p, TOK_COLON, NULL)) { SLIST_FREE(vars); return false; }
            v.payload = p_type_expr(p);
            if (!v.payload) { SLIST_FREE(vars); return false; }
        }
        if (p->current.kind == TOK_LBRACE) {
            if (!p_struct_fields(p, &v.fields, &v.field_count, NULL)) { SLIST_FREE(vars); return false; }
        }
        if (p->current.kind == TOK_EQ) {
            if (!p_expect(p, TOK_EQ, NULL)) { SLIST_FREE(vars); return false; }
            v.value = p_expr(p);
            if (!v.value) { SLIST_FREE(vars); return false; }
        }
        if (v.field_count == 0 || v.value != NULL || p->current.kind == TOK_SEMI) {
            if (!p_expect(p, TOK_SEMI, NULL)) { SLIST_FREE(vars); return false; }
        }
        SLIST_PUSH(vars, v);
    }
    Token rb;
    if (!p_expect(p, TOK_RBRACE, &rb)) { SLIST_FREE(vars); return false; }
    memset(out, 0, sizeof(*out));
    out->kind = DECL_ENUM;
    out->span = (Span){name.span.start, rb.span.end};
    out->u.enum_decl.name = name;
    out->u.enum_decl.type_params = tps;
    out->u.enum_decl.type_param_count = tp_cnt;
    out->u.enum_decl.repr = repr;
    SLIST_TO_ARENA(p->arena, EnumVariantDecl, vars, out->u.enum_decl.variants, out->u.enum_decl.variant_count);
    return true;
}

static bool p_struct_decl(Parser *p, Text name, GenericParam *tps, uint32_t tp_cnt, bool is_c_layout, Decl *out) {
    TypeExpr *word = NULL;
    if (p_has_word(p, NAME_BITS_WORD)) {
        if (!p_expect(p, TOK_IDENT, NULL) || !p_expect(p, TOK_LBRACKET, NULL)) return false;
        word = p_type_expr(p);
        if (!word || !p_expect(p, TOK_RBRACKET, NULL)) return false;
    } else if (!p_expect(p, TOK_STRUCT, NULL)) return false;
    StructFieldDecl *fields = NULL;
    uint32_t field_count = 0, end = 0;
    if (!p_struct_fields(p, &fields, &field_count, &end)) return false;
    memset(out, 0, sizeof(*out));
    out->kind = DECL_STRUCT;
    out->span = (Span){name.span.start, end};
    out->u.struct_decl.bit_word = word;
    out->u.struct_decl.name = name;
    out->u.struct_decl.type_params = tps;
    out->u.struct_decl.type_param_count = tp_cnt;
    out->u.struct_decl.fields = fields;
    out->u.struct_decl.field_count = field_count;
    out->u.struct_decl.is_c_layout = is_c_layout;
    return true;
}

static bool p_error_decl(Parser *p, Text name, Decl *out) {
    if (!p_expect(p, TOK_ERROR, NULL)) return false;
    if (!p_expect(p, TOK_LBRACE, NULL)) return false;
    SLIST_DECL(Text, vars, 8);
    while (p->current.kind != TOK_RBRACE && p->current.kind != TOK_EOF) {
        Text vn;
        if (!p_text(p, TOK_IDENT, &vn)) { SLIST_FREE(vars); return false; }
        if (!p_expect(p, TOK_SEMI, NULL)) { SLIST_FREE(vars); return false; }
        SLIST_PUSH(vars, vn);
    }
    Token rb;
    if (!p_expect(p, TOK_RBRACE, &rb)) { SLIST_FREE(vars); return false; }
    memset(out, 0, sizeof(*out));
    out->kind = DECL_ERROR;
    out->span = (Span){name.span.start, rb.span.end};
    out->u.error_decl.name = name;
    SLIST_TO_ARENA(p->arena, Text, vars, out->u.error_decl.variants, out->u.error_decl.variant_count);
    return true;
}

static bool p_type_body(Parser *p, Text name, GenericParam *tps, uint32_t tp_cnt, bool is_c_layout, const char *expected, Decl *out) {
    if (p_has_word(p, NAME_BITS_WORD)) return p_struct_decl(p, name, tps, tp_cnt, false, out);
    if (tp_cnt > 0 && p->current.kind != TOK_STRUCT && p->current.kind != TOK_ENUM) {
        return p_unexpected(p, "`struct` or `enum`");
    }
    switch (p->current.kind) {
        case TOK_ENUM: return p_enum_decl(p, name, tps, tp_cnt, out);
        case TOK_STRUCT: return p_struct_decl(p, name, tps, tp_cnt, is_c_layout, out);
        case TOK_ERROR: return p_error_decl(p, name, out);
        default: return p_unexpected(p, expected);
    }
}

static bool p_function(Parser *p, bool is_pub, Decl *out) {
    Token fn_tok;
    if (!p_expect(p, TOK_FUN, &fn_tok)) return false;
    Text name;
    if (p->current.kind == TOK_ERROR) {
        if (!p_text(p, TOK_ERROR, &name)) return false;
    } else {
        if (!p_text(p, TOK_IDENT, &name)) return false;
    }
    GenericParam *tps = NULL;
    uint32_t tp_cnt = 0;
    TypeParamBound *bnds = NULL;
    uint32_t bnd_cnt = 0;
    if (!p_type_params_with_bounds(p, &tps, &tp_cnt, &bnds, &bnd_cnt)) return false;
    if (p->current.kind == TOK_LESS) {
        if (!storage_names(p, NULL)) return false;
    }
    if (!p_expect(p, TOK_LPAREN, NULL)) return false;
    SLIST_DECL(Parameter, params, 12);
    if (p->current.kind != TOK_RPAREN) {
        for (;;) {
            Text pname;
            if (!p_text(p, TOK_IDENT, &pname)) { SLIST_FREE(params); return false; }
            if (!p_expect(p, TOK_COLON, NULL)) { SLIST_FREE(params); return false; }
            TypeExpr *pty = p_type_expr(p);
            if (!pty) { SLIST_FREE(params); return false; }
            Parameter pm = {pname, pty};
            SLIST_PUSH(params, pm);
            if (p->current.kind != TOK_COMMA) break;
            if (!p_expect(p, TOK_COMMA, NULL)) { SLIST_FREE(params); return false; }
            if (p->current.kind == TOK_RPAREN) break;
        }
    }
    if (!p_expect(p, TOK_RPAREN, NULL)) { SLIST_FREE(params); return false; }
    TypeExpr *ret = NULL;
    if (p->current.kind == TOK_ARROW) {
        if (!p_expect(p, TOK_ARROW, NULL)) { SLIST_FREE(params); return false; }
        ret = p_type_expr(p);
        if (!ret) { SLIST_FREE(params); return false; }
    }
    if (p_has_word(p, NAME_WHERE_WORD)) {
        while (p->current.kind != TOK_LBRACE && p->current.kind != TOK_EOF) {
            if (!p_expect(p, p->current.kind, NULL)) { SLIST_FREE(params); return false; }
        }
    }
    Stmt **body = NULL;
    uint32_t body_cnt = 0;
    if (p->bodies) {
        if (!p_block(p, &body, &body_cnt)) { SLIST_FREE(params); return false; }
    } else {
        if (!skip_braced_tokens(p)) { SLIST_FREE(params); return false; }
    }
    uint32_t end = p->current.span.start;
    memset(out, 0, sizeof(*out));
    out->kind = DECL_FUNCTION;
    out->span = (Span){fn_tok.span.start, end};
    out->u.fn_decl.is_pub = is_pub;
    out->u.fn_decl.name = name;
    out->u.fn_decl.type_params = tps;
    out->u.fn_decl.type_param_count = tp_cnt;
    out->u.fn_decl.bounds = bnds;
    out->u.fn_decl.bound_count = bnd_cnt;
    SLIST_TO_ARENA(p->arena, Parameter, params, out->u.fn_decl.params, out->u.fn_decl.param_count);
    out->u.fn_decl.return_type = ret;
    out->u.fn_decl.body = body;
    out->u.fn_decl.body_count = body_cnt;
    return true;
}

static bool p_const_decl(Parser *p, Decl *out) {
    Token kw;
    if (!p_expect(p, TOK_IDENT, &kw)) return false;
    Text name;
    if (!p_text(p, TOK_IDENT, &name)) return false;
    if (!p_expect(p, TOK_COLON, NULL)) return false;
    TypeExpr *ty = p_type_expr(p);
    if (!ty) return false;
    if (!p_expect(p, TOK_EQ, NULL)) return false;
    Expr *val = p_expr(p);
    if (!val) return false;
    Token semi;
    if (!p_expect(p, TOK_SEMI, &semi)) return false;
    memset(out, 0, sizeof(*out));
    out->kind = DECL_CONST;
    out->span = (Span){kw.span.start, semi.span.end};
    out->u.const_decl.name = name;
    out->u.const_decl.ty = ty;
    out->u.const_decl.value = val;
    return true;
}

static bool p_impl_decl(Parser *p, Decl *out) {
    Token kw;
    if (!p_expect(p, TOK_IMPL, &kw)) return false;
    GenericParam *tps = NULL;
    uint32_t tp_cnt = 0;
    TypeParamBound *bnds = NULL;
    uint32_t bnd_cnt = 0;
    if (!p_type_params_with_bounds(p, &tps, &tp_cnt, &bnds, &bnd_cnt)) return false;
    if (p->current.kind == TOK_LESS) {
        if (!storage_names(p, NULL)) return false;
    }
    Text trait_name;
    if (!p_name_path(p, &trait_name)) return false;
    if (!p_expect(p, TOK_FOR, NULL)) return false;
    TypeExpr *target_type = p_type_expr(p);
    if (!target_type) return false;
    if (!p_expect(p, TOK_LBRACE, NULL)) return false;
    SLIST_DECL(ImplMethod, methods, 16);
    while (p->current.kind != TOK_RBRACE && p->current.kind != TOK_EOF) {
        while (p->current.kind == TOK_AT_INTERNAL || p->current.kind == TOK_AT_INLINE ||
               p->current.kind == TOK_AT_COLD) {
            if (!p_expect(p, p->current.kind, NULL)) { SLIST_FREE(methods); return false; }
        }
        if (p->current.kind == TOK_PUB) {
            if (!p_expect(p, TOK_PUB, NULL)) { SLIST_FREE(methods); return false; }
        }
        if (p->current.kind == TOK_TYPE) {
            Text dummy;
            if (!p_expect(p, TOK_TYPE, NULL)) { SLIST_FREE(methods); return false; }
            if (!p_text(p, TOK_IDENT, &dummy)) { SLIST_FREE(methods); return false; }
            if (!p_expect(p, TOK_EQ, NULL)) { SLIST_FREE(methods); return false; }
            if (!p_type_expr(p)) { SLIST_FREE(methods); return false; }
            if (!p_expect(p, TOK_SEMI, NULL)) { SLIST_FREE(methods); return false; }
        } else if (p->current.kind == TOK_FUN) {
            Decl fn_decl;
            if (!p_function(p, true, &fn_decl)) { SLIST_FREE(methods); return false; }
            ImplMethod m = {fn_decl.u.fn_decl.name, fn_decl.span};
            SLIST_PUSH(methods, m);
        } else {
            SLIST_FREE(methods);
            return p_unexpected(p, "`fun` or `type`");
        }
    }
    Token rb;
    if (!p_expect(p, TOK_RBRACE, &rb)) { SLIST_FREE(methods); return false; }
    memset(out, 0, sizeof(*out));
    out->kind = DECL_IMPL;
    out->span = (Span){kw.span.start, rb.span.end};
    out->u.impl_decl.type_params = tps;
    out->u.impl_decl.type_param_count = tp_cnt;
    out->u.impl_decl.bounds = bnds;
    out->u.impl_decl.bound_count = bnd_cnt;
    out->u.impl_decl.trait_name = trait_name;
    out->u.impl_decl.target_type = target_type;
    SLIST_TO_ARENA(p->arena, ImplMethod, methods, out->u.impl_decl.methods, out->u.impl_decl.method_count);
    return true;
}

static bool p_type_declaration(Parser *p, bool has_c_layout, uint32_t c_layout_start, Decl *out) {
    Token kw;
    if (!p_expect(p, TOK_TYPE, &kw)) return false;
    Text name;
    if (!p_text(p, TOK_IDENT, &name)) return false;
    GenericParam *tps = NULL;
    uint32_t tp_cnt = 0;
    if (!p_type_params_with_bounds(p, &tps, &tp_cnt, NULL, NULL)) return false;
    if (p->current.kind == TOK_LESS) {
        if (!storage_names(p, NULL)) return false;
    }
    if (!p_type_body(p, name, tps, tp_cnt, has_c_layout, "`enum`, `struct`, or `error`", out)) return false;
    if (out->kind == DECL_STRUCT) {
        out->span.start = has_c_layout ? c_layout_start : kw.span.start;
    } else if (out->kind == DECL_ENUM) {
        out->span.start = kw.span.start;
    }
    return true;
}

static bool p_import_keyword_decl(Parser *p, Decl *out) {
    if (!p_expect(p, TOK_IMPORT_KW, NULL)) return false;
    bool has_explicit = false;
    Text explicit_alias = {0};
    if (p->current.kind != TOK_STRING) {
        if (!p_text(p, TOK_IDENT, &explicit_alias)) return false;
        has_explicit = true;
    }
    Text tok;
    if (!p_text(p, TOK_STRING, &tok)) return false;
    Str spelling = {tok.text.ptr + 1, tok.text.len >= 2 ? tok.text.len - 2 : 0};
    Text alias = explicit_alias;
    if (!has_explicit) {
        Str rel = spelling;
        const char *colon = memchr(rel.ptr, ':', rel.len);
        if (colon) {
            rel.len -= (uint32_t)(colon + 1 - rel.ptr);
            rel.ptr = colon + 1;
        }
        /* rsplit('/') find non-empty && != "." */
        Str base = {rel.ptr, 0};
        uint32_t end = rel.len;
        while (end > 0) {
            uint32_t i = end;
            while (i > 0 && rel.ptr[i - 1] != '/') i--;
            Str seg = {rel.ptr + i, end - i};
            if (seg.len > 0 && !(seg.len == 1 && seg.ptr[0] == '.')) {
                base = seg;
                break;
            }
            if (i == 0) break;
            end = i - 1;
        }
        if (str_ends_with(base, NAME_SOURCE_SUFFIX)) {
            base.len -= (uint32_t)strlen(NAME_SOURCE_SUFFIX);
        }
        alias.text = base;
        alias.span = tok.span;
    }
    memset(out, 0, sizeof(*out));
    out->kind = DECL_IMPORT;
    out->span = tok.span;
    out->u.import_decl.alias = alias;
    out->u.import_decl.path = (Text){spelling, tok.span};
    return true;
}

static bool p_binding_decl(Parser *p, Decl *out) {
    Text name;
    if (!p_text(p, TOK_IDENT, &name)) return false;
    GenericParam *tps = NULL;
    uint32_t tp_cnt = 0;
    if (!p_type_params_with_bounds(p, &tps, &tp_cnt, NULL, NULL)) return false;
    if (!p_expect(p, TOK_LESS_EQ, NULL)) return false;
    if (tp_cnt == 0 && p->current.kind == TOK_IMPORT) {
        if (!p_expect(p, TOK_IMPORT, NULL)) return false;
        if (!p_expect(p, TOK_LPAREN, NULL)) return false;
        Text path;
        if (!p_text(p, TOK_STRING, &path)) return false;
        if (!p_expect(p, TOK_RPAREN, NULL)) return false;
        if (!p_expect(p, TOK_SEMI, NULL)) return false;
        Str spelling = {path.text.ptr + 1, path.text.len >= 2 ? path.text.len - 2 : 0};
        memset(out, 0, sizeof(*out));
        out->kind = DECL_IMPORT;
        out->span = path.span;
        out->u.import_decl.alias = name;
        out->u.import_decl.path = (Text){spelling, path.span};
        return true;
    }
    return p_type_body(p, name, tps, tp_cnt, false, "`@import`, `enum`, `struct`, or `error`", out);
}

VEC_DEF(DeclVec, Decl);

static bool p_feature_arm(Parser *p, bool selected, DeclVec *out) {
    if (!selected) return skip_braced_tokens(p);
    if (!p_expect(p, TOK_LBRACE, NULL)) return false;
    while (p->current.kind != TOK_RBRACE) {
        if (p->current.kind == TOK_IMPORT_KW) {
            Decl d;
            if (!p_import_keyword_decl(p, &d)) return false;
            VEC_PUSH(out, d);
            continue;
        }
        while (p->current.kind == TOK_AT_INTERNAL || p->current.kind == TOK_AT_INLINE ||
               p->current.kind == TOK_AT_COLD) {
            if (!p_expect(p, p->current.kind, NULL)) return false;
        }
        bool is_pub = (p->current.kind == TOK_PUB);
        if (is_pub && !p_expect(p, TOK_PUB, NULL)) return false;
        Decl d;
        if (!p_function(p, is_pub, &d)) return false;
        VEC_PUSH(out, d);
    }
    return p_expect(p, TOK_RBRACE, NULL);
}

static bool p_feature_decls(Parser *p, DeclVec *out) {
    if (!p_expect(p, TOK_COMPTIME, NULL)) return false;
    if (!p_expect(p, TOK_IF, NULL)) return false;
    bool selected = false;
    if (!p_feature_query(p, &selected)) return false;
    if (!p_feature_arm(p, selected, out)) return false;
    if (p->current.kind == TOK_ELSE) {
        if (!p_expect(p, TOK_ELSE, NULL)) return false;
        if (!p_feature_arm(p, !selected, out)) return false;
    }
    return true;
}

bool parse_source(Arena *arena, Str source, bool bodies, DeclList *out, Diag *diag) {
    Parser p;
    memset(&p, 0, sizeof(p));
    p.arena = arena;
    p.diag = diag;
    p.lexer.source = source.ptr;
    p.lexer.len = source.len;
    p.lexer.offset = 0;
    p.allow_struct_literal = true;
    p.bodies = bodies;
    if (!lexer_next(&p.lexer, &p.current, diag)) return false;

    DeclVec decls;
    VEC_INIT(&decls);

    if (p_has_word(&p, NAME_MODULE_WORD)) {
        if (!p_expect(&p, TOK_IDENT, NULL)) goto fail;
        Text ns;
        if (!p_text(&p, TOK_IDENT, &ns)) goto fail;
        Decl d;
        memset(&d, 0, sizeof(d));
        d.kind = DECL_NAMESPACE;
        d.span = ns.span;
        d.u.ns_name = ns;
        VEC_PUSH(&decls, d);
    }

    while (p.current.kind != TOK_EOF) {
        if (p.current.kind == TOK_COMPTIME) {
            if (!p_feature_decls(&p, &decls)) goto fail;
            continue;
        }
        TokenKind pk = TOK_EOF;
        if (p.current.kind == TOK_PUB) {
            if (!p_peek_kind(&p, &pk)) goto fail;
            if (pk == TOK_IDENT) {
                if (!p_expect(&p, TOK_PUB, NULL)) goto fail;
            }
        }
        if (p_has_word(&p, NAME_ALIAS_WORD)) {
            if (!p_expect(&p, TOK_IDENT, NULL)) goto fail;
            Text dest, target;
            if (!p_name_path(&p, &dest)) goto fail;
            if (!p_expect(&p, TOK_EQ, NULL)) goto fail;
            if (!p_name_path(&p, &target)) goto fail;
            Decl d;
            memset(&d, 0, sizeof(d));
            d.kind = DECL_ALIAS;
            d.span = (Span){dest.span.start, target.span.end};
            d.u.alias.dest = dest;
            d.u.alias.target = target;
            VEC_PUSH(&decls, d);
            continue;
        }
        if (p_has_word(&p, NAME_ENABLE_WORD)) {
            if (!p_peek_kind(&p, &pk)) goto fail;
            if (pk == TOK_AT_INTERNALS) {
                if (!p_expect(&p, TOK_IDENT, NULL)) goto fail;
                if (!p_expect(&p, TOK_AT_INTERNALS, NULL)) goto fail;
                continue;
            }
        }
        if (p_has_word(&p, NAME_CONST_WORD)) {
            Decl d;
            if (!p_const_decl(&p, &d)) goto fail;
            VEC_PUSH(&decls, d);
            continue;
        }
        bool has_c_layout = false;
        uint32_t c_layout_start = 0;
        while (p.current.kind == TOK_AT_INTERNAL || p.current.kind == TOK_AT_INLINE ||
               p.current.kind == TOK_AT_COLD || p.current.kind == TOK_AT_CLAYOUT) {
            if (p.current.kind == TOK_AT_CLAYOUT && !has_c_layout) {
                has_c_layout = true;
                c_layout_start = p.current.span.start;
            }
            if (!p_expect(&p, p.current.kind, NULL)) goto fail;
        }
        if (p.current.kind == TOK_IMPL) {
            Decl d;
            if (!p_impl_decl(&p, &d)) goto fail;
            VEC_PUSH(&decls, d);
            continue;
        }
        if (p.current.kind == TOK_PUB) {
            if (!p_peek_kind(&p, &pk)) goto fail;
            if (pk == TOK_TYPE) {
                if (!p_expect(&p, TOK_PUB, NULL)) goto fail;
            }
        }
        if (p.current.kind == TOK_TYPE) {
            if (!p_peek_kind(&p, &pk)) goto fail;
            if (pk == TOK_IDENT) {
                ParserSave saved = parser_save(&p);
                if (!p_expect(&p, TOK_TYPE, NULL)) goto fail;
                Text tname;
                if (!p_text(&p, TOK_IDENT, &tname)) goto fail;
                if (p.current.kind == TOK_TRAIT) {
                    Decl d;
                    memset(&d, 0, sizeof(d));
                    d.kind = DECL_TRAIT;
                    d.span = tname.span;
                    d.u.trait_name = tname;
                    VEC_PUSH(&decls, d);
                    if (!skip_trait_body(&p)) goto fail;
                    continue;
                }
                parser_restore(&p, saved);
            }
        }
        Decl d;
        switch (p.current.kind) {
            case TOK_PUB:
                if (!p_expect(&p, TOK_PUB, NULL)) goto fail;
                if (!p_function(&p, true, &d)) goto fail;
                break;
            case TOK_FUN:
                if (!p_function(&p, false, &d)) goto fail;
                break;
            case TOK_TYPE:
                if (!p_type_declaration(&p, has_c_layout, c_layout_start, &d)) goto fail;
                break;
            case TOK_IMPORT_KW:
                if (!p_import_keyword_decl(&p, &d)) goto fail;
                break;
            case TOK_IDENT:
                if (!p_binding_decl(&p, &d)) goto fail;
                break;
            default:
                p_unexpected(&p, "a declaration");
                goto fail;
        }
        VEC_PUSH(&decls, d);
    }

    out->count = decls.len;
    if (decls.len > 0) {
        out->items = ARENA_ARR_RAW(arena, Decl, decls.len);
        memcpy(out->items, decls.data, (size_t)decls.len * sizeof(Decl));
    } else {
        out->items = NULL;
    }
    VEC_FREE(&decls);
    return true;
fail:
    VEC_FREE(&decls);
    return false;
}
