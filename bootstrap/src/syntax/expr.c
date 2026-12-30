#include "ast.h"

static bool is_expr_starter(TokenKind k) {
    switch (k) {
        case TOK_INTEGER:
        case TOK_BYTE_LIT:
        case TOK_CHAR_LIT:
        case TOK_HAS_FEATURE:
        case TOK_TRUE:
        case TOK_FALSE:
        case TOK_NONE_LIT:
        case TOK_STRING:
        case TOK_CAST:
        case TOK_INTRINSIC:
        case TOK_IDENT:
        case TOK_IF:
        case TOK_MATCH:
        case TOK_LPAREN:
            return true;
        default:
            return false;
    }
}

static bool call_scope_end(Parser *p, uint32_t end, uint32_t *out_end) {
    if (p->current.kind != TOK_LESS || p->current.span.start != end) {
        *out_end = end;
        return true;
    }
    Lexer lx = p->lexer;
    Token name;
    if (p->has_peeked) {
        name = p->peeked;
    } else {
        if (!lexer_next(&lx, &name, p->diag)) return false;
    }
    Token gt;
    if (name.kind != TOK_IDENT) { *out_end = end; return true; }
    if (!lexer_next(&lx, &gt, p->diag)) return false;
    if (gt.kind != TOK_GREATER) { *out_end = end; return true; }
    if (!p_expect(p, TOK_LESS, NULL)) return false;
    if (!p_expect(p, TOK_IDENT, NULL)) return false;
    Token g;
    if (!p_expect(p, TOK_GREATER, &g)) return false;
    *out_end = g.span.end;
    return true;
}

static bool starts_trailing_closure(Parser *p, bool *out) {
    TokenKind first = p->current.kind;
    if (first != TOK_PIPE && first != TOK_OR_OR) {
        *out = false;
        return true;
    }
    Lexer lx = p->lexer;
    bool has_pend = p->has_peeked;
    Token pend = p->peeked;
    Token tok;
    if (first == TOK_PIPE) {
        for (;;) {
            if (has_pend) { tok = pend; has_pend = false; }
            else if (!lexer_next(&lx, &tok, p->diag)) return false;
            if (tok.kind == TOK_PIPE) break;
            if (tok.kind == TOK_LBRACE || tok.kind == TOK_RBRACE ||
                tok.kind == TOK_SEMI || tok.kind == TOK_EOF) {
                *out = false;
                return true;
            }
        }
    }
    if (has_pend) { tok = pend; has_pend = false; }
    else if (!lexer_next(&lx, &tok, p->diag)) return false;
    *out = (tok.kind == TOK_LBRACE || tok.kind == TOK_ARROW);
    return true;
}

bool p_arguments(Parser *p, Expr ***out_args, uint32_t *out_count, uint32_t *out_end) {
    if (!p_expect(p, TOK_LPAREN, NULL)) return false;
    bool prev = p->allow_struct_literal;
    p->allow_struct_literal = true;
    SLIST_DECL(Expr *, args, 8);
    if (p->current.kind != TOK_RPAREN) {
        for (;;) {
            Expr *a = p_expr(p);
            if (!a) { p->allow_struct_literal = prev; SLIST_FREE(args); return false; }
            SLIST_PUSH(args, a);
            if (p->current.kind != TOK_COMMA) break;
            if (!p_expect(p, TOK_COMMA, NULL)) { p->allow_struct_literal = prev; SLIST_FREE(args); return false; }
            if (p->current.kind == TOK_RPAREN) break;
        }
    }
    p->allow_struct_literal = prev;
    Token rp;
    if (!p_expect(p, TOK_RPAREN, &rp)) { SLIST_FREE(args); return false; }
    uint32_t end = rp.span.end;
    bool trailing = false;
    if (!starts_trailing_closure(p, &trailing)) { SLIST_FREE(args); return false; }
    if (trailing) {
        Expr *cl = p_closure(p);
        if (!cl) { SLIST_FREE(args); return false; }
        end = cl->span.end;
        SLIST_PUSH(args, cl);
    }
    if (!call_scope_end(p, end, &end)) { SLIST_FREE(args); return false; }
    SLIST_TO_ARENA(p->arena, Expr *, args, *out_args, *out_count);
    *out_end = end;
    return true;
}

