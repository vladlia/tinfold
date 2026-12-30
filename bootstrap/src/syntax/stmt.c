#include "ast.h"

bool p_block(Parser *p, Stmt ***out_stmts, uint32_t *out_count) {
    if (!p_expect(p, TOK_LBRACE, NULL)) return false;
    SLIST_DECL(Stmt *, stmts, 16);
    while (p->current.kind != TOK_RBRACE && p->current.kind != TOK_EOF) {
        Stmt *st = p_statement(p);
        if (!st) { SLIST_FREE(stmts); return false; }
        SLIST_PUSH(stmts, st);
    }
    if (!p_expect(p, TOK_RBRACE, NULL)) { SLIST_FREE(stmts); return false; }
    SLIST_TO_ARENA(p->arena, Stmt *, stmts, *out_stmts, *out_count);
    return true;
}

static bool p_optional_else(Parser *p, bool *has_else, Stmt ***out_body, uint32_t *out_count) {
    *has_else = false;
    *out_body = NULL;
    *out_count = 0;
    if (p->current.kind != TOK_ELSE) return true;
    if (!p_expect(p, TOK_ELSE, NULL)) return false;
    *has_else = true;
    if (p->current.kind == TOK_IF || p->current.kind == TOK_COMPTIME) {
        Stmt *s = p_statement(p);
        if (!s) return false;
        Stmt **arr = ARENA_ARR_RAW(p->arena, Stmt *, 1);
        arr[0] = s;
        *out_body = arr;
        *out_count = 1;
        return true;
    }
    return p_block(p, out_body, out_count);
}

static bool p_parse_pat_literal(Parser *p, PatLiteral *out) {
    memset(out, 0, sizeof(*out));
    switch (p->current.kind) {
        case TOK_INTEGER: {
            Text t;
            if (!p_text(p, TOK_INTEGER, &t)) return false;
            out->kind = PAT_LIT_INT;
            out->span = t.span;
            out->u.text = t;
            return true;
        }
        case TOK_BYTE_LIT: {
            Text raw;
            if (!p_text(p, TOK_BYTE_LIT, &raw)) return false;
            out->kind = PAT_LIT_BYTE;
            out->span = raw.span;
            out->u.byte_val = lexer_decode_byte(raw.text);
            return true;
        }
        case TOK_CHAR_LIT: {
            Text raw;
            if (!p_text(p, TOK_CHAR_LIT, &raw)) return false;
            out->kind = PAT_LIT_CHAR;
            out->span = raw.span;
            out->u.char_val = lexer_decode_char(raw.text);
            return true;
        }
        case TOK_TRUE: {
            Token tok;
            if (!p_expect(p, TOK_TRUE, &tok)) return false;
            out->kind = PAT_LIT_BOOL;
            out->span = tok.span;
            out->u.bool_val = true;
            return true;
        }
        case TOK_FALSE: {
            Token tok;
            if (!p_expect(p, TOK_FALSE, &tok)) return false;
            out->kind = PAT_LIT_BOOL;
            out->span = tok.span;
            out->u.bool_val = false;
            return true;
        }
        default:
            return p_unexpected(p, "a literal");
    }
}

static bool p_optional_pat_binding(Parser *p, uint32_t default_end, bool *has_bind, Text *bind, uint32_t *out_end) {
    if (p->current.kind == TOK_LPAREN) {
        if (!p_expect(p, TOK_LPAREN, NULL)) return false;
        if (!p_text(p, TOK_IDENT, bind)) return false;
        Token rp;
        if (!p_expect(p, TOK_RPAREN, &rp)) return false;
        *has_bind = true;
        *out_end = rp.span.end;
        return true;
    }
    *has_bind = false;
    *out_end = default_end;
    return true;
}

