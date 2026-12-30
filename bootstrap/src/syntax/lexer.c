#include "ast.h"

typedef struct {
    const char *word;
    uint32_t len;
    TokenKind kind;
} KwEntry;

static const KwEntry KEYWORDS[] = {
    {"fun", 3, TOK_FUN},
    {"type", 4, TOK_TYPE},
    {"import", 6, TOK_IMPORT_KW},
    {"pub", 3, TOK_PUB},
    {"return", 6, TOK_RETURN},
    {"let", 3, TOK_LET},
    {"impl", 4, TOK_IMPL},
    {"trait", 5, TOK_TRAIT},
    {"for", 3, TOK_FOR},
    {"in", 2, TOK_IN},
    {"if", 2, TOK_IF},
    {"else", 4, TOK_ELSE},
    {"is", 2, TOK_IS},
    {"or", 2, TOK_OR},
    {"match", 5, TOK_MATCH},
    {"enum", 4, TOK_ENUM},
    {"struct", 6, TOK_STRUCT},
    {"error", 5, TOK_ERROR},
    {"defer", 5, TOK_DEFER},
    {"with", 4, TOK_WITH},
    {"break", 5, TOK_BREAK},
    {"continue", 8, TOK_CONTINUE},
    {"comptime", 8, TOK_COMPTIME},
    {"none", 4, TOK_NONE_LIT},
    {"true", 4, TOK_TRUE},
    {"false", 5, TOK_FALSE},
    {"@import", 7, TOK_IMPORT},
    {"@cast", 5, TOK_CAST},
    {"@internals", 10, TOK_AT_INTERNALS},
    {"@internal", 9, TOK_AT_INTERNAL},
    {"@inline", 7, TOK_AT_INLINE},
    {"@cold", 5, TOK_AT_COLD},
    {"@c_layout", 9, TOK_AT_CLAYOUT},
    {"@has_feature", 12, TOK_HAS_FEATURE},
};

static bool lookup_keyword(const char *s, uint32_t len, TokenKind *out) {
    for (size_t i = 0; i < sizeof(KEYWORDS) / sizeof(KEYWORDS[0]); i++) {
        if (KEYWORDS[i].len == len && memcmp(KEYWORDS[i].word, s, len) == 0) {
            *out = KEYWORDS[i].kind;
            return true;
        }
    }
    return false;
}

const char *tok_desc(TokenKind k) {
    switch (k) {
        case TOK_FUN: return "`fun`";
        case TOK_TYPE: return "`type`";
        case TOK_IMPORT_KW: return "`import`";
        case TOK_PUB: return "`pub`";
        case TOK_RETURN: return "`return`";
        case TOK_LET: return "`let`";
        case TOK_IMPL: return "`impl`";
        case TOK_TRAIT: return "`trait`";
        case TOK_FOR: return "`for`";
        case TOK_IN: return "`in`";
        case TOK_IF: return "`if`";
        case TOK_ELSE: return "`else`";
        case TOK_IS: return "`is`";
        case TOK_OR: return "`or`";
        case TOK_MATCH: return "`match`";
        case TOK_ENUM: return "`enum`";
        case TOK_STRUCT: return "`struct`";
        case TOK_ERROR: return "`error`";
        case TOK_DEFER: return "`defer`";
        case TOK_WITH: return "`with`";
        case TOK_BREAK: return "`break`";
        case TOK_CONTINUE: return "`continue`";
        case TOK_COMPTIME: return "`comptime`";
        case TOK_NONE_LIT: return "`none`";
        case TOK_TRUE: return "`true`";
        case TOK_FALSE: return "`false`";
        case TOK_IMPORT: return "`@import`";
        case TOK_CAST: return "`@cast`";
        case TOK_AT_INTERNALS: return "`@internals`";
        case TOK_AT_INTERNAL: return "`@internal`";
        case TOK_AT_INLINE: return "`@inline`";
        case TOK_AT_COLD: return "`@cold`";
        case TOK_AT_CLAYOUT: return "`@c_layout`";
        case TOK_HAS_FEATURE: return "`@has_feature`";
        case TOK_INTRINSIC: return "an intrinsic";
        case TOK_IDENT: return "an identifier";
        case TOK_INTEGER: return "an integer";
        case TOK_BYTE_LIT: return "a byte literal";
        case TOK_CHAR_LIT: return "a character literal";
        case TOK_STRING: return "a string";
        case TOK_ARROW: return "`->`";
        case TOK_COLON_EQ: return "`:=`";
        case TOK_DOT_DOT: return "`..`";
        case TOK_DOT_DOT_EQ: return "`..=`";
        case TOK_EQ_EQ: return "`==`";
        case TOK_BANG_EQ: return "`!=`";
        case TOK_LESS_EQ: return "`<=`";
        case TOK_GREATER_EQ: return "`>=`";
        case TOK_SHL: return "`<<`";
        case TOK_SHR: return "`>>`";
        case TOK_AND_AND: return "`&&`";
        case TOK_OR_OR: return "`||`";
        case TOK_PIPE: return "`|`";
        case TOK_CARET: return "`^`";
        case TOK_EQ: return "`=`";
        case TOK_LESS: return "`<`";
        case TOK_GREATER: return "`>`";
        case TOK_BANG: return "`!`";
        case TOK_QUESTION: return "`?`";
        case TOK_COLON: return "`:`";
        case TOK_COMMA: return "`,`";
        case TOK_SEMI: return "`;`";
        case TOK_DOT: return "`.`";
        case TOK_AMP: return "`&`";
        case TOK_PLUS: return "`+`";
        case TOK_MINUS: return "`-`";
        case TOK_STAR: return "`*`";
        case TOK_SLASH: return "`/`";
        case TOK_PERCENT: return "`%`";
        case TOK_LPAREN: return "`(`";
        case TOK_RPAREN: return "`)`";
        case TOK_LBRACE: return "`{`";
        case TOK_RBRACE: return "`}`";
        case TOK_LBRACKET: return "`[`";
        case TOK_RBRACKET: return "`]`";
        case TOK_EOF: return "end of file";
    }
    return "token";
}