Expr *p_closure(Parser *p) {
    uint32_t start = p->current.span.start;
    SLIST_DECL(ClosureParam, params, 8);
    if (p->current.kind == TOK_OR_OR) {
        if (!p_expect(p, TOK_OR_OR, NULL)) { SLIST_FREE(params); return NULL; }
    } else {
        if (!p_expect(p, TOK_PIPE, NULL)) { SLIST_FREE(params); return NULL; }
        while (p->current.kind != TOK_PIPE) {
            Text name;
            if (!p_text(p, TOK_IDENT, &name)) { SLIST_FREE(params); return NULL; }
            TypeExpr *ty = NULL;
            if (p->current.kind == TOK_COLON) {
                if (!p_expect(p, TOK_COLON, NULL)) { SLIST_FREE(params); return NULL; }
                ty = p_type_expr(p);
                if (!ty) { SLIST_FREE(params); return NULL; }
            }
            ClosureParam cp = {name, ty};
            SLIST_PUSH(params, cp);
            if (p->current.kind != TOK_COMMA) break;
            if (!p_expect(p, TOK_COMMA, NULL)) { SLIST_FREE(params); return NULL; }
        }
        if (!p_expect(p, TOK_PIPE, NULL)) { SLIST_FREE(params); return NULL; }
    }
    TypeExpr *ret = NULL;
    if (p->current.kind == TOK_ARROW) {
        if (!p_expect(p, TOK_ARROW, NULL)) { SLIST_FREE(params); return NULL; }
        ret = p_type_expr(p);
        if (!ret) { SLIST_FREE(params); return NULL; }
    }
    Expr *e = ARENA_NEW(p->arena, Expr);
    e->kind = EX_CLOSURE;
    e->u.closure.ret = ret;
    uint32_t end = start;
    if (p->current.kind == TOK_LBRACE) {
        if (!p_expect(p, TOK_LBRACE, NULL)) { SLIST_FREE(params); return NULL; }
        SLIST_DECL(Stmt *, body, 16);
        while (p->current.kind != TOK_RBRACE && p->current.kind != TOK_EOF) {
            Stmt *st = p_statement(p);
            if (!st) { SLIST_FREE(body); SLIST_FREE(params); return NULL; }
            SLIST_PUSH(body, st);
        }
        Token rb;
        if (!p_expect(p, TOK_RBRACE, &rb)) { SLIST_FREE(body); SLIST_FREE(params); return NULL; }
        end = rb.span.end;
        e->u.closure.is_block = true;
        SLIST_TO_ARENA(p->arena, Stmt *, body, e->u.closure.body_stmts, e->u.closure.body_stmt_count);
    } else {
        Expr *be = p_expr(p);
        if (!be) { SLIST_FREE(params); return NULL; }
        end = be->span.end;
        e->u.closure.is_block = false;
        e->u.closure.body_expr = be;
    }
    e->span = (Span){start, end};
    SLIST_TO_ARENA(p->arena, ClosureParam, params, e->u.closure.params, e->u.closure.param_count);
    return e;
}

static Expr *p_or_else(Parser *p);
static Expr *p_logical_or(Parser *p);

Expr *p_expr(Parser *p) {
    bool prev = p->allow_struct_literal;
    p->allow_struct_literal = true;
    Expr *res = p_or_else(p);
    p->allow_struct_literal = prev;
    return res;
}

Expr *p_expr_no_struct(Parser *p) {
    bool prev = p->allow_struct_literal;
    p->allow_struct_literal = false;
    Expr *res = p_or_else(p);
    p->allow_struct_literal = prev;
    return res;
}

static Expr *p_or_else(Parser *p) {
    Expr *e = p_logical_or(p);
    if (!e) return NULL;
    if (p->current.kind == TOK_OR) return p_or_tail(p, e, true);
    return e;
}