static bool p_pattern_fields(Parser *p, NamePair **out_fields, uint32_t *out_count) {
    if (!p_expect(p, TOK_LBRACE, NULL)) return false;
    SLIST_DECL(NamePair, fields, 8);
    while (p->current.kind != TOK_RBRACE) {
        if (p->current.kind == TOK_DOT_DOT) {
            if (!p_expect(p, TOK_DOT_DOT, NULL)) { SLIST_FREE(fields); return false; }
            break;
        }
        Text name;
        if (!p_text(p, TOK_IDENT, &name)) { SLIST_FREE(fields); return false; }
        Text binding = name;
        if (p->current.kind == TOK_EQ) {
            if (!p_expect(p, TOK_EQ, NULL)) { SLIST_FREE(fields); return false; }
            if (!p_text(p, TOK_IDENT, &binding)) { SLIST_FREE(fields); return false; }
        }
        NamePair np = {name, binding};
        SLIST_PUSH(fields, np);
        if (p->current.kind != TOK_COMMA) break;
        if (!p_expect(p, TOK_COMMA, NULL)) { SLIST_FREE(fields); return false; }
    }
    SLIST_TO_ARENA(p->arena, NamePair, fields, *out_fields, *out_count);
    return true;
}

static bool p_parse_match_pat(Parser *p, bool allow_fields, MatchPat *out) {
    memset(out, 0, sizeof(*out));
    if (p_at_wildcard(p)) {
        Text tok;
        if (!p_text(p, TOK_IDENT, &tok)) return false;
        out->kind = MP_WILDCARD;
        out->span = tok.span;
        return true;
    }
    if (p->current.kind == TOK_INTEGER || p->current.kind == TOK_BYTE_LIT ||
        p->current.kind == TOK_CHAR_LIT || p->current.kind == TOK_TRUE ||
        p->current.kind == TOK_FALSE) {
        PatLiteral lo;
        if (!p_parse_pat_literal(p, &lo)) return false;
        if (lo.kind != PAT_LIT_BOOL &&
            (p->current.kind == TOK_DOT_DOT || p->current.kind == TOK_DOT_DOT_EQ)) {
            bool inc = (p->current.kind == TOK_DOT_DOT_EQ);
            if (!p_expect(p, p->current.kind, NULL)) return false;
            PatLiteral hi;
            if (!p_parse_pat_literal(p, &hi)) return false;
            out->kind = MP_RANGE;
            out->span = (Span){lo.span.start, hi.span.end};
            out->u.range.lo = lo;
            out->u.range.hi = hi;
            out->u.range.inclusive = inc;
            return true;
        }
        out->kind = MP_LITERAL;
        out->span = lo.span;
        out->u.lit = lo;
        return true;
    }
    TokenKind pk = TOK_EOF;
    bool is_type_pat = (p->current.kind == TOK_AMP || p->current.kind == TOK_QUESTION ||
                        p->current.kind == TOK_LBRACKET || p->current.kind == TOK_FUN);
    if (!is_type_pat && p->current.kind == TOK_IDENT) {
        if (!p_peek_kind(p, &pk)) return false;
        if (pk == TOK_LBRACKET) is_type_pat = true;
    }
    if (is_type_pat) {
        TypeExpr *ty = p_type_expr(p);
        if (!ty) return false;
        bool has_b = false;
        Text bind;
        uint32_t end = 0;
        if (!p_optional_pat_binding(p, ty->span.end, &has_b, &bind, &end)) return false;
        out->kind = MP_TYPE;
        out->span = (Span){ty->span.start, end};
        out->u.ty.ty = ty;
        out->u.ty.has_binding = has_b;
        out->u.ty.binding = bind;
        return true;
    }
    bool has_dot = (p->current.kind == TOK_DOT);
    if (!has_dot && p->current.kind == TOK_IDENT) {
        if (!p_peek_kind(p, &pk)) return false;
        if (pk == TOK_DOT) has_dot = true;
    }
    if (has_dot) {
        uint32_t start = p->current.span.start;
        if (p->current.kind == TOK_DOT) {
            if (!p_expect(p, TOK_DOT, NULL)) return false;
        }
        Text vname;
        if (!p_text(p, TOK_IDENT, &vname)) return false;
        while (p->current.kind == TOK_DOT) {
            if (!p_expect(p, TOK_DOT, NULL)) return false;
            if (!p_text(p, TOK_IDENT, &vname)) return false;
        }
        if (allow_fields && p->current.kind == TOK_LBRACE) {
            NamePair *fields = NULL;
            uint32_t fcnt = 0;
            if (!p_pattern_fields(p, &fields, &fcnt)) return false;
            Token rb;
            if (!p_expect(p, TOK_RBRACE, &rb)) return false;
            out->kind = MP_VARIANT;
            out->span = (Span){start, rb.span.end};
            out->u.variant.variant_name = vname;
            out->u.variant.fields = fields;
            out->u.variant.field_count = fcnt;
            out->u.variant.has_binding = false;
            return true;
        }
        bool has_b = false;
        Text bind;
        uint32_t end = 0;
        if (!p_optional_pat_binding(p, vname.span.end, &has_b, &bind, &end)) return false;
        out->kind = MP_VARIANT;
        out->span = (Span){start, end};
        out->u.variant.variant_name = vname;
        out->u.variant.has_binding = has_b;
        out->u.variant.binding = bind;
        return true;
    }
    if (p->current.kind == TOK_IDENT) {
        Text vname;
        if (!p_text(p, TOK_IDENT, &vname)) return false;
        bool has_b = false;
        Text bind;
        uint32_t end = 0;
        if (!p_optional_pat_binding(p, vname.span.end, &has_b, &bind, &end)) return false;
        out->kind = MP_VARIANT;
        out->span = (Span){vname.span.start, end};
        out->u.variant.variant_name = vname;
        out->u.variant.has_binding = has_b;
        out->u.variant.binding = bind;
        return true;
    }
    return p_unexpected(p, "a pattern");
}