static inline bool is_ascii_ws(uint8_t b) {
    return b == ' ' || b == '\t' || b == '\n' || b == '\r' || b == '\f';
}

static inline bool is_ascii_alpha(uint8_t b) {
    return (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z');
}

static inline bool is_ascii_digit(uint8_t b) {
    return b >= '0' && b <= '9';
}

static inline bool is_word_char(uint8_t b) {
    return is_ascii_alpha(b) || is_ascii_digit(b) || b == '_';
}

static uint32_t utf8_next_char(const char *s, uint32_t len, uint32_t *pos) {
    uint32_t i = *pos;
    if (i >= len) return 0;
    uint8_t b0 = (uint8_t)s[i];
    if (b0 < 0x80) {
        *pos = i + 1;
        return b0;
    } else if ((b0 & 0xE0) == 0xC0 && i + 1 < len) {
        *pos = i + 2;
        return ((uint32_t)(b0 & 0x1F) << 6) | ((uint32_t)(uint8_t)s[i + 1] & 0x3F);
    } else if ((b0 & 0xF0) == 0xE0 && i + 2 < len) {
        *pos = i + 3;
        return ((uint32_t)(b0 & 0x0F) << 12) | (((uint32_t)(uint8_t)s[i + 1] & 0x3F) << 6) |
               ((uint32_t)(uint8_t)s[i + 2] & 0x3F);
    } else if ((b0 & 0xF8) == 0xF0 && i + 3 < len) {
        *pos = i + 4;
        return ((uint32_t)(b0 & 0x07) << 18) | (((uint32_t)(uint8_t)s[i + 1] & 0x3F) << 12) |
               (((uint32_t)(uint8_t)s[i + 2] & 0x3F) << 6) | ((uint32_t)(uint8_t)s[i + 3] & 0x3F);
    }
    *pos = i + 1;
    return b0;
}

static uint32_t utf8_char_len(uint8_t b0) {
    if (b0 < 0x80) return 1;
    if ((b0 & 0xE0) == 0xC0) return 2;
    if ((b0 & 0xF0) == 0xE0) return 3;
    if ((b0 & 0xF8) == 0xF0) return 4;
    return 1;
}

static bool skip_block_comment(Lexer *lx, Diag *diag) {
    uint32_t start = lx->offset;
    lx->offset += 2;
    uint32_t depth = 1;
    while (lx->offset < lx->len && depth > 0) {
        if (lx->offset + 1 < lx->len && lx->source[lx->offset] == '/' && lx->source[lx->offset + 1] == '*') {
            depth++;
            lx->offset += 2;
        } else if (lx->offset + 1 < lx->len && lx->source[lx->offset] == '*' && lx->source[lx->offset + 1] == '/') {
            depth--;
            lx->offset += 2;
        } else {
            lx->offset++;
        }
    }
    if (depth > 0) {
        diag_set(diag, "LEX_UNTERMINATED_BLOCK_COMMENT", (Span){start, lx->offset}, "unterminated block comment");
        return false;
    }
    return true;
}

static void scan_word(Lexer *lx) {
    while (lx->offset < lx->len && is_word_char((uint8_t)lx->source[lx->offset])) {
        lx->offset++;
    }
}

static bool scan_string(Lexer *lx, uint32_t start, Diag *diag) {
    while (lx->offset < lx->len) {
        uint8_t b = (uint8_t)lx->source[lx->offset];
        if (b == '"') {
            lx->offset++;
            return true;
        }
        if (b == '\r' || b == '\n') break;
        if (b == '\\') {
            lx->offset += 2;
        } else {
            lx->offset++;
        }
    }
    if (lx->offset > lx->len) lx->offset = lx->len;
    diag_set(diag, "LEX_UNTERMINATED_STRING", (Span){start, lx->offset}, "unterminated string");
    return false;
}

static bool consume_to_quote_or_eol(Lexer *lx) {
    while (lx->offset < lx->len) {
        uint8_t b = (uint8_t)lx->source[lx->offset];
        if (b == '\r' || b == '\n') return false;
        lx->offset++;
        if (b == '\'') return true;
    }
    return false;
}

static bool scan_byte_literal(Lexer *lx, uint32_t start, Diag *diag) {
    lx->offset++; /* opening ' */
    if (lx->offset >= lx->len || lx->source[lx->offset] == '\r' || lx->source[lx->offset] == '\n') {
        diag_set(diag, "LEX_UNTERMINATED_BYTE_LITERAL", (Span){start, lx->offset}, "unterminated byte literal");
        return false;
    }
    uint8_t b = (uint8_t)lx->source[lx->offset];
    if (b == '\'') {
        lx->offset++;
        diag_set(diag, "LEX_INVALID_BYTE_LITERAL", (Span){start, lx->offset}, "empty byte literal");
        return false;
    }
    if (b == '\\') {
        lx->offset++;
        if (lx->offset >= lx->len || lx->source[lx->offset] == '\r' || lx->source[lx->offset] == '\n') {
            diag_set(diag, "LEX_UNTERMINATED_BYTE_LITERAL", (Span){start, lx->offset}, "unterminated byte literal");
            return false;
        }
        uint8_t esc = (uint8_t)lx->source[lx->offset];
        if (esc == 'n' || esc == 'r' || esc == 't' || esc == '\\' || esc == '\'' || esc == '0') {
            lx->offset++;
        } else {
            uint32_t cl = utf8_char_len(esc);
            if (lx->offset + cl > lx->len) cl = lx->len - lx->offset;
            const char *esc_ptr = lx->source + lx->offset;
            lx->offset += cl;
            consume_to_quote_or_eol(lx);
            diag_set(diag, "LEX_INVALID_BYTE_LITERAL", (Span){start, lx->offset},
                     "unsupported escape `\\%.*s` in byte literal", (int)cl, esc_ptr);
            return false;
        }
    } else if (b >= 0x20 && b <= 0x7e) {
        lx->offset++;
    } else {
        uint32_t cl = utf8_char_len(b);
        if (lx->offset + cl > lx->len) cl = lx->len - lx->offset;
        lx->offset += cl;
        consume_to_quote_or_eol(lx);
        diag_set(diag, "LEX_INVALID_BYTE_LITERAL", (Span){start, lx->offset},
                 "byte literal must be a single printable ASCII character or supported escape");
        return false;
    }

    if (lx->offset >= lx->len || lx->source[lx->offset] == '\r' || lx->source[lx->offset] == '\n') {
        diag_set(diag, "LEX_UNTERMINATED_BYTE_LITERAL", (Span){start, lx->offset}, "unterminated byte literal");
        return false;
    }
    if (lx->source[lx->offset] == '\'') {
        lx->offset++;
        return true;
    }
    if (consume_to_quote_or_eol(lx)) {
        diag_set(diag, "LEX_INVALID_BYTE_LITERAL", (Span){start, lx->offset}, "byte literal must contain a single byte");
    } else {
        diag_set(diag, "LEX_UNTERMINATED_BYTE_LITERAL", (Span){start, lx->offset}, "unterminated byte literal");
    }
    return false;
}

static bool scan_char_literal(Lexer *lx, uint32_t start, Diag *diag) {
    if (lx->offset < lx->len && lx->source[lx->offset] == '\\') {
        lx->offset += 2;
        if (lx->offset > lx->len) lx->offset = lx->len;
    }
    if (consume_to_quote_or_eol(lx)) return true;
    diag_set(diag, "LEX_UNEXPECTED_CHARACTER", (Span){start, lx->offset}, "unterminated character literal");
    return false;
}

bool lexer_next(Lexer *lx, Token *out, Diag *diag) {
    for (;;) {
        if (lx->offset < lx->len && is_ascii_ws((uint8_t)lx->source[lx->offset])) {
            lx->offset++;
            continue;
        }
        if (lx->offset + 1 < lx->len && lx->source[lx->offset] == '/' && lx->source[lx->offset + 1] == '/') {
            const char *nl = (const char *)memchr(lx->source + lx->offset, '\n', lx->len - lx->offset);
            lx->offset = nl ? (uint32_t)(nl - lx->source) : lx->len;
            continue;
        }
        if (lx->offset + 1 < lx->len && lx->source[lx->offset] == '/' && lx->source[lx->offset + 1] == '*') {
            if (!skip_block_comment(lx, diag)) return false;
            continue;
        }
        break;
    }
    uint32_t start = lx->offset;
    if (start >= lx->len) {
        out->kind = TOK_EOF;
        out->span = (Span){start, start};
        return true;
    }
    uint8_t b = (uint8_t)lx->source[start];
    lx->offset++;
    uint8_t next = (lx->offset < lx->len) ? (uint8_t)lx->source[lx->offset] : 0;
    TokenKind kind;
    switch (b) {
        case '(': kind = TOK_LPAREN; break;
        case ')': kind = TOK_RPAREN; break;
        case '{': kind = TOK_LBRACE; break;
        case '}': kind = TOK_RBRACE; break;
        case '[': kind = TOK_LBRACKET; break;
        case ']': kind = TOK_RBRACKET; break;
        case '?': kind = TOK_QUESTION; break;
        case '=':
            if (next == '=') { lx->offset++; kind = TOK_EQ_EQ; } else kind = TOK_EQ;
            break;
        case '!':
            if (next == '=') { lx->offset++; kind = TOK_BANG_EQ; } else kind = TOK_BANG;
            break;
        case '<':
            if (next == '=') { lx->offset++; kind = TOK_LESS_EQ; }
            else if (next == '<') { lx->offset++; kind = TOK_SHL; }
            else kind = TOK_LESS;
            break;
        case '>':
            if (next == '=') { lx->offset++; kind = TOK_GREATER_EQ; }
            else if (next == '>') { lx->offset++; kind = TOK_SHR; }
            else kind = TOK_GREATER;
            break;
        case '&':
            if (next == '&') { lx->offset++; kind = TOK_AND_AND; } else kind = TOK_AMP;
            break;
        case '|':
            if (next == '|') { lx->offset++; kind = TOK_OR_OR; } else kind = TOK_PIPE;
            break;
        case '^': kind = TOK_CARET; break;
        case ':':
            if (next == '=') { lx->offset++; kind = TOK_COLON_EQ; } else kind = TOK_COLON;
            break;
        case ',': kind = TOK_COMMA; break;
        case ';': kind = TOK_SEMI; break;
        case '.':
            if (next == '.') {
                lx->offset++;
                if (lx->offset < lx->len && lx->source[lx->offset] == '=') {
                    lx->offset++;
                    kind = TOK_DOT_DOT_EQ;
                } else {
                    kind = TOK_DOT_DOT;
                }
            } else {
                kind = TOK_DOT;
            }
            break;
        case '+': kind = TOK_PLUS; break;
        case '*': kind = TOK_STAR; break;
        case '/': kind = TOK_SLASH; break;
        case '%': kind = TOK_PERCENT; break;
        case '-':
            if (next == '>') { lx->offset++; kind = TOK_ARROW; } else kind = TOK_MINUS;
            break;
        case '@':
            scan_word(lx);
            if (!lookup_keyword(lx->source + start, lx->offset - start, &kind)) {
                kind = TOK_INTRINSIC;
            }
            break;
        case '"':
            if (!scan_string(lx, start, diag)) return false;
            kind = TOK_STRING;
            break;
        case '`':
            while (lx->offset < lx->len) {
                uint8_t c = (uint8_t)lx->source[lx->offset++];
                if (c == '`') break;
            }
            kind = TOK_IDENT;
            break;
        case '\'':
            if (!scan_char_literal(lx, start, diag)) return false;
            kind = TOK_CHAR_LIT;
            break;
        default:
            if (is_ascii_digit(b)) {
                scan_word(lx);
                kind = TOK_INTEGER;
            } else if (b == 'b' && next == '\'') {
                if (!scan_byte_literal(lx, start, diag)) return false;
                kind = TOK_BYTE_LIT;
            } else if (b == 'b' && next == '"') {
                lx->offset++;
                if (!scan_string(lx, start, diag)) return false;
                kind = TOK_STRING;
            } else if (is_ascii_alpha(b) || b == '_') {
                scan_word(lx);
                if (!lookup_keyword(lx->source + start, lx->offset - start, &kind)) {
                    kind = TOK_IDENT;
                }
            } else {
                uint32_t cl = utf8_char_len(b);
                if (start + cl > lx->len) cl = lx->len - start;
                lx->offset = start + cl;
                diag_set(diag, "LEX_UNEXPECTED_CHARACTER", (Span){start, lx->offset},
                         "unexpected character '%.*s'", (int)cl, lx->source + start);
                return false;
            }
            break;
    }
    out->kind = kind;
    out->span = (Span){start, lx->offset};
    return true;
}

Str lexer_string_text(Str spelling) {
    if (spelling.len >= 3 && spelling.ptr[0] == 'b') {
        spelling.ptr++;
        spelling.len--;
    }
    Str r = {spelling.ptr + 1, spelling.len - 2};
    return r;
}

static uint32_t hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return (uint32_t)(c - '0');
    if (c >= 'a' && c <= 'f') return (uint32_t)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (uint32_t)(c - 'A' + 10);
    return 0;
}