Expr *p_or_tail(Parser *p, Expr *expr, bool allow_value) {
    uint32_t start = expr->span.start;
    if (!p_expect(p, TOK_OR, NULL)) return NULL;
    if (p->current.kind == TOK_LBRACE) {
        Stmt **fb = NULL;
        uint32_t fc = 0;
        if (!p_block(p, &fb, &fc)) return NULL;
        Expr *e = ARENA_NEW(p->arena, Expr);
        e->kind = EX_OR_BLOCK;
        e->span = (Span){start, p->current.span.start};
        e->u.or_block.expr = expr;
        e->u.or_block.has_binding = false;
        e->u.or_block.stmts = fb;
        e->u.or_block.stmt_count = fc;
        return e;
    }
    if (p->current.kind == TOK_LPAREN) {
        ParserSave saved = parser_save(p);
        if (!p_expect(p, TOK_LPAREN, NULL)) return NULL;
        if (p->current.kind == TOK_IDENT) {
            Text bind;
            if (!p_text(p, TOK_IDENT, &bind)) return NULL;
            if (p->current.kind == TOK_RPAREN) {
                if (!p_expect(p, TOK_RPAREN, NULL)) return NULL;
                if (p->current.kind == TOK_LBRACE) {
                    Stmt **fb = NULL;
                    uint32_t fc = 0;
                    if (!p_block(p, &fb, &fc)) return NULL;
                    Expr *e = ARENA_NEW(p->arena, Expr);
                    e->kind = EX_OR_BLOCK;
                    e->span = (Span){start, p->current.span.start};
                    e->u.or_block.expr = expr;
                    e->u.or_block.has_binding = true;
                    e->u.or_block.binding = bind;
                    e->u.or_block.stmts = fb;
                    e->u.or_block.stmt_count = fc;
                    return e;
                }
                if (allow_value && is_expr_starter(p->current.kind)) {
                    Expr *fb = p_or_else(p);
                    if (!fb) return NULL;
                    Expr *e = ARENA_NEW(p->arena, Expr);
                    e->kind = EX_OR_VALUE;
                    e->span = (Span){start, fb->span.end};
                    e->u.or_value.expr = expr;
                    e->u.or_value.has_binding = true;
                    e->u.or_value.binding = bind;
                    e->u.or_value.fallback = fb;
                    return e;
                }
            }
        }
        parser_restore(p, saved);
        if (allow_value) {
            Expr *fb = p_or_else(p);
            if (!fb) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_OR_VALUE;
            e->span = (Span){start, fb->span.end};
            e->u.or_value.expr = expr;
            e->u.or_value.has_binding = false;
            e->u.or_value.fallback = fb;
            return e;
        }
        if (!p_expect(p, TOK_LPAREN, NULL)) return NULL;
        Text bind;
        if (!p_text(p, TOK_IDENT, &bind)) return NULL;
        if (!p_expect(p, TOK_RPAREN, NULL)) return NULL;
        Stmt **fb = NULL;
        uint32_t fc = 0;
        if (!p_block(p, &fb, &fc)) return NULL;
        Expr *e = ARENA_NEW(p->arena, Expr);
        e->kind = EX_OR_BLOCK;
        e->span = (Span){start, p->current.span.start};
        e->u.or_block.expr = expr;
        e->u.or_block.has_binding = true;
        e->u.or_block.binding = bind;
        e->u.or_block.stmts = fb;
        e->u.or_block.stmt_count = fc;
        return e;
    }
    if (allow_value) {
        Expr *fb = p_or_else(p);
        if (!fb) return NULL;
        Expr *e = ARENA_NEW(p->arena, Expr);
        e->kind = EX_OR_VALUE;
        e->span = (Span){start, fb->span.end};
        e->u.or_value.expr = expr;
        e->u.or_value.has_binding = false;
        e->u.or_value.fallback = fb;
        return e;
    }
    Stmt **fb = NULL;
    uint32_t fc = 0;
    if (!p_block(p, &fb, &fc)) return NULL;
    Expr *e = ARENA_NEW(p->arena, Expr);
    e->kind = EX_OR_BLOCK;
    e->span = (Span){start, p->current.span.start};
    e->u.or_block.expr = expr;
    e->u.or_block.has_binding = false;
    e->u.or_block.stmts = fb;
    e->u.or_block.stmt_count = fc;
    return e;
}

static Expr *make_bin(Parser *p, ExprBinOp op, Expr *l, Expr *r) {
    Expr *e = ARENA_NEW(p->arena, Expr);
    e->kind = EX_BINARY;
    e->span = (Span){l->span.start, r->span.end};
    e->u.binary.op = op;
    e->u.binary.left = l;
    e->u.binary.right = r;
    return e;
}

static Expr *p_unary(Parser *p);

static Expr *p_mul(Parser *p) {
    Expr *l = p_unary(p);
    if (!l) return NULL;
    while (p->current.kind == TOK_STAR || p->current.kind == TOK_SLASH || p->current.kind == TOK_PERCENT) {
        ExprBinOp op = p->current.kind == TOK_STAR ? EB_MUL : (p->current.kind == TOK_SLASH ? EB_DIV : EB_REM);
        if (!p_expect(p, p->current.kind, NULL)) return NULL;
        Expr *r = p_unary(p);
        if (!r) return NULL;
        l = make_bin(p, op, l, r);
    }
    return l;
}

static Expr *p_add(Parser *p) {
    Expr *l = p_mul(p);
    if (!l) return NULL;
    while (p->current.kind == TOK_PLUS || p->current.kind == TOK_MINUS) {
        ExprBinOp op = p->current.kind == TOK_PLUS ? EB_ADD : EB_SUB;
        if (!p_expect(p, p->current.kind, NULL)) return NULL;
        Expr *r = p_mul(p);
        if (!r) return NULL;
        l = make_bin(p, op, l, r);
    }
    return l;
}

static Expr *p_shift(Parser *p) {
    Expr *l = p_add(p);
    if (!l) return NULL;
    while (p->current.kind == TOK_SHL || p->current.kind == TOK_SHR) {
        ExprBinOp op = p->current.kind == TOK_SHL ? EB_SHL : EB_SHR;
        if (!p_expect(p, p->current.kind, NULL)) return NULL;
        Expr *r = p_add(p);
        if (!r) return NULL;
        l = make_bin(p, op, l, r);
    }
    return l;
}

static Expr *p_bitand(Parser *p) {
    Expr *l = p_shift(p);
    if (!l) return NULL;
    while (p->current.kind == TOK_AMP) {
        if (!p_expect(p, TOK_AMP, NULL)) return NULL;
        Expr *r = p_shift(p);
        if (!r) return NULL;
        l = make_bin(p, EB_BITAND, l, r);
    }
    return l;
}

static Expr *p_bitxor(Parser *p) {
    Expr *l = p_bitand(p);
    if (!l) return NULL;
    while (p->current.kind == TOK_CARET) {
        if (!p_expect(p, TOK_CARET, NULL)) return NULL;
        Expr *r = p_bitand(p);
        if (!r) return NULL;
        l = make_bin(p, EB_BITXOR, l, r);
    }
    return l;
}