bool p_parse_match_pats(Parser *p, bool allow_fields, MatchPat **out_pats, uint32_t *out_count) {
    SLIST_DECL(MatchPat, pats, 8);
    MatchPat first;
    if (!p_parse_match_pat(p, allow_fields, &first)) { SLIST_FREE(pats); return false; }
    SLIST_PUSH(pats, first);
    while (p->current.kind == TOK_PIPE) {
        if (!p_expect(p, TOK_PIPE, NULL)) { SLIST_FREE(pats); return false; }
        MatchPat next;
        if (!p_parse_match_pat(p, allow_fields, &next)) { SLIST_FREE(pats); return false; }
        SLIST_PUSH(pats, next);
    }
    SLIST_TO_ARENA(p->arena, MatchPat, pats, *out_pats, *out_count);
    return true;
}

Expr *p_finish_fallible_tail(Parser *p, Expr *expr) {
    if (p->current.kind == TOK_BANG) {
        Token tok;
        if (!p_expect(p, TOK_BANG, &tok)) return NULL;
        Expr *e = ARENA_NEW(p->arena, Expr);
        e->kind = EX_MUST;
        e->span = (Span){expr->span.start, tok.span.end};
        e->u.unary = expr;
        return e;
    }
    if (p->current.kind == TOK_QUESTION) {
        Token tok;
        if (!p_expect(p, TOK_QUESTION, &tok)) return NULL;
        Expr *e = ARENA_NEW(p->arena, Expr);
        e->kind = EX_TRY;
        e->span = (Span){expr->span.start, tok.span.end};
        e->u.unary = expr;
        return e;
    }
    if (p->current.kind == TOK_OR) {
        return p_or_tail(p, expr, false);
    }
    return expr;
}

static Stmt *p_call_stmt(Parser *p, Text name, TypeExpr **type_args, uint32_t ta_cnt) {
    Expr **args = NULL;
    uint32_t arg_cnt = 0, end = 0;
    if (!p_arguments(p, &args, &arg_cnt, &end)) return NULL;
    Span call_span = {name.span.start, end};
    if (p->current.kind == TOK_QUESTION || p->current.kind == TOK_BANG || p->current.kind == TOK_OR) {
        Expr *ce = ARENA_NEW(p->arena, Expr);
        ce->kind = EX_CALL;
        ce->span = call_span;
        ce->u.call.callee = name;
        ce->u.call.type_args = type_args;
        ce->u.call.type_arg_count = ta_cnt;
        ce->u.call.args = args;
        ce->u.call.arg_count = arg_cnt;
        ce = p_finish_fallible_tail(p, ce);
        if (!ce) return NULL;
        Stmt *st = ARENA_NEW(p->arena, Stmt);
        st->kind = ST_EXPR;
        st->span = ce->span;
        st->u.expr = ce;
        return st;
    }
    Stmt *st = ARENA_NEW(p->arena, Stmt);
    st->kind = ST_CALL;
    st->span = call_span;
    st->u.call.callee = name;
    st->u.call.type_args = type_args;
    st->u.call.type_arg_count = ta_cnt;
    st->u.call.args = args;
    st->u.call.arg_count = arg_cnt;
    return st;
}