static uint32_t decode_escape(const char *s, uint32_t len, uint32_t *pos) {
    uint32_t c = utf8_next_char(s, len, pos);
    switch (c) {
        case 'n': return '\n';
        case 'r': return '\r';
        case 't': return '\t';
        case '0': return 0;
        case 'x': {
            uint32_t v = 0;
            for (int k = 0; k < 2 && *pos < len; k++) {
                v = (v << 4) | hex_val((uint8_t)s[(*pos)++]);
            }
            return v;
        }
        case 'u': {
            if (*pos < len && s[*pos] == '{') (*pos)++;
            uint32_t v = 0;
            while (*pos < len && s[*pos] != '}') {
                v = (v << 4) | hex_val((uint8_t)s[(*pos)++]);
            }
            if (*pos < len && s[*pos] == '}') (*pos)++;
            return v;
        }
        default: return c;
    }
}

static void push_utf8(Buf *out, uint32_t cp) {
    if (cp < 0x80) {
        buf_push_byte(out, (uint8_t)cp);
    } else if (cp < 0x800) {
        buf_push_byte(out, (uint8_t)(0xC0 | (cp >> 6)));
        buf_push_byte(out, (uint8_t)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        buf_push_byte(out, (uint8_t)(0xE0 | (cp >> 12)));
        buf_push_byte(out, (uint8_t)(0x80 | ((cp >> 6) & 0x3F)));
        buf_push_byte(out, (uint8_t)(0x80 | (cp & 0x3F)));
    } else {
        buf_push_byte(out, (uint8_t)(0xF0 | (cp >> 18)));
        buf_push_byte(out, (uint8_t)(0x80 | ((cp >> 12) & 0x3F)));
        buf_push_byte(out, (uint8_t)(0x80 | ((cp >> 6) & 0x3F)));
        buf_push_byte(out, (uint8_t)(0x80 | (cp & 0x3F)));
    }
}

uint32_t lexer_decode_char(Str spelling) {
    const char *s = spelling.ptr + 1;
    uint32_t len = spelling.len - 2;
    uint32_t pos = 0;
    uint32_t c = utf8_next_char(s, len, &pos);
    if (c == '\\') return decode_escape(s, len, &pos);
    return c;
}

void lexer_decode_string(Str contents, Buf *out) {
    uint32_t pos = 0;
    while (pos < contents.len) {
        uint32_t c = utf8_next_char(contents.ptr, contents.len, &pos);
        if (c == '\\') {
            bool is_hex = (pos < contents.len && contents.ptr[pos] == 'x');
            uint32_t v = decode_escape(contents.ptr, contents.len, &pos);
            if (is_hex) {
                buf_push_byte(out, (uint8_t)v);
            } else {
                push_utf8(out, v);
            }
        } else {
            push_utf8(out, c);
        }
    }
}

uint8_t lexer_decode_byte(Str spelling) {
    const char *inner = spelling.ptr + 2;
    uint32_t len = spelling.len - 3;
    if (len == 2 && inner[0] == '\\') {
        switch (inner[1]) {
            case 'n': return '\n';
            case 'r': return '\r';
            case 't': return '\t';
            case '\\': return '\\';
            case '\'': return '\'';
            case '0': return '\0';
            default: break;
        }
    }
    return (uint8_t)inner[0];
}