static Expr *p_bitor(Parser *p) {
    Expr *l = p_bitxor(p);
    if (!l) return NULL;
    while (p->current.kind == TOK_PIPE) {
        if (!p_expect(p, TOK_PIPE, NULL)) return NULL;
        Expr *r = p_bitxor(p);
        if (!r) return NULL;
        l = make_bin(p, EB_BITOR, l, r);
    }
    return l;
}

static Expr *p_comparison(Parser *p) {
    Expr *l = p_bitor(p);
    if (!l) return NULL;
    if (p->current.kind == TOK_IS) {
        if (!p_expect(p, TOK_IS, NULL)) return NULL;
        bool grouped = (p->current.kind == TOK_LPAREN);
        if (grouped && !p_expect(p, TOK_LPAREN, NULL)) return NULL;
        MatchPat *pats = NULL;
        uint32_t pcnt = 0;
        if (!p_parse_match_pats(p, grouped, &pats, &pcnt)) return NULL;
        uint32_t end = pats[pcnt - 1].span.end;
        if (grouped) {
            Token rp;
            if (!p_expect(p, TOK_RPAREN, &rp)) return NULL;
            end = rp.span.end;
        }
        Expr *e = ARENA_NEW(p->arena, Expr);
        e->kind = EX_IS;
        e->span = (Span){l->span.start, end};
        e->u.is_expr.scrutinee = l;
        e->u.is_expr.pats = pats;
        e->u.is_expr.pat_count = pcnt;
        return e;
    }
    while (p->current.kind == TOK_LESS || p->current.kind == TOK_LESS_EQ ||
           p->current.kind == TOK_GREATER || p->current.kind == TOK_GREATER_EQ) {
        ExprBinOp op = p->current.kind == TOK_LESS ? EB_LT
                     : p->current.kind == TOK_LESS_EQ ? EB_LE
                     : p->current.kind == TOK_GREATER ? EB_GT : EB_GE;
        if (!p_expect(p, p->current.kind, NULL)) return NULL;
        Expr *r = p_bitor(p);
        if (!r) return NULL;
        l = make_bin(p, op, l, r);
    }
    return l;
}

static Expr *p_equality(Parser *p) {
    Expr *l = p_comparison(p);
    if (!l) return NULL;
    while (p->current.kind == TOK_EQ_EQ || p->current.kind == TOK_BANG_EQ) {
        ExprBinOp op = p->current.kind == TOK_EQ_EQ ? EB_EQ : EB_NE;
        if (!p_expect(p, p->current.kind, NULL)) return NULL;
        Expr *r = p_comparison(p);
        if (!r) return NULL;
        l = make_bin(p, op, l, r);
    }
    return l;
}

static Expr *p_logical_and(Parser *p) {
    Expr *l = p_equality(p);
    if (!l) return NULL;
    while (p->current.kind == TOK_AND_AND) {
        if (!p_expect(p, TOK_AND_AND, NULL)) return NULL;
        Expr *r = p_equality(p);
        if (!r) return NULL;
        l = make_bin(p, EB_AND, l, r);
    }
    return l;
}

static Expr *p_logical_or(Parser *p) {
    Expr *l = p_logical_and(p);
    if (!l) return NULL;
    while (p->current.kind == TOK_OR_OR) {
        if (!p_expect(p, TOK_OR_OR, NULL)) return NULL;
        Expr *r = p_logical_and(p);
        if (!r) return NULL;
        l = make_bin(p, EB_OR, l, r);
    }
    return l;
}

static Expr *p_slice_from(Parser *p, uint32_t start, Expr *target, Expr *first, bool is_mut) {
    if (!p_expect(p, TOK_DOT_DOT, NULL)) return NULL;
    Expr *second = NULL;
    if (p->current.kind != TOK_RBRACKET) {
        second = p_expr(p);
        if (!second) return NULL;
    }
    Token rb;
    if (!p_expect(p, TOK_RBRACKET, &rb)) return NULL;
    Expr *e = ARENA_NEW(p->arena, Expr);
    e->kind = EX_SLICE;
    e->span = (Span){start, rb.span.end};
    e->u.slice.target = target;
    e->u.slice.start = first;
    e->u.slice.end = second;
    e->u.slice.is_mut = is_mut;
    return e;
}