static Stmt *p_dot_stmt(Parser *p, Text name) {
    if (!p_expect(p, TOK_DOT, NULL)) return NULL;
    Text member;
    if (!p_text(p, TOK_IDENT, &member)) return NULL;
    if (p->current.kind == TOK_EQ) {
        if (!p_expect(p, TOK_EQ, NULL)) return NULL;
        Expr *val = p_expr(p);
        if (!val) return NULL;
        Stmt *st = ARENA_NEW(p->arena, Stmt);
        st->kind = ST_FIELD_ASSIGN;
        st->span = (Span){name.span.start, val->span.end};
        st->u.field_assign.target = name;
        st->u.field_assign.field = member;
        st->u.field_assign.value = val;
        return st;
    }
    TypeExpr **targs = NULL;
    uint32_t tcnt = 0;
    p_try_type_args_before_call(p, &targs, &tcnt);
    if (tcnt == 0 && p->current.kind == TOK_LBRACKET) {
        if (!p_expect(p, TOK_LBRACKET, NULL)) return NULL;
        Expr *idx = p_expr(p);
        if (!idx) return NULL;
        if (!p_expect(p, TOK_RBRACKET, NULL)) return NULL;
        if (!p_expect(p, TOK_EQ, NULL)) return NULL;
        Expr *val = p_expr(p);
        if (!val) return NULL;
        Expr *var_e = ARENA_NEW(p->arena, Expr);
        var_e->kind = EX_VAR;
        var_e->span = name.span;
        var_e->u.text = name;
        Expr *fld_e = ARENA_NEW(p->arena, Expr);
        fld_e->kind = EX_FIELD;
        fld_e->span = (Span){name.span.start, member.span.end};
        fld_e->u.field.target = var_e;
        fld_e->u.field.field = member;
        Stmt *st = ARENA_NEW(p->arena, Stmt);
        st->kind = ST_INDEX_ASSIGN;
        st->span = (Span){name.span.start, val->span.end};
        st->u.index_assign.target = fld_e;
        st->u.index_assign.index = idx;
        st->u.index_assign.value = val;
        return st;
    }
    Expr **args = NULL;
    uint32_t acnt = 0, end = 0;
    if (!p_arguments(p, &args, &acnt, &end)) return NULL;
    Expr *var_e = ARENA_NEW(p->arena, Expr);
    var_e->kind = EX_VAR;
    var_e->span = name.span;
    var_e->u.text = name;
    Expr *qc = ARENA_NEW(p->arena, Expr);
    qc->kind = EX_QUAL_CALL;
    qc->span = (Span){name.span.start, end};
    qc->u.qual_call.target = var_e;
    qc->u.qual_call.member = member;
    qc->u.qual_call.type_args = targs;
    qc->u.qual_call.type_arg_count = tcnt;
    qc->u.qual_call.args = args;
    qc->u.qual_call.arg_count = acnt;
    qc = p_finish_fallible_tail(p, qc);
    if (!qc) return NULL;
    Stmt *st = ARENA_NEW(p->arena, Stmt);
    st->kind = ST_EXPR;
    st->span = qc->span;
    st->u.expr = qc;
    return st;
}

