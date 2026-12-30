#include "tree_sitter/parser.h"
#include <wctype.h>

enum TokenType {
  BLOCK_COMMENT,
  LEXEME_LITERAL,
  RAW_STRING_LITERAL,
};

void *tree_sitter_tinfold_external_scanner_create(void) { return NULL; }
void tree_sitter_tinfold_external_scanner_destroy(void *payload) { (void)payload; }
unsigned tree_sitter_tinfold_external_scanner_serialize(void *payload, char *buffer) {
  (void)payload;
  (void)buffer;
  return 0;
}
void tree_sitter_tinfold_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
  (void)payload;
  (void)buffer;
  (void)length;
}

static void advance(TSLexer *lexer) { lexer->advance(lexer, false); }
static void skip(TSLexer *lexer) { lexer->advance(lexer, true); }

// The opening slash has already been consumed.
static bool scan_block_comment(TSLexer *lexer) {
  if (lexer->lookahead != '*') {
    return false;
  }
  advance(lexer);

  unsigned depth = 1;
  while (depth > 0 && !lexer->eof(lexer)) {
    if (lexer->lookahead == '/') {
      advance(lexer);
      if (lexer->lookahead == '*') {
        advance(lexer);
        depth++;
      }
    } else if (lexer->lookahead == '*') {
      advance(lexer);
      if (lexer->lookahead == '/') {
        advance(lexer);
        depth--;
      }
    } else {
      advance(lexer);
    }
  }

  return depth == 0;
}

static bool scan_string(TSLexer *lexer) {
  while (!lexer->eof(lexer)) {
    int32_t ch = lexer->lookahead;
    advance(lexer);
    if (ch == '"') return true;
    if (ch == '\n' || ch == '\r') return false;
    if (ch == '\\') {
      switch (lexer->lookahead) {
        case 'n': case 'r': case 't': case '\\': case '"': case '0':
          advance(lexer);
          break;
        default:
          return false;
      }
    }
  }
  return false;
}

// Keep the entire literal opaque, including whitespace and comment extras.
static bool scan_lexeme_literal(TSLexer *lexer) {
  advance(lexer);
  if (lexer->lookahead != '[') return false;
  advance(lexer);

  // Outer bracket plus the compiler's interior nesting limit.
  char closing[1 + 256] = {']'};
  unsigned depth = 1;
  while (!lexer->eof(lexer)) {
    int32_t ch = lexer->lookahead;
    advance(lexer);
    switch (ch) {
      case '(':
      case '[':
      case '{':
        if (depth == sizeof closing) return false;
        closing[depth++] = ch == '(' ? ')' : ch == '[' ? ']' : '}';
        break;
      case ')':
      case ']':
      case '}':
        if (closing[--depth] != ch) return false;
        if (!depth) return true;
        break;
      case '"':
        if (!scan_string(lexer)) return false;
        break;
      case '/':
        if (lexer->lookahead == '/') {
          while (!lexer->eof(lexer) && lexer->lookahead != '\n') advance(lexer);
        } else if (lexer->lookahead == '*' && !scan_block_comment(lexer)) {
          return false;
        }
        break;
    }
  }
  return false;
}

// r"...", or r#"..."# closed by a quote and as many hashes as opened it.
static bool scan_raw_string(TSLexer *lexer) {
  advance(lexer);
  unsigned hashes = 0;
  while (lexer->lookahead == '#') {
    advance(lexer);
    hashes++;
  }
  if (lexer->lookahead != '"') return false;
  advance(lexer);

  while (!lexer->eof(lexer)) {
    bool quote = lexer->lookahead == '"';
    advance(lexer);
    if (!quote) continue;
    unsigned seen = 0;
    while (seen < hashes && lexer->lookahead == '#') {
      advance(lexer);
      seen++;
    }
    if (seen == hashes) return true;
  }
  return false;
}

bool tree_sitter_tinfold_external_scanner_scan(
  void *payload,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  (void)payload;
  while (iswspace(lexer->lookahead)) skip(lexer);

  if (lexer->lookahead == '@' && valid_symbols[LEXEME_LITERAL]) {
    lexer->result_symbol = LEXEME_LITERAL;
    return scan_lexeme_literal(lexer);
  }
  if (lexer->lookahead == 'r' && valid_symbols[RAW_STRING_LITERAL]) {
    lexer->result_symbol = RAW_STRING_LITERAL;
    return scan_raw_string(lexer);
  }
  if (lexer->lookahead == '/' && valid_symbols[BLOCK_COMMENT]) {
    lexer->result_symbol = BLOCK_COMMENT;
    advance(lexer);
    return scan_block_comment(lexer);
  }
  return false;
}