static Expr *p_struct_init(Parser *p, Text name, TypeExpr **targs, uint32_t tcnt) {
    if (!p_expect(p, TOK_LBRACE, NULL)) return NULL;
    bool empty_map = p->current.kind == TOK_RBRACE && tcnt == 2 &&
                     str_eq_cstr(name.text, NAME_MAP_TYPE);
    SLIST_DECL(FieldInit, fields, 12);
    if (p->current.kind != TOK_RBRACE) {
        for (;;) {
            Text fname;
            if (!p_text(p, TOK_IDENT, &fname)) { SLIST_FREE(fields); return NULL; }
            Expr *fval = NULL;
            if (p->current.kind == TOK_EQ) {
                if (!p_expect(p, TOK_EQ, NULL)) { SLIST_FREE(fields); return NULL; }
                fval = p_expr(p);
                if (!fval) { SLIST_FREE(fields); return NULL; }
            } else {
                fval = ARENA_NEW(p->arena, Expr);
                fval->kind = EX_VAR;
                fval->span = fname.span;
                fval->u.text = fname;
            }
            FieldInit fi = {fname, fval};
            SLIST_PUSH(fields, fi);
            if (p->current.kind != TOK_COMMA) break;
            if (!p_expect(p, TOK_COMMA, NULL)) { SLIST_FREE(fields); return NULL; }
            if (p->current.kind == TOK_RBRACE) break;
        }
    }
    Token rb;
    if (!p_expect(p, TOK_RBRACE, &rb)) { SLIST_FREE(fields); return NULL; }
    Expr *e = ARENA_NEW(p->arena, Expr);
    e->span = (Span){name.span.start, rb.span.end};
    if (empty_map) {
        Expr *module = ARENA_NEW(p->arena, Expr);
        module->kind = EX_VAR;
        module->span = name.span;
        module->u.text = (Text){str_from_cstr(NAME_MAP_PATH), name.span};
        e->kind = EX_QUAL_CALL;
        e->u.qual_call.target = module;
        e->u.qual_call.member = (Text){str_from_cstr(NAME_MAP_NEW), name.span};
        e->u.qual_call.type_args = targs;
        e->u.qual_call.type_arg_count = tcnt;
        if (!call_scope_end(p, rb.span.end, &e->span.end)) return NULL;
        return e;
    }
    e->kind = EX_STRUCT_INIT;
    e->u.struct_init.name = name;
    e->u.struct_init.type_args = targs;
    e->u.struct_init.type_arg_count = tcnt;
    SLIST_TO_ARENA(p->arena, FieldInit, fields, e->u.struct_init.fields, e->u.struct_init.field_count);
    return e;
}

static Expr *p_ident_expr(Parser *p) {
    TokenKind pk = TOK_EOF;
    if (p->allow_struct_literal) {
        bool try_path = (p->current.kind == TOK_DOT);
        if (!try_path) {
            if (!p_peek_kind(p, &pk)) return NULL;
            try_path = (pk == TOK_DOT);
        }
        if (try_path) {
            ParserSave saved = parser_save(p);
            Diag tmp = {0};
            Diag *old = p->diag;
            p->diag = &tmp;
            Text path;
            bool ok = p_name_path(p, &path);
            p->diag = old;
            if (ok) {
                TypeExpr **targs = NULL;
                uint32_t tcnt = 0;
                if (p_try_type_args_before(p, TOK_LBRACE, &targs, &tcnt)) {
                    return p_struct_init(p, path, targs, tcnt);
                }
                if (p->current.kind == TOK_LBRACE) {
                    return p_struct_init(p, path, NULL, 0);
                }
            }
            parser_restore(p, saved);
        }
    }
    Text name;
    if (p->current.kind == TOK_DOT) {
        Token dot;
        if (!p_expect(p, TOK_DOT, &dot)) return NULL;
        Text id;
        if (!p_text(p, TOK_IDENT, &id)) return NULL;
        name.text = str_slice(p->lexer.source, dot.span.start, id.span.end);
        name.span = (Span){dot.span.start, id.span.end};
    } else {
        if (!p_text(p, TOK_IDENT, &name)) return NULL;
    }
    TypeExpr **targs = NULL;
    uint32_t tcnt = 0;
    if (p_try_type_args_before_call(p, &targs, &tcnt)) {
        Expr **args = NULL;
        uint32_t acnt = 0, end = 0;
        if (!p_arguments(p, &args, &acnt, &end)) return NULL;
        Expr *e = ARENA_NEW(p->arena, Expr);
        e->kind = EX_CALL;
        e->span = (Span){name.span.start, end};
        e->u.call.callee = name;
        e->u.call.type_args = targs;
        e->u.call.type_arg_count = tcnt;
        e->u.call.args = args;
        e->u.call.arg_count = acnt;
        return e;
    }
    if (p->current.kind == TOK_LPAREN) {
        Expr **args = NULL;
        uint32_t acnt = 0, end = 0;
        if (!p_arguments(p, &args, &acnt, &end)) return NULL;
        Expr *e = ARENA_NEW(p->arena, Expr);
        e->kind = EX_CALL;
        e->span = (Span){name.span.start, end};
        e->u.call.callee = name;
        e->u.call.args = args;
        e->u.call.arg_count = acnt;
        return e;
    }
    if (p->allow_struct_literal) {
        if (p_try_type_args_before(p, TOK_LBRACE, &targs, &tcnt)) {
            return p_struct_init(p, name, targs, tcnt);
        }
        if (p->current.kind == TOK_LBRACE) {
            return p_struct_init(p, name, NULL, 0);
        }
    }
    Expr *e = ARENA_NEW(p->arena, Expr);
    e->kind = EX_VAR;
    e->span = name.span;
    e->u.text = name;
    return e;
}