static Stmt *p_ident_stmt(Parser *p) {
    TokenKind pk = TOK_EOF;
    if (!p_peek_kind(p, &pk)) return NULL;
    if (pk == TOK_DOT) {
        ParserSave saved = parser_save(p);
        Diag tmp = {0};
        Diag *old = p->diag;
        p->diag = &tmp;
        Text d1, d2;
        bool qualified = p_text(p, TOK_IDENT, &d1) && p_expect(p, TOK_DOT, NULL) &&
                         p_text(p, TOK_IDENT, &d2) && p->current.kind == TOK_DOT;
        p->diag = old;
        parser_restore(p, saved);
        if (qualified) {
            Expr *e = p_expr(p);
            if (!e) return NULL;
            if (!p_expect(p, TOK_SEMI, NULL)) return NULL;
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_EXPR;
            st->span = e->span;
            st->u.expr = e;
            return st;
        }
    }
    Text name;
    if (!p_text(p, TOK_IDENT, &name)) return NULL;
    Stmt *st = NULL;
    switch (p->current.kind) {
        case TOK_COLON: {
            if (!p_expect(p, TOK_COLON, NULL)) return NULL;
            TypeExpr *ty = p_type_expr(p);
            if (!ty) return NULL;
            if (!p_expect(p, TOK_EQ, NULL)) return NULL;
            Expr *val = p_expr(p);
            if (!val) return NULL;
            st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_LOCAL;
            st->span = (Span){name.span.start, val->span.end};
            st->u.local.name = name;
            st->u.local.ty = ty;
            st->u.local.value = val;
            break;
        }
        case TOK_COLON_EQ: {
            if (!p_expect(p, TOK_COLON_EQ, NULL)) return NULL;
            Expr *val = p_expr(p);
            if (!val) return NULL;
            st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_LOCAL;
            st->span = (Span){name.span.start, val->span.end};
            st->u.local.name = name;
            st->u.local.ty = NULL;
            st->u.local.value = val;
            break;
        }
        case TOK_EQ: {
            if (!p_expect(p, TOK_EQ, NULL)) return NULL;
            Expr *val = p_expr(p);
            if (!val) return NULL;
            st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_ASSIGN;
            st->span = (Span){name.span.start, val->span.end};
            st->u.assign.name = name;
            st->u.assign.value = val;
            break;
        }
        case TOK_LBRACKET: {
            TypeExpr **targs = NULL;
            uint32_t tcnt = 0;
            if (p_try_type_args_before_call(p, &targs, &tcnt)) {
                st = p_call_stmt(p, name, targs, tcnt);
                if (!st) return NULL;
            } else {
                if (!p_expect(p, TOK_LBRACKET, NULL)) return NULL;
                Expr *idx = p_expr(p);
                if (!idx) return NULL;
                if (!p_expect(p, TOK_RBRACKET, NULL)) return NULL;
                if (!p_expect(p, TOK_EQ, NULL)) return NULL;
                Expr *val = p_expr(p);
                if (!val) return NULL;
                Expr *var_e = ARENA_NEW(p->arena, Expr);
                var_e->kind = EX_VAR;
                var_e->span = name.span;
                var_e->u.text = name;
                st = ARENA_NEW(p->arena, Stmt);
                st->kind = ST_INDEX_ASSIGN;
                st->span = (Span){name.span.start, val->span.end};
                st->u.index_assign.target = var_e;
                st->u.index_assign.index = idx;
                st->u.index_assign.value = val;
            }
            break;
        }
        case TOK_DOT:
            st = p_dot_stmt(p, name);
            if (!st) return NULL;
            break;
        case TOK_LPAREN:
            st = p_call_stmt(p, name, NULL, 0);
            if (!st) return NULL;
            break;
        default:
            p_unexpected(p, "`:`, `:=`, `=`, `[`, `.`, or `(`");
            return NULL;
    }
    if (!p_expect(p, TOK_SEMI, NULL)) return NULL;
    return st;
}