/* Look past a possible type without building an AST for an ordinary list or borrow. */
static bool sequence_prefix(Parser *p) {
    if (!p->allow_struct_literal) return false;
    Parser q = *p;
    if (q.current.kind == TOK_AMP) {
        if (!p_expect(&q, TOK_AMP, NULL)) return false;
        if (q.current.kind == TOK_BANG && !p_expect(&q, TOK_BANG, NULL)) return false;
        if (!p_has_word(&q, NAME_SLICE_TYPE) || !p_expect(&q, TOK_IDENT, NULL)) return false;
    }
    if (q.current.kind != TOK_LBRACKET) return false;
    uint32_t depth = 0;
    do {
        TokenKind kind = q.current.kind;
        if (kind == TOK_LBRACKET) depth++;
        if (kind == TOK_RBRACKET) depth--;
        if (kind == TOK_EOF || !p_expect(&q, kind, NULL)) return false;
    } while (depth);
    return q.current.kind == TOK_LBRACE;
}

static Expr *p_sequence(Parser *p, TypeExpr *annotation) {
    Token open, close;
    TokenKind end = annotation ? TOK_RBRACE : TOK_RBRACKET;
    if (!p_expect(p, annotation ? TOK_LBRACE : TOK_LBRACKET, &open)) return NULL;
    uint32_t start = annotation ? annotation->span.start : open.span.start;
    Expr *e = ARENA_NEW(p->arena, Expr);
    SLIST_DECL(Expr *, elems, 16);
    while (p->current.kind != end) {
        Expr *item = p_expr(p);
        if (!item) goto fail;
        if (p->current.kind == TOK_SEMI) {
            if (!p_expect(p, TOK_SEMI, NULL)) goto fail;
            Expr *len = p_expr(p);
            if (!len || !p_expect(p, end, &close)) goto fail;
            SLIST_FREE(elems);
            e->kind = EX_ARRAY_REPEAT;
            e->span = (Span){start, close.span.end};
            e->u.array_repeat.value = item;
            e->u.array_repeat.len = len;
            e->u.array_repeat.annotation = annotation;
            return e;
        }
        SLIST_PUSH(elems, item);
        if (p->current.kind != TOK_COMMA) break;
        if (!p_expect(p, TOK_COMMA, NULL)) goto fail;
    }
    if (!p_expect(p, end, &close)) goto fail;
    e->kind = EX_ARRAY_LIT;
    e->span = (Span){start, close.span.end};
    e->u.list.annotation = annotation;
    SLIST_TO_ARENA(p->arena, Expr *, elems, e->u.list.elems, e->u.list.count);
    return e;
fail:
    SLIST_FREE(elems);
    return NULL;
}

static Expr *p_primary(Parser *p) {
    switch (p->current.kind) {
        case TOK_INTEGER: {
            Text t;
            if (!p_text(p, TOK_INTEGER, &t)) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_INT;
            e->span = t.span;
            e->u.text = t;
            return e;
        }
        case TOK_BYTE_LIT: {
            Text t;
            if (!p_text(p, TOK_BYTE_LIT, &t)) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_BYTE;
            e->span = t.span;
            e->u.byte_val = lexer_decode_byte(t.text);
            return e;
        }
        case TOK_CHAR_LIT: {
            Text t;
            if (!p_text(p, TOK_CHAR_LIT, &t)) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_CHAR;
            e->span = t.span;
            e->u.char_val = lexer_decode_char(t.text);
            return e;
        }
        case TOK_HAS_FEATURE: {
            Span sp = p->current.span;
            bool val = false;
            if (!p_feature_query(p, &val)) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_BOOL;
            e->span = sp;
            e->u.bool_val = val;
            return e;
        }
        case TOK_TRUE:
        case TOK_FALSE: {
            bool val = (p->current.kind == TOK_TRUE);
            Token tok;
            if (!p_expect(p, p->current.kind, &tok)) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_BOOL;
            e->span = tok.span;
            e->u.bool_val = val;
            return e;
        }
        case TOK_NONE_LIT: {
            Token tok;
            if (!p_expect(p, TOK_NONE_LIT, &tok)) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_NONE;
            e->span = tok.span;
            return e;
        }
        case TOK_STRING: {
            Text raw;
            if (!p_text(p, TOK_STRING, &raw)) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_STRING;
            e->span = raw.span;
            e->u.text = (Text){lexer_string_text(raw.text), raw.span};
            return e;
        }
        case TOK_CAST: {
            Token tok;
            if (!p_expect(p, TOK_CAST, &tok)) return NULL;
            if (!p_expect(p, TOK_LPAREN, NULL)) return NULL;
            TypeExpr *ty = p_type_expr(p);
            if (!ty) return NULL;
            if (!p_expect(p, TOK_COMMA, NULL)) return NULL;
            Expr *val = p_expr(p);
            if (!val) return NULL;
            Token rp;
            if (!p_expect(p, TOK_RPAREN, &rp)) return NULL;
            uint32_t end = rp.span.end;
            if (!call_scope_end(p, end, &end)) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_CAST;
            e->span = (Span){tok.span.start, end};
            e->u.cast.ty = ty;
            e->u.cast.value = val;
            return e;
        }
        case TOK_INTRINSIC: {
            Text callee;
            if (!p_text(p, TOK_INTRINSIC, &callee)) return NULL;
            TypeExpr **targs = NULL;
            uint32_t tcnt = 0;
            p_try_type_args_before_call(p, &targs, &tcnt);
            Expr **args = NULL;
            uint32_t acnt = 0, end = 0;
            if (!p_arguments(p, &args, &acnt, &end)) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_CALL;
            e->span = (Span){callee.span.start, end};
            e->u.call.callee = callee;
            e->u.call.type_args = targs;
            e->u.call.type_arg_count = tcnt;
            e->u.call.args = args;
            e->u.call.arg_count = acnt;
            return e;
        }
        case TOK_IDENT:
        case TOK_DOT:
            return p_ident_expr(p);
        case TOK_LBRACKET:
            return p_sequence(p, NULL);
        case TOK_PIPE:
        case TOK_OR_OR:
            return p_closure(p);
        case TOK_LPAREN: {
            Token lp;
            if (!p_expect(p, TOK_LPAREN, &lp)) return NULL;
            Expr *first = p_expr(p);
            if (!first) return NULL;
            if (p->current.kind != TOK_COMMA) {
                if (!p_expect(p, TOK_RPAREN, NULL)) return NULL;
                return first;
            }
            SLIST_DECL(Expr *, elems, 8);
            SLIST_PUSH(elems, first);
            while (p->current.kind == TOK_COMMA) {
                if (!p_expect(p, TOK_COMMA, NULL)) { SLIST_FREE(elems); return NULL; }
                if (p->current.kind != TOK_RPAREN) {
                    Expr *el = p_expr(p);
                    if (!el) { SLIST_FREE(elems); return NULL; }
                    SLIST_PUSH(elems, el);
                }
            }
            Token rp;
            if (!p_expect(p, TOK_RPAREN, &rp)) { SLIST_FREE(elems); return NULL; }
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_TUPLE;
            e->span = (Span){lp.span.start, rp.span.end};
            SLIST_TO_ARENA(p->arena, Expr *, elems, e->u.list.elems, e->u.list.count);
            return e;
        }
        default:
            p_unexpected(p, "an expression");
            return NULL;
    }
}

static Expr *p_postfix(Parser *p, Expr *expr) {
    if (!expr) return NULL;
    for (;;) {
        switch (p->current.kind) {
            case TOK_DOT: {
                if (!p_expect(p, TOK_DOT, NULL)) return NULL;
                Text field;
                if (p->current.kind == TOK_INTEGER) {
                    if (!p_text(p, TOK_INTEGER, &field)) return NULL;
                } else {
                    if (!p_text(p, TOK_IDENT, &field)) return NULL;
                }
                TypeExpr **targs = NULL;
                uint32_t tcnt = 0;
                bool has_targs = p_try_type_args_before_call(p, &targs, &tcnt);
                if (has_targs || p->current.kind == TOK_LPAREN) {
                    Expr **args = NULL;
                    uint32_t acnt = 0, end = 0;
                    if (!p_arguments(p, &args, &acnt, &end)) return NULL;
                    Expr *qc = ARENA_NEW(p->arena, Expr);
                    qc->kind = EX_QUAL_CALL;
                    qc->span = (Span){expr->span.start, end};
                    qc->u.qual_call.target = expr;
                    qc->u.qual_call.member = field;
                    qc->u.qual_call.type_args = targs;
                    qc->u.qual_call.type_arg_count = tcnt;
                    qc->u.qual_call.args = args;
                    qc->u.qual_call.arg_count = acnt;
                    expr = qc;
                } else {
                    Expr *fe = ARENA_NEW(p->arena, Expr);
                    fe->kind = EX_FIELD;
                    fe->span = (Span){expr->span.start, field.span.end};
                    fe->u.field.target = expr;
                    fe->u.field.field = field;
                    expr = fe;
                }
                break;
            }
            case TOK_LBRACKET: {
                if (!p_expect(p, TOK_LBRACKET, NULL)) return NULL;
                if (p->current.kind == TOK_DOT_DOT) {
                    expr = p_slice_from(p, expr->span.start, expr, NULL, false);
                    if (!expr) return NULL;
                } else {
                    Expr *first = p_expr(p);
                    if (!first) return NULL;
                    if (p->current.kind == TOK_DOT_DOT) {
                        expr = p_slice_from(p, expr->span.start, expr, first, false);
                        if (!expr) return NULL;
                    } else {
                        Token rb;
                        if (!p_expect(p, TOK_RBRACKET, &rb)) return NULL;
                        Expr *ie = ARENA_NEW(p->arena, Expr);
                        ie->kind = EX_INDEX;
                        ie->span = (Span){expr->span.start, rb.span.end};
                        ie->u.index.target = expr;
                        ie->u.index.index = first;
                        expr = ie;
                    }
                }
                if (expr->kind == EX_INDEX && p->current.kind == TOK_LPAREN) {
                    Expr **args = NULL;
                    uint32_t acnt = 0, end = 0;
                    if (!p_arguments(p, &args, &acnt, &end)) return NULL;
                    Expr *vc = ARENA_NEW(p->arena, Expr);
                    vc->kind = EX_VALUE_CALL;
                    vc->span = (Span){expr->span.start, end};
                    vc->u.value_call.callee = expr;
                    vc->u.value_call.args = args;
                    vc->u.value_call.arg_count = acnt;
                    expr = vc;
                }
                break;
            }
            case TOK_BANG: {
                Token tok;
                if (!p_expect(p, TOK_BANG, &tok)) return NULL;
                Expr *me = ARENA_NEW(p->arena, Expr);
                me->kind = EX_MUST;
                me->span = (Span){expr->span.start, tok.span.end};
                me->u.unary = expr;
                expr = me;
                break;
            }
            case TOK_QUESTION: {
                Token tok;
                if (!p_expect(p, TOK_QUESTION, &tok)) return NULL;
                Expr *te = ARENA_NEW(p->arena, Expr);
                te->kind = EX_TRY;
                te->span = (Span){expr->span.start, tok.span.end};
                te->u.unary = expr;
                expr = te;
                break;
            }
            default:
                return expr;
        }
    }
}