Stmt *p_statement(Parser *p) {
    switch (p->current.kind) {
        case TOK_RETURN: {
            Token tok;
            if (!p_expect(p, TOK_RETURN, &tok)) return NULL;
            Expr *val = NULL;
            if (p->current.kind != TOK_SEMI) {
                val = p_expr(p);
                if (!val) return NULL;
            }
            Token semi;
            if (!p_expect(p, TOK_SEMI, &semi)) return NULL;
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_RETURN;
            st->span = (Span){tok.span.start, semi.span.end};
            st->u.ret_value = val;
            return st;
        }
        case TOK_LET: {
            Token tok;
            if (!p_expect(p, TOK_LET, &tok)) return NULL;
            Text dummy_ty;
            if (!p_text(p, TOK_IDENT, &dummy_ty)) return NULL;
            if (!p_expect(p, TOK_LBRACE, NULL)) return NULL;
            SLIST_DECL(NamePair, fields, 8);
            while (p->current.kind != TOK_RBRACE) {
                if (p_at_wildcard(p)) {
                    if (!p_expect(p, TOK_IDENT, NULL)) { SLIST_FREE(fields); return NULL; }
                } else {
                    Text f;
                    if (!p_text(p, TOK_IDENT, &f)) { SLIST_FREE(fields); return NULL; }
                    bool keep = true;
                    Text bind = f;
                    if (p->current.kind == TOK_COLON) {
                        if (!p_expect(p, TOK_COLON, NULL)) { SLIST_FREE(fields); return NULL; }
                        if (p_at_wildcard(p)) {
                            if (!p_expect(p, TOK_IDENT, NULL)) { SLIST_FREE(fields); return NULL; }
                            keep = false;
                        } else {
                            if (!p_text(p, TOK_IDENT, &bind)) { SLIST_FREE(fields); return NULL; }
                        }
                    }
                    if (keep) {
                        NamePair np = {f, bind};
                        SLIST_PUSH(fields, np);
                    }
                }
                if (p->current.kind != TOK_COMMA) break;
                if (!p_expect(p, TOK_COMMA, NULL)) { SLIST_FREE(fields); return NULL; }
            }
            if (!p_expect(p, TOK_RBRACE, NULL)) { SLIST_FREE(fields); return NULL; }
            if (!p_expect(p, TOK_EQ, NULL)) { SLIST_FREE(fields); return NULL; }
            Text owner;
            if (!p_text(p, TOK_IDENT, &owner)) { SLIST_FREE(fields); return NULL; }
            Token semi;
            if (!p_expect(p, TOK_SEMI, &semi)) { SLIST_FREE(fields); return NULL; }
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_DESTRUCTURE;
            st->span = (Span){tok.span.start, semi.span.end};
            st->u.destructure.owner = owner;
            SLIST_TO_ARENA(p->arena, NamePair, fields, st->u.destructure.fields, st->u.destructure.field_count);
            return st;
        }
        case TOK_IF: {
            Token tok;
            if (!p_expect(p, TOK_IF, &tok)) return NULL;
            TokenKind pk = TOK_EOF;
            if (p->current.kind == TOK_IDENT && p_peek_kind(p, &pk) && pk == TOK_COLON_EQ) {
                Text name;
                if (!p_text(p, TOK_IDENT, &name)) return NULL;
                if (!p_expect(p, TOK_COLON_EQ, NULL)) return NULL;
                Expr *val = p_expr_no_struct(p);
                if (!val) return NULL;
                Stmt **tb = NULL, **eb = NULL;
                uint32_t tc = 0, ec = 0;
                bool has_e = false;
                if (!p_block(p, &tb, &tc)) return NULL;
                if (!p_optional_else(p, &has_e, &eb, &ec)) return NULL;
                Stmt *st = ARENA_NEW(p->arena, Stmt);
                st->kind = ST_IF_LET;
                st->span = tok.span;
                st->u.if_let.name = name;
                st->u.if_let.value = val;
                st->u.if_let.then_body = tb;
                st->u.if_let.then_count = tc;
                st->u.if_let.has_else = has_e;
                st->u.if_let.else_body = eb;
                st->u.if_let.else_count = ec;
                return st;
            }
            Expr *cond = p_expr_no_struct(p);
            if (!cond) return NULL;
            Stmt **tb = NULL, **eb = NULL;
            uint32_t tc = 0, ec = 0;
            bool has_e = false;
            if (!p_block(p, &tb, &tc)) return NULL;
            if (!p_optional_else(p, &has_e, &eb, &ec)) return NULL;
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_IF;
            st->span = tok.span;
            st->u.if_stmt.cond = cond;
            st->u.if_stmt.then_body = tb;
            st->u.if_stmt.then_count = tc;
            st->u.if_stmt.has_else = has_e;
            st->u.if_stmt.else_body = eb;
            st->u.if_stmt.else_count = ec;
            return st;
        }
        case TOK_COMPTIME: {
            TokenKind pk = TOK_EOF;
            if (!p_peek_kind(p, &pk)) return NULL;
            if (pk == TOK_IF) {
                Token tok;
                if (!p_expect(p, TOK_COMPTIME, &tok)) return NULL;
                if (!p_expect(p, TOK_IF, NULL)) return NULL;
                Expr *cond = p_expr_no_struct(p);
                if (!cond) return NULL;
                Stmt **tb = NULL, **eb = NULL;
                uint32_t tc = 0, ec = 0;
                bool has_e = false;
                if (!p_block(p, &tb, &tc)) return NULL;
                if (!p_optional_else(p, &has_e, &eb, &ec)) return NULL;
                Stmt *st = ARENA_NEW(p->arena, Stmt);
                st->kind = ST_COMPTIME_IF;
                st->span = tok.span;
                st->u.if_stmt.cond = cond;
                st->u.if_stmt.then_body = tb;
                st->u.if_stmt.then_count = tc;
                st->u.if_stmt.has_else = has_e;
                st->u.if_stmt.else_body = eb;
                st->u.if_stmt.else_count = ec;
                return st;
            }
            if (pk == TOK_FOR) {
                Token tok;
                if (!p_expect(p, TOK_COMPTIME, &tok)) return NULL;
                if (!p_expect(p, TOK_FOR, NULL)) return NULL;
                Text first;
                if (!p_text(p, TOK_IDENT, &first)) return NULL;
                bool has_idx = false;
                Text idx_name = {0}, var_name = first;
                if (p->current.kind == TOK_COMMA) {
                    if (!p_expect(p, TOK_COMMA, NULL)) return NULL;
                    has_idx = true;
                    idx_name = first;
                    if (!p_text(p, TOK_IDENT, &var_name)) return NULL;
                }
                if (!p_expect(p, TOK_IN, NULL)) return NULL;
                Expr *first_e = p_expr_no_struct(p);
                if (!first_e) return NULL;
                bool is_range = false, inc = false;
                Expr *end_e = NULL;
                if (p->current.kind == TOK_DOT_DOT || p->current.kind == TOK_DOT_DOT_EQ) {
                    is_range = true;
                    inc = (p->current.kind == TOK_DOT_DOT_EQ);
                    if (!p_expect(p, p->current.kind, NULL)) return NULL;
                    end_e = p_expr_no_struct(p);
                    if (!end_e) return NULL;
                }
                Stmt **body = NULL;
                uint32_t bcnt = 0;
                if (!p_block(p, &body, &bcnt)) return NULL;
                Stmt *st = ARENA_NEW(p->arena, Stmt);
                st->kind = ST_COMPTIME_FOR;
                st->span = tok.span;
                st->u.comptime_for.has_index = has_idx;
                st->u.comptime_for.index = idx_name;
                st->u.comptime_for.var = var_name;
                st->u.comptime_for.is_range = is_range;
                st->u.comptime_for.inclusive = inc;
                st->u.comptime_for.start = first_e;
                st->u.comptime_for.end = end_e;
                st->u.comptime_for.body = body;
                st->u.comptime_for.body_count = bcnt;
                return st;
            }
            Expr *e = p_expr(p);
            if (!e) return NULL;
            if (!p_expect(p, TOK_SEMI, NULL)) return NULL;
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_EXPR;
            st->span = e->span;
            st->u.expr = e;
            return st;
        }
        case TOK_DEFER: {
            Token tok;
            if (!p_expect(p, TOK_DEFER, &tok)) return NULL;
            Stmt *inner = p_statement(p);
            if (!inner) return NULL;
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_DEFER;
            st->span = tok.span;
            st->u.defer_stmt = inner;
            return st;
        }
        case TOK_WITH: {
            Token tok;
            if (!p_expect(p, TOK_WITH, &tok)) return NULL;
            Text kind;
            if (!p_text(p, TOK_IDENT, &kind)) return NULL;
            if (str_eq_cstr(kind.text, NAME_ARENA_WORD)) {
                Text aname;
                if (!p_text(p, TOK_IDENT, &aname)) return NULL;
                if (p->current.kind == TOK_LPAREN) {
                    if (!p_expect(p, TOK_LPAREN, NULL)) return NULL;
                    if (!p_expr(p)) return NULL;
                    if (!p_expect(p, TOK_RPAREN, NULL)) return NULL;
                }
            } else if (!str_eq_cstr(kind.text, NAME_HEAP_WORD)) {
                diag_set(p->diag, "EXPECTED_TOKEN", kind.span,
                         "expected `arena` or `heap`, found `%.*s`", (int)kind.text.len, kind.text.ptr);
                return NULL;
            }
            Stmt **body = NULL;
            uint32_t bcnt = 0;
            if (!p_block(p, &body, &bcnt)) return NULL;
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_BLOCK;
            st->span = tok.span;
            st->u.block.stmts = body;
            st->u.block.count = bcnt;
            return st;
        }
        case TOK_FOR: {
            Token tok;
            if (!p_expect(p, TOK_FOR, &tok)) return NULL;
            TokenKind pk = TOK_EOF;
            if (p->current.kind == TOK_IDENT && p_peek_kind(p, &pk) && pk == TOK_IN) {
                Text var;
                if (!p_text(p, TOK_IDENT, &var)) return NULL;
                if (!p_expect(p, TOK_IN, NULL)) return NULL;
                Expr *start = p_expr_no_struct(p);
                if (!start) return NULL;
                if (!p_expect(p, TOK_DOT_DOT, NULL)) return NULL;
                Expr *end = p_expr_no_struct(p);
                if (!end) return NULL;
                Stmt **body = NULL;
                uint32_t bcnt = 0;
                if (!p_block(p, &body, &bcnt)) return NULL;
                Stmt *st = ARENA_NEW(p->arena, Stmt);
                st->kind = ST_FOR_RANGE;
                st->span = tok.span;
                st->u.for_range.var = var;
                st->u.for_range.start = start;
                st->u.for_range.end = end;
                st->u.for_range.body = body;
                st->u.for_range.body_count = bcnt;
                return st;
            }
            Expr *cond = p_expr_no_struct(p);
            if (!cond) return NULL;
            Stmt **body = NULL;
            uint32_t bcnt = 0;
            if (!p_block(p, &body, &bcnt)) return NULL;
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_FOR_WHILE;
            st->span = tok.span;
            st->u.for_while.cond = cond;
            st->u.for_while.body = body;
            st->u.for_while.body_count = bcnt;
            return st;
        }
        case TOK_MATCH: {
            Token tok;
            if (!p_expect(p, TOK_MATCH, &tok)) return NULL;
            Expr *scrut = p_expr_no_struct(p);
            if (!scrut) return NULL;
            if (!p_expect(p, TOK_LBRACE, NULL)) return NULL;
            SLIST_DECL(MatchArm, arms, 16);
            while (p->current.kind != TOK_RBRACE && p->current.kind != TOK_EOF) {
                MatchArm arm;
                if (!p_parse_match_pats(p, true, &arm.pats, &arm.pat_count)) { SLIST_FREE(arms); return NULL; }
                arm.span = (Span){arm.pats[0].span.start, arm.pats[arm.pat_count - 1].span.end};
                if (!p_expect(p, TOK_ARROW, NULL)) { SLIST_FREE(arms); return NULL; }
                if (!p_block(p, &arm.body, &arm.body_count)) { SLIST_FREE(arms); return NULL; }
                SLIST_PUSH(arms, arm);
            }
            if (!p_expect(p, TOK_RBRACE, NULL)) { SLIST_FREE(arms); return NULL; }
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_MATCH;
            st->span = tok.span;
            st->u.match_stmt.scrutinee = scrut;
            SLIST_TO_ARENA(p->arena, MatchArm, arms, st->u.match_stmt.arms, st->u.match_stmt.arm_count);
            return st;
        }
        case TOK_BREAK:
        case TOK_CONTINUE: {
            TokenKind k = p->current.kind;
            Token tok, semi;
            if (!p_expect(p, k, &tok)) return NULL;
            if (!p_expect(p, TOK_SEMI, &semi)) return NULL;
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = (k == TOK_BREAK) ? ST_BREAK : ST_CONTINUE;
            st->span = (Span){tok.span.start, semi.span.end};
            return st;
        }
        case TOK_INTRINSIC: {
            Text name;
            if (!p_text(p, TOK_INTRINSIC, &name)) return NULL;
            Stmt *st = p_call_stmt(p, name, NULL, 0);
            if (!st) return NULL;
            if (!p_expect(p, TOK_SEMI, NULL)) return NULL;
            return st;
        }
        case TOK_DOT: {
            Expr *e = p_expr(p);
            if (!e) return NULL;
            if (!p_expect(p, TOK_SEMI, NULL)) return NULL;
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_EXPR;
            st->span = e->span;
            st->u.expr = e;
            return st;
        }
        case TOK_STAR: {
            Token tok;
            if (!p_expect(p, TOK_STAR, &tok)) return NULL;
            Text name;
            if (!p_text(p, TOK_IDENT, &name)) return NULL;
            if (!p_expect(p, TOK_EQ, NULL)) return NULL;
            Expr *val = p_expr(p);
            if (!val) return NULL;
            if (!p_expect(p, TOK_SEMI, NULL)) return NULL;
            Stmt *st = ARENA_NEW(p->arena, Stmt);
            st->kind = ST_DEREF_ASSIGN;
            st->span = (Span){tok.span.start, val->span.end};
            st->u.assign.name = name;
            st->u.assign.value = val;
            return st;
        }
        default:
            return p_ident_stmt(p);
    }
}