static Expr *p_borrow_index(Parser *p, uint32_t start, Text name, Text fld, bool is_mut) {
    if (!p_expect(p, TOK_LBRACKET, NULL)) return NULL;
    Expr *target = ARENA_NEW(p->arena, Expr);
    if (fld.span.end) {
        // Borrow the field itself so an inline array is never copied out of its owner.
        target->kind = EX_BORROW_FIELD;
        target->span = (Span){start, fld.span.end};
        target->u.borrow_field.base = name;
        target->u.borrow_field.field = fld;
        target->u.borrow_field.is_mut = false;
    } else {
        target->kind = EX_VAR;
        target->span = name.span;
        target->u.text = name;
    }
    Expr *idx = NULL;
    if (p->current.kind != TOK_DOT_DOT && !(idx = p_expr(p))) return NULL;
    if (p->current.kind == TOK_DOT_DOT) return p_slice_from(p, start, target, idx, is_mut);
    Token rb;
    if (!p_expect(p, TOK_RBRACKET, &rb)) return NULL;
    Expr *e = ARENA_NEW(p->arena, Expr);
    e->kind = EX_BORROW_INDEX;
    e->span = (Span){start, rb.span.end};
    e->u.borrow_index.target = target;
    e->u.borrow_index.index = idx;
    e->u.borrow_index.is_mut = is_mut;
    return e;
}

static Expr *p_unary(Parser *p) {
    if ((p->current.kind == TOK_LBRACKET || p->current.kind == TOK_AMP) && sequence_prefix(p)) {
        TypeExpr *ty = p_type_expr(p);
        return ty ? p_postfix(p, p_sequence(p, ty)) : NULL;
    }
    switch (p->current.kind) {
        case TOK_COMPTIME: {
            Token tok;
            if (!p_expect(p, TOK_COMPTIME, &tok)) return NULL;
            Expr *inner = p_unary(p);
            if (!inner) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_COMPTIME;
            e->span = (Span){tok.span.start, inner->span.end};
            e->u.unary = inner;
            return e;
        }
        case TOK_BANG: {
            Token tok;
            if (!p_expect(p, TOK_BANG, &tok)) return NULL;
            Expr *inner = p_unary(p);
            if (!inner) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_NOT;
            e->span = (Span){tok.span.start, inner->span.end};
            e->u.unary = inner;
            return e;
        }
        case TOK_STAR: {
            Token tok;
            if (!p_expect(p, TOK_STAR, &tok)) return NULL;
            Expr *inner = p_unary(p);
            if (!inner) return NULL;
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = EX_DEREF;
            e->span = (Span){tok.span.start, inner->span.end};
            e->u.unary = inner;
            return e;
        }
        case TOK_AMP: {
            Token tok;
            if (!p_expect(p, TOK_AMP, &tok)) return NULL;
            uint32_t start = tok.span.start;
            bool is_mut = false;
            if (p->current.kind == TOK_BANG) {
                if (!p_expect(p, TOK_BANG, NULL)) return NULL;
                is_mut = true;
            }
            Text name;
            if (!p_text(p, TOK_IDENT, &name)) return NULL;
            Text fld = {0};
            if (p->current.kind == TOK_DOT) {
                if (!p_expect(p, TOK_DOT, NULL) || !p_text(p, TOK_IDENT, &fld)) return NULL;
                if (p->current.kind != TOK_LBRACKET) {
                    Expr *e = ARENA_NEW(p->arena, Expr);
                    e->kind = EX_BORROW_FIELD;
                    e->span = (Span){start, fld.span.end};
                    e->u.borrow_field.base = name;
                    e->u.borrow_field.field = fld;
                    e->u.borrow_field.is_mut = is_mut;
                    return e;
                }
            }
            if (p->current.kind == TOK_LBRACKET) {
                return p_borrow_index(p, start, name, fld, is_mut);
            }
            Expr *e = ARENA_NEW(p->arena, Expr);
            e->kind = is_mut ? EX_BORROW_MUT : EX_BORROW;
            e->span = (Span){start, name.span.end};
            e->u.text = name;
            return e;
        }
        default:
            return p_postfix(p, p_primary(p));
    }
}
