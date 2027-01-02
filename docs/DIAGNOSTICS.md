# Tinfold diagnostics

Draft

This document specifies how the Tinfold compiler (`compiler/src/`) reports errors. The `diag_*` cases in `evals/mainline/` check every code and message variant below.

The C11 seed (`bootstrap/`) is out of scope. It keeps its existing `error[CODE]: message` plus `--> file:line:col` output and gains no new diagnostics ([Decisions](DECISIONS.md) §1). A known seed limitation: an error inside an imported module is reported against the root file's path.

## 1. Goals and non-goals

- Point at the exact file, line and column of every source error, and show the offending source with an underline.
- Keep output compact: one header line, the shown source lines, and optional notes.
- Give every diagnostic a stable numeric code. Evals match full golden output, so wording changes are deliberate and visible in review.
- Do not emit suggestions such as "did you mean". A note may state a fact about the rule that was broken, never a guess at the fix.
- Do not recover inside the lexer or the parser. Section 6 defines where the checker continues after an error.

### Planned diagnostic ranges

These design reservations are outside the implemented catalog. Register individual messages with their exact evals when implementing each feature.

| Range | Design |
| --- | --- |
| E0565–E0572 | [Equational dataflow](FLOW-EGRAPH.md) |

## 2. Diagnostic model

```text
Span       = { file: FileId, start: usize, end: usize }   -- half-open byte range [start, end)
Label      = { span: Span, text: bytes }                  -- text may be empty
Diagnostic = {
    code:      Code,              -- e.g. E0402
    message:   bytes,             -- header text, from the template in section 8
    primary:   Label,             -- exactly one, drawn with ^
    secondary: list of Label,     -- zero or more, drawn with -, any file
    notes:     list of bytes,     -- zero or more `note:` lines
}
```

Driver and internal errors (E09xx) have no span. They render as a header line only.

### Source map

The compiler keeps one source map for the whole compile:

| Field | Meaning |
| --- | --- |
| `id` | Dense `FileId`, in load order. The root file is 0. |
| `path` | The logical path from section 3.2. |
| `base` | Offset of the file's first byte in the shared source buffer, which holds every module back to back. |
| `line_starts` | Byte offset of the start of each line, relative to the file. Computed once when the file is loaded. |

Spans are global offsets into the shared buffer, so the file of any span is the module whose `[base, base + len)` contains it. Labels therefore need no file field. The lexer shifts spans to global offsets on the error path as well as the success path.

## 3. Positions

### 3.1 Line and column

- Lines are 1-based. LF and CRLF each end one line. A lone CR is not a line break.
- Columns are 1-based and count Unicode scalar values from the start of the line. A tab counts as one column. A multi-byte UTF-8 character counts as one column.
- The header location is the start of the primary span.
- A span always holds byte offsets. Only rendering converts them to columns.

### 3.2 Logical paths

| Source | Rendered path |
| --- | --- |
| Root file | The path exactly as given on the command line. |
| Sibling module | The path relative to the root file's directory, using `/`. Example: `support/scanner.tin`. |
| Standard library module | `std/<name>.tin`, whatever directory the driver found it in. |

These paths never depend on the checkout location, so golden files stay stable.

## 4. Rendering

### 4.1 Layout

```text
error[E0402]: duplicate local `count` at main.tin:9:5
 3 |     count: u8 = 1;
   |     ----- first declared here
 9 |     count: u8 = 2;
   |     ^^^^^ declared again here
note: a name can be declared once per block
```

1. **Header.** `error[<code>]: <message> at <path>:<line>:<col>`. A diagnostic with no span ends after `<message>`.
2. **Snippet.** The lines that hold primary and secondary labels in the primary's file, in ascending line order. Each line is shown once.
3. **Source row.** `<line number right-aligned to gutter width> | <source text>`. The gutter width is the number of digits in the largest line number shown in this diagnostic, plus one leading space. An empty source line renders as `<n> |` with no trailing space.
4. **Marker row.** Below its source row: `<gutter-width spaces> | <padding><markers> <label text>`. Primary markers are `^`, secondary markers are `-`. With no label text, the row ends at the last marker. Two labels on one line get one marker row each, ordered by start column.
5. **Gaps.** If two shown lines are exactly two apart, the line between them is shown as a plain source row. If they are further apart, a row of `...` (flush left) stands for the omitted lines.
6. **Labels in another file.** Each secondary label outside the primary's file renders after the snippet as `note: <label text> at <path>:<line>:<col>`, then a snippet of its own with the same rules.
7. **Notes.** Each note renders as `note: <text>`, flush left, after all snippets.
8. **Trailing whitespace.** No line ends in a space.

### 4.2 Markers and widths

- The marker starts under the span's start column. Its length is the span's display width: each scalar is 1 column and each tab is 4.
- A zero-width span draws one marker at its position.
- A span that crosses a line break is underlined from its start to the end of its first line, followed by `...` with no space: `^^^^^...`. Only the first line is shown.
- At end of input, the position is one column past the last character of the last line that holds any text. The header location uses the same position. This applies to the missing-`main` and unexpected-EOF cases.

### 4.3 Source text

- Tabs expand to 4 spaces in source rows. Marker padding expands the same tabs, so markers line up with the text above.
- A trailing `\r` is removed before rendering.
- Other bytes are printed unchanged. Source is valid UTF-8 by the time a snippet is rendered: invalid UTF-8 is reported as E0101 before any other diagnostic in that file.

### 4.4 Multiple diagnostics and summary

- Diagnostics are sorted by `(FileId, primary start)` and separated by one blank line.
- With two or more errors, a final line follows the last one, separated by a blank line: `error: aborting due to <n> errors`.
- After 20 errors the compiler stops collecting, and the final line reads `error: aborting after 20 errors (more not shown)`.
- A single error has no summary line.

### 4.5 Color

| Element | Style |
| --- | --- |
| `error[<code>]` | bold red |
| `: <message>` | bold |
| ` at <path>:<line>:<col>` | default |
| line numbers, ` | `, `...` | bold blue |
| `^` markers and primary label | bold red |
| `-` markers and secondary label | bold blue |
| `note:` | bold |

- Color is off by default. `--color=always` turns it on and `--color=never` turns it off. The flag goes before the file: `tinfold run --color=always main.tin`. Any other `--color` value is a usage error (E0901).
- Each styled element is wrapped in its own SGR sequence and followed by `ESC[0m`. A space or `:` outside a styled element is never inside the escape.
- Terminal detection and `NO_COLOR` are deferred: they need intrinsics (no `host_*` functions, [Decisions](DECISIONS.md) §3), which would also have to enter the seed. Add them with the planned `host_*` to intrinsics migration.

## 5. Exit codes

| Exit | Cause | Codes |
| --- | --- | --- |
| 0 | Success. | none, or E0816 or E0817 as a warning |
| 1 | Rejected source or formatting drift in check mode. Stdout is empty. | E01xx–E05xx, E07xx, E0814 |
| 2 | Usage, host I/O or internal failure. | E09xx |
| 3 | Unrecovered panic during `run`. Stdout holds whatever the program wrote before the panic. | E06xx |

Every exit with a nonzero code writes at least one diagnostic. The Tinfold compiler's silent `return 2` paths on failed allocations report E0999.

## 6. Collection and recovery

- **Lexer and parser.** Stop at the first error in a file. No later file is lexed or parsed. Only that one diagnostic is reported.
- **Module loading.** Stop at the first E03xx loading error (unknown module, import cycle).
- **Declarations.** Stop at the first declaration error (duplicates, invalid `main`, invalid enum representation).
- **Function bodies.** Check each function body until its first error, record that error, and continue with the next function. A body with an error is not lowered.
- **Cap.** Stop after 20 collected errors, as in section 4.4.
- **Order.** Collected errors are sorted by position: by file in load order, then by offset.
- **Panics.** A panic is reported once, through the panic reporter, then unwinds to its recovery boundary or ends the process. [Panics](RUNTIME.md#panics-and-recovery)

## 7. Message style

- A message starts lowercase, has no trailing period, and is one clause.
- Names, keywords, literals and types are wrapped in backticks.
- Types render in source syntax: `u8`, `&Slice[u8]`, `&!Slice[u8]`, `?u8`, `u8 ! IoErr`, `fun(u8) -> u16`, `Point`, `Shape.Circle`.
- "found" describes what the source contained: a token's description (section 8.2), or a type.
- A label is at most a few words and describes its own span: `first declared here`, `expected because of this annotation`.

## 8. Codes

The **Case** column names the eval that covers the row: `lex/invalid_utf8` is `evals/mainline/syntax/diag_lex_invalid_utf8.tin`. Each row needs a case. `scripts/diagnostics-coverage.sh` fails when a row's case is missing, or when a code appears in `compiler/src` but not in this table.

### 8.1 Lexer (E01xx)

| Code | Message | Labels | Notes | Case |
| --- | --- | --- | --- | --- |
| E0101 | `invalid UTF-8 byte 0x{hh}` | primary: the byte | none | `lex/invalid_utf8` |
| E0102 | ``unexpected character `{c}` `` | primary: the whole scalar | none | `lex/unexpected_char` |
| E0102 | same | `fmt/lex` |
| E0102 | same, for a non-ASCII scalar | same | none | `lex/unexpected_char_unicode` |
| E0103 | ``unknown directive `@{name}` `` | primary: the directive | none | `lex/unknown_directive`, `lex/literal_space` |
| E0104 | ``invalid integer literal `{text}` `` | primary: the literal | none | `lex/invalid_decimal`, `types/suffix_unknown`, `types/suffix_separator` |
| E0104 | same, for bad hex or an empty `0x` | same | none | `lex/invalid_hex`, `lex/empty_hex` |
| E0105 | `unterminated string` | primary: opening quote, `string starts here` | none | `lex/unterminated_string` |
| E0105 | same, at a line break | same | none | `lex/unterminated_string_newline` |
| E0105 | same, for `b"..."` | same | none | `lex/byte_string_unterminated` |
| E0106 | ``unsupported escape `\{c}` in string`` | primary: the `\` and the next scalar | ``supported escapes are `\n`, `\r`, `\t`, `\\`, `\"`, `\0` and `\u{HEX}` `` | `lex/string_escape`, `lex/literal_string`, `lex/hex_escape_string` |
| E0106 | ``unsupported escape `\{c}` in byte string`` | same | same, with `\xHH` in place of `\u{HEX}` | `lex/unicode_escape_byte_string` |
| E0107 | `unterminated byte literal` | primary: `b'`, `byte literal starts here` | none | `lex/unterminated_byte`, `lex/unterminated_byte_escape` |
| E0108 | `empty byte literal` | primary: the literal | none | `lex/byte_empty` |
| E0108 | ``unsupported escape `\{c}` in byte literal`` | primary: the literal | ``supported escapes are `\n`, `\r`, `\t`, `\\`, `\'`, `\0` and `\xHH` `` | `lex/byte_bad_escape` |
| E0108 | `byte literal must hold one printable ASCII byte` | primary: the literal | none | `lex/byte_non_ascii` |
| E0108 | same, for two or more bytes | same | none | `lex/byte_too_long`, `lex/hex_escape_extra` |
| E0109 | `unterminated block comment` | primary: `block comment starts here` | none | `lex/unterminated_block_comment`, `lex/literal_comment` |
| E0109 | same, for nested block comments | same | none | `lex/unterminated_nested_block_comment` |
| E0111 | `expected a nonempty backtick-quoted name` | primary: the quoted name | none | `lex/quoted_name`, `lex/quoted_name_unterminated` |
| E0112 | `unterminated lexeme literal` | primary: `@[` opener | none | `lex/literal_unterminated` |
| E0113 | ``mismatched delimiter `{found}` in lexeme literal`` | primary: mismatched closer; secondary: matching opener | none | `lex/literal_mismatch` |
| E0114 | `lexeme literal delimiter nesting limit exceeded` | primary: offending opener | none | `lex/literal_depth` |
| E0115 | `empty character literal` | primary: the literal | none | `lex/empty_char` |
| E0115 | `character literal must hold one Unicode scalar value` | primary: the literal | none | `lex/char_too_long`, `lex/char_too_long_unicode`, `lex/char_escape_too_long`, `lex/char_combining` |
| E0115 | ``unsupported escape `\{c}` in character literal`` | primary: the literal | ``supported escapes are `\n`, `\r`, `\t`, `\\`, `\'`, `\0` and `\u{HEX}` `` | `lex/char_escape`, `lex/char_hex_escape` |
| E0116 | `unterminated character literal` | primary: `'`, `character literal starts here` | none | `lex/unterminated_char`, `lex/unterminated_char_escape`, `lex/unterminated_char_eof` |
| E0117 | ``invalid Unicode escape `{text}` `` | primary: the escape | ``write one to six hex digits that name a Unicode scalar value, as in `\u{1F30D}` `` | `lex/unicode_escape_empty`, `lex/unicode_escape_long`, `lex/unicode_escape_digit`, `lex/unicode_escape_underscore`, `lex/unicode_escape_unbraced`, `lex/unicode_escape_unclosed` |
| E0117 | same, for a surrogate or a value above `10FFFF` | same | same | `lex/unicode_escape_surrogate`, `lex/unicode_escape_range` |
| E0118 | ``invalid hex escape `{text}` `` | primary: the escape | ``write exactly two hex digits, as in `\xff` `` | `lex/hex_escape_short`, `lex/hex_escape_digit`, `lex/hex_escape_byte` |
| E0119 | `byte string must hold printable ASCII bytes` | primary: the scalar | ``write other bytes as `\xHH` `` | `lex/byte_string_non_ascii`, `lex/byte_string_control` |

E0104 replaces `LexInvalidHex`, which also covered bad decimal literals. Message templates spell a backslash with the `{s}` placeholder and a double quote with `{q}`, because the C11 seed reads no string escapes.

### 8.2 Parser (E02xx)

| Code | Message | Labels | Case |
| --- | --- | --- | --- |
| E0201 | `expected {expected}, found {found}` | primary: the found token | `parse/expected_token`, `parse/arena_keyword_operator`, `parse/found_byte_literal`, `parse/found_char_literal`, `parse/found_byte_string`, `parse/found_identifier`, `parse/trailing_twice`, `parse/lint_broken_source`, `parse/flow_rule_def`, `parse/flow_pub_index`, `types/inline_separator` |
| E0201 | same | primary: the found token | `fmt/parse` |
| E0201 | `expected {expected}, found {found}` for the former destination argument syntax | primary: the found token | `parse/old_call_scope` |
| E0201 | same, at end of input | primary: zero width at end of input | `parse/unexpected_eof` |
| E0201 | `expected a declaration, found {found}` | same | `parse/expected_declaration` |
| E0201 | ``expected `@import`, `enum`, `struct`, or `error`, found {found}`` | same | `parse/expected_binding` |
| E0201 | ``expected `enum`, `struct`, or `error`, found {found}`` | same | `parse/expected_type_body` |
| E0201 | `expected an expression, found {found}` | same | `parse/expected_expression`, `parse/flow_empty_body` |
| E0201 | `` expected `:`, `:=`, `=`, `[`, `.`, or `(`, found {found} `` | same | `parse/expected_statement_tail` |
| E0202 | `empty enum` | enum name, note `declare at least one variant` | `enum/empty` |
| E0203 | `empty struct variant` | variant name, note `write a unit variant without braces` | `enum/empty_struct_variant` |
| E0204 | `anonymous struct fields cannot be private` | `priv` keyword | `types/inline_private` |
| E0204 | `enum variant fields cannot be private` | `priv` keyword | `enum/priv_variant_field` |
| E0205 | ``empty flow `{a}` `` | `a`: flow name, note `declare at least one relation` | `flow/empty` |
| E0206 | ``empty inline relation `{a}` `` | `a`: relation name, note `declare at least one field` | `flow/empty_inline_rel` |
| E0207 | `inline relation fields cannot be private` | `priv` keyword | `flow/priv_inline_field` |
| E0208 | `` `@c_layout` can only be applied to a `struct` declaration `` | `@c_layout` | `parse/c_layout_on_fun`, `parse/c_layout_on_enum`, `parse/c_layout_on_alias`, `parse/c_layout_on_impl_method`, `parse/c_layout_after_fun_tag`, `parse/c_layout_on_trait_method` |
| E0208 | ``duplicate `@c_layout` annotation`` | repeated `@c_layout` | `parse/c_layout_duplicate` |
| E0209 | `` an `asm` block must come before the first statement of a function body `` | `asm` | move the block to the start of the body | `decl/asm_after_statement` |
| E0209 | `` an `asm` block can't be in a method `` | `asm` | call an `@internal` function from the method | `decl/asm_in_method` |
| E0209 | `` an `asm` block can't be in a generic function `` | `asm` | write one function per type | `decl/asm_in_generic` |
| E0209 | `` an `asm` block needs an `@internal` function `` | `asm` | mark the function `@internal` in `std/` | `decl/asm_needs_internal` |

`{found}` describes a token:
- An identifier renders as ``identifier `name` ``.
- An integer renders as ``integer `42` ``.
- A string renders as `a string literal`, a byte literal as `a byte literal`.
- End of input renders as `end of input`.
- Punctuation and keywords render in backticks, such as `` `{` `` and `` `fun` ``.

`{expected}` is a single token described the same way (an expected identifier is `an identifier`), or one of the phrases above.

### 8.3 Declarations and modules (E03xx)

| Code | Message | Labels | Notes | Case |
| --- | --- | --- | --- | --- |
| E0301 | ``missing entry function `main` `` | primary: zero width at the end of the root file | none | `render/eof_newline` |
| E0302 | `` `main` must take no parameters and return `void` `` | primary: `main` | none | `decl/main_signature` |
| E0302 | same, for a non-`void` return type | same | none | `decl/main_returns_value` |
| E0302 | `` `main` cannot be generic `` | primary: the type parameter | none | `decl/main_generic` |
| E0303 | ``duplicate declaration `{name}` `` | primary: the repeat, `declared again here`; secondary: the first, `first declared here` | none | `decl/duplicate_function` |
| E0303 | same, for a type | same | none | `decl/duplicate_type` |
| E0303 | same, for an import alias | same | none | `decl/duplicate_import` |
| E0303 | same, for an alias publication | primary and secondary alias destinations | none | `decl/namespace_publication` |
| E0304 | ``duplicate variant `{name}` `` | as E0303 | none | `decl/duplicate_enum_variant` |
| E0304 | same, in an `error` set | same | none | `decl/duplicate_error_variant` |
| E0304 | same, in a payload enum | same | none | `decl/duplicate_union_variant` |
| E0305 | ``duplicate field `{name}` `` | as E0303 | none | `decl/duplicate_struct_field` |
| E0306 | ``invalid enum representation `{type}` `` | primary: the type | `use an unsigned integer type or, for a payload enum, a fieldless enum` | `decl/enum_repr` |
| E0307 | ``cannot find module `{path}` `` | primary: the path string | none | `decl/unknown_module` |
| E0307 | same, for an unknown `std:` module | same | none | `decl/unknown_std_module` |
| E0308 | ``import cycle through `{path}` `` | primary: the import that closes the cycle | one `{path} imports {path}` note per edge of the cycle | `decl/import_cycle` |
| E0309 | ``duplicate implementation of trait `{trait}` for `{type}` `` | primary: `conflicting implementation`; secondary: `first implemented here` | none | `decl/duplicate_impl`, `decl/namespace_duplicate_impl`, `types/inline_impl`, `types/inline_impl_alias`, `types/inline_impl_generic` |
| E0310 | ``orphan implementation of trait `{trait}` for `{type}` `` | primary: the impl | `implement a trait in either the trait's module or the target type's module` | `decl/orphan_impl` |
| E0311 | ``invalid import path `{path}` `` | primary: the path | none | `decl/namespace_path`, `decl/namespace_path_absolute` |
| E0312 | `only the entry file can declare the program namespace` | primary: the namespace name | none | `decl/namespace_root_only` |
| E0313 | `the standard-library namespace is reserved` | primary: the namespace name | none | `decl/namespace_reserved`, `decl/namespace_quoted_reserved` |
| E0314 | `alias must publish in its immediate parent namespace` | primary: the alias destination | none | `decl/namespace_parent`, `decl/namespace_outermost` |
| E0315 | ``cannot resolve alias target `{name}` `` | primary: the alias target | none | `decl/namespace_target` |
| E0316 | `alias cycle` | primary: an alias target in the cycle | none | `decl/namespace_cycle` |
| E0317 | `library and program share a namespace root` | primary: the import path | none | `decl/namespace_package` |
| E0318 | ``namespace member `{name}` already exists`` | primary: the declaration or alias destination | none | `decl/namespace_child`, `decl/namespace_alias_member`, `decl/namespace_alias_module` |
| E0319 | `binding would shadow a reserved namespace root` | primary: the binding | none | `decl/namespace_shadow`, `decl/namespace_shadow_program` |
| E0320 | ``duplicate discriminant value on variant `{a}` `` | variant name | `first used here` | `types/duplicate_discriminant` |
| E0321 | ``cannot declare type `{a}`: name is reserved for a built-in type`` | type declaration name | none | `names/reserved_type_name` |
| E0322 | ``implicit discriminant overflows on variant `{a}` `` | primary `cannot increment the previous value`, secondary `maximum value used here` | none | `enum/discrim_overflow_auto` |
| E0323 | ``variants of `{a}` do not match its tag enum`` | enum name | `declare every tag variant exactly once and omit explicit discriminants` | `enum/tag_enum_missing_variant` |
| E0324 | ``cannot implement `Drop` for a fieldless enum`` | implementation target | none | `enum/fieldless_drop` |
| E0325 | ``duplicate relation `{a}` in flow `{b}` `` | `a`: repeat (`declared again here`); sec: first (`first declared here`) | none | `flow/duplicate_rel` |
| E0326 | `` `{module}` can't import `{path}` `` | primary: the path string | `it can import only {names}`, or `it can't import any module` | `modules/diag_import_list_unlisted`, `modules/diag_import_list_empty`, `modules/diag_import_list_entry`, `modules/diag_import_list_legacy`, `modules/diag_import_list_absent` |
| E0327 | `` `lib:` imports were removed. Use `namespace:path` instead of `{path}` `` | primary: the path string | none | `modules/diag_decl_legacy_prefix` |

Functions, import bindings, types, and traits share the names declared in their file. Alias destinations must be unique across the loaded modules.

### 8.4 Names (E04xx)

| Code | Message | Labels | Notes | Case |
| --- | --- | --- | --- | --- |
| E0401 | ``unknown name `{name}` `` | primary: the name | none | `names/unknown_local`, `names/arena_after_scope`, `names/call_scope_static`, `names/dest_copy_borrow_tag`, `names/dest_shadowed_local`, `names/proven_alloc_authority`, `names/proven_unknown` |
| E0402 | ``duplicate local `{name}` `` | primary `declared again here`; secondary `first declared here` | `a local cannot be redeclared or shadowed` | `names/duplicate_local` |
| E0402 | same, for a parameter | same | same | `names/duplicate_param` |
| E0403 | ``unknown function `{name}` `` | primary: the callee | none | `names/unknown_function` |
| E0403 | ``cannot call `{name}` here`` | primary: the member or element called | none | `names/namespace_call_not_imported`, `closures/index_not_callable` |
| E0404 | `` `{name}` is a local, not a function `` | primary: the callee; secondary: the local, `declared here` | none | `names/call_local`, `names/call_optional_function` |
| E0405 | ``unknown module alias `{alias}` `` | primary: the alias | none | `names/unknown_alias` |
| E0406 | ``module `{alias}` has no member `{name}` `` | primary: the member | none | `names/unknown_member` |
| E0406 | same, for a `std:` module | same | none | `names/unknown_std_member` |
| E0406 | same, for `std:io` | same | none | `names/unknown_io_member` |
| E0407 | `` `{alias}.{name}` is private `` | primary: the member; secondary in the module's file, `declared here without pub` | none | `names/private_member` |
| E0408 | ``unknown type `{name}` `` | primary: the type name | none | `names/unknown_type`, `names/namespace_alias_not_local`, `names/namespace_not_imported`, `names/namespace_transitive`, `names/unknown_trait_bound`, `names/unknown_trait_impl` |
| E0408 | same, for a bare private type from another module | same | none | `names/namespace_private_bare` |
| E0408 | same, inside a type argument | same | none | `names/unknown_type_arg` |
| E0408 | same, for an undeclared type parameter in a generic struct's field | same | none | `names/unknown_type_param` |
| E0408 | same, for the struct in a literal | same | none | `names/unknown_struct` |
| E0409 | ``type `{type}` has no field `{name}` `` | primary: the field name | none | `names/unknown_field_read` |
| E0409 | same, in a struct literal | same | none | `names/unknown_field_literal` |
| E0409 | same, in a field assignment | same | none | `names/unknown_field_assign` |
| E0409 | same, for private storage fields | same | none | `names/file_forged_owner`, `names/raw_map_fields`, `names/raw_queue_fields` |
| E0410 | ``type `{type}` has no variant `{name}` `` | primary: the variant name | none | `names/unknown_variant` |
| E0410 | same, in a `match` arm | same | none | `names/unknown_variant_arm` |
| E0411 | ``use of moved value `{name}` `` | primary: the use; secondary: `moved here` | none | `names/use_after_move`, `names/atomic_branch_move`, `names/atomic_copy`, `names/use_after_move_drop_type` |
| E0411 | same, after a move into a call argument | same | none | `names/use_after_move_call`, `names/mutex_into_inner_twice`, `names/thread_double_join` |
| E0411 | same, for a struct holding a buffer, moved into a call argument | same | none | `names/use_after_move_struct` |
| E0411 | same, after moving a buffer field out (`b.value`), which moves the whole local | same; secondary spans the field path | none | `names/use_after_move_field`, `names/field_borrow_after_move`, `names/use_after_partial_field_move`, `names/unpack_after_partial_move`, `names/for_iter_partial_move` |
| E0412 | ``value `{name}` is moved inside a loop `` | primary: the move, `moved here, and again on the next iteration` | `a value declared outside a loop can be moved in it only on a path that returns` | `names/moved_in_loop` |
| E0413 | ``cannot move `{path}` out of a `&!` reference `` | primary: the field path | `the value behind the reference still owns it; consume it through the owner` | `names/move_out_of_ref` |
| E0413 | ``cannot move `{path}` out of a `&` reference `` | primary: the field path | `the value behind the reference still owns it; consume it through the owner` | `names/move_out_of_shared_ref` |
| E0414 | ``assignment to `{name}` drops a live owned value `` | primary: the local | `consume the old value first, or assign to a local that was moved` | `names/assign_drops_live` |
| E0414 | same, for an owned field | primary: the field path | `an owned field can't be replaced in place; build a new value of the whole struct` | `names/assign_field_drops_live` |
| E0415 | ``owned value `{name}` is dropped without being consumed `` | primary: the declaration; secondary: `dropped here`, at the `return`, `?`, `break` or `continue` that leaves it | `free or move it on every path, or `defer` its cleanup` | `names/unconsumed_local`, `names/buf_unreleased`, `names/chan_sender_unreleased`, `names/chan_unreleased`, `names/mutex_guard_unreleased`, `names/partial_field_drop`, `names/scoped_unjoined`, `names/thread_unjoined`, `names/unconsumed_loop_continue`, `names/unconsumed_question` |
| E0415 | same, for a parameter | same | same | `names/unconsumed_param` |
| E0415 | same, on an early `return` | same | same | `names/unconsumed_early_return` |
| E0415 | same, on a `break` out of the loop that declares it | same | same | `names/unconsumed_loop_break` |
| E0415 | ``owned value `{name}` is consumed on some paths but not others `` | primary: the declaration; secondary: `consumed here` | `the paths that skip this consume it nowhere, so they drop it` | `names/consumed_on_some_paths`, `names/move_branches_fallthrough` |
| E0415 | same, consumed before a `break` (the loop can also end normally) | same | same | `names/consumed_on_break` |
| E0415 | same, consumed on the right of `&&` or `\|\|` | same | same | `names/consumed_in_short_circuit` |
| E0415 | ``owned value `{name}` is initialized on some paths but not others`` | primary: the declaration; secondary: `initialized here` | `initialize it on every path or consume it before the branches join` | `ownership/diag_uninit_linear_some_paths` |
| E0415 | ``the owned value returned by `{name}` is dropped `` | primary: the callee | `bind it to a local and consume it` | `names/dropped_call_result` |
| E0417 | ``cannot copy an owned `{type}` element; borrow it with `&!` or take it with `pop` `` | primary: the index expression | none | `names/elem_copy`, `names/elem_extend` |
| E0417 | ``cannot overwrite an owned `{type}` element; take it with `pop` first`` | primary: the store | none | `names/elem_store` |
| E0417 | ``cannot clear a buffer of non-copyable `{type}` elements; take them with `pop``` | primary: the clearing operation | none | none: only the internal `@buf_clear` reaches it, and `vec.clear` reports E0530 first |
| E0418 | ``cannot return a borrow of `{name}`, which this function owns`` | primary: the returned expression; secondary: `borrowed here` | none | `names/borrow_return`, `names/borrow_return_heap`, `names/any_return_local`, `names/borrow_owned_parameter`, `names/borrow_return_array`, `names/borrow_return_local`, `names/borrow_return_struct`, `names/buf_arena_escape`, `names/collection_holder_escape` |
| E0419 | `` `{op}` invalidates a borrow of `{name}` that is still in use`` | primary: the invalidating operation; secondary: `borrowed here` when available | later-use location and call invalidation path when available. Known gap: `borrowed here` can land on an unrelated span, such as a `return` in the owner's `or` block, the owner's constructor call, or another function | `names/borrow_invalidated`, `names/borrow_heap_free`, `names/borrow_heap_holder`, `names/borrow_entry_after_grow`, `names/map_borrow_after_take`, `names/map_borrow_after_insert`, `names/map_borrow_after_release`, `names/map_param_after_take`, `names/map_param_after_growth`, `names/queue_borrow_after_pop`, `names/pending_scratch_escape`, `names/optional_borrow_after_assign`, `names/optional_borrow_after_field`, `names/optional_borrow_after_index`, `names/optional_borrow_after_indirect`, `names/optional_borrow_after_indirect_field`, `names/optional_borrow_after_aggregate`, `names/arena_box_escape`, `names/arena_box_heap_grow`, `names/atomic_move_borrowed`, `names/borrow_heap_grow`, `names/borrow_holder_alias`, `names/borrow_indirect_invalidation`, `names/borrow_indirect_owned_elements`, `names/borrow_indirect_inline_mut`, `names/borrow_indirect_inline_store`, `names/optional_borrow_after_indirect_inline`, `names/scoped_child_invalidates`, `names/borrow_field_view_beside_borrow`, `names/borrow_held_fields_alias`, `names/borrow_held_arg_alias`, `names/borrow_held_store`, `names/borrow_slice_of_mut_grow`, `names/borrow_slice_of_mut_store`, `names/borrow_held_param_wrapper`, `names/borrow_held_indirect`, `names/borrow_held_nested_place`, `names/borrow_held_wrapper_store`, `names/borrow_held_wrapper_store_second`, `names/borrow_held_wrapper_store_chain`, `names/borrow_held_wrapper_store_nested`, `names/borrow_aliased_mut_same_field`, `names/borrow_aliased_mut_nested_field`, `names/borrow_live_call`, `names/borrow_loop_grow`, `names/borrow_move`, `names/borrow_pop_origin`, `names/borrow_pop_owned`, `names/borrow_scope_end`, `names/buf_release_after_arena`, `names/call_scope_escape`, `names/call_scope_owner_escape`, `names/collection_live_view_grow`, `names/collection_thread_view_grow`, `names/container_iter_invalidated`, `names/container_map_ref_invalidated`, `names/dest_shadowed_exit`, `names/mem_replace_invalidates_borrow`, `names/mutex_guard_escape`, `names/mutex_move_locked`, `names/named_heap_free`, `names/named_heap_grow`, `names/named_input_exit`, `names/out_caller_exit`, `names/proven_outlives_preview_escape`, `names/vec_clear_borrow`, `names/storage_return_live_view` |
| E0420 | ``a borrow of `{name}` is stored where the caller can see it`` | primary: the store; secondary: `borrowed here` | none | `names/borrow_escape`, `names/borrow_push_escape`, `names/out_store`, `names/arena_call_store`, `names/arena_callback_store`, `names/borrow_extend_escape`, `names/borrow_field_escape`, `names/borrow_helper_local`, `names/borrow_index_escape`, `names/borrow_nested_field`, `closures/stores_capture` |
| E0420 | `storage from the current allocation scope cannot escape through a parameter` | primary: the store; secondary: `allocated here` | none | `names/mutex_child_arena` |
| E0421 | `` `{type}` can't be sent to another thread: it holds a borrow `` / `` `{name}` can't be sent to another thread: it holds a borrow `` | `spawn` argument or result | optional borrow origin | `names/thread_send_borrow`, `names/thread_send_arena_buf`, `names/thread_send_thread_arena`, `names/chan_non_sendable`, `names/chan_scoped_smuggle`, `names/chan_send_arena`, `names/mutex_guard_scoped`, `names/mutex_non_sendable`, `names/scoped_return_borrow`, `names/thread_return_arena`, `names/thread_return_borrow`, `names/thread_send_heap_of_borrows` |
| E0422 | `` {access} of `{name}` while it's lent to a running thread `` | conflicting access | `lent here` | `names/scoped_shared_write`, `names/scoped_excl_read`, `names/scoped_excl_overlap`, `names/scoped_excl_write`, `names/scoped_index_regions`, `names/scoped_param_race` |
| E0423 | `` `Workers` cannot be moved, returned, or stored in a type or buffer `` / `` `{name}` is declared after the workers group it's lent into `` | `with workers` binding or `spawn_in` call | optional `workers group created here` | `names/scoped_lifetime_order`, `names/scope_moved`, `names/scope_returned`, `names/scoped_param_lifetime`, `names/scoped_struct_field` |
| E0424 | `` successful bytes must come from the exact result arena `out` `` | returned expression | none | `names/out_scratch`, `names/out_static`, `names/out_alias`, `names/arena_box_out_scratch`, `names/buf_out_heap_return`, `names/out_call_scratch`, `names/out_mixed`, `names/proven_else_branch`, `names/proven_outlives_exact_return`, `names/proven_param_reassign`, `names/proven_unguarded`, `names/proven_wrong_param`, `names/lexeme_out`, `names/storage_return_aliases_bytes`, `names/storage_return_aliases_listings`, `names/storage_return_callback`, `names/storage_return_capture_bytes`, `names/storage_return_capture_listings`, `names/storage_return_fields`, `names/storage_return_forward_bytes`, `names/storage_return_forward_listings`, `names/storage_return_holder_bytes`, `names/storage_return_holder_listings`, `names/storage_return_indirect`, `names/storage_return_recursive`, `names/storage_return_replace_bytes`, `names/storage_return_replace_listings`, `names/storage_return_wrong_bytes`, `names/storage_return_wrong_listings`, `names/storage_return_indexed`, `names/storage_return_overwrite` |
| E0425 | `` `<out>` requires an owning result, or a reference, shared slice or `any` returned with `! AllocErr` `` | storage tag | none | `names/out_signature`, `names/out_slice_io_err` |
| E0427 | `` `@ast` functions can only be called directly `` | function reference | none | `ast/indirect` |
| E0427 | functions with an `<out>` result can only be called directly | function reference | none | `names/out_indirect` |
| E0428 | `` the enclosing function has no `out` result arena to forward `` | destination | none | `names/out_forward_no_out`, `names/proven_no_out` |
| E0430 | `successful slice must come from static storage` | returned expression | none | `names/static_arena`, `names/static_lexical`, `names/static_alias_mutate` |
| E0431 | `` `<static>` requires a shared reference or borrowed slice result `` | storage tag | none | `names/static_signature` |
| E0432 | `each named storage tag requires exactly one parameter borrow` | storage tag | none | `names/named_tag_binding` |
| E0433 | `successful borrow must come from the input named by the return tag` | returned expression | none | `names/named_return_other`, `names/named_local_return`, `names/container_owner_return`, `names/named_alias_mutate`, `names/named_generic_other`, `names/lexeme_named` |
| E0434 | `` a named return tag requires a shared borrow, or an owner moved from the named parameter `` | storage tag | none | `names/named_signature` |
| E0435 | `` `proven` requires `tag == out`, `out == tag`, or `tag outlives out` `` | `proven` expression | none | `names/proven_relation`, `names/proven_outlives_reversed`, `names/proven_static_tag` |
| E0446 | ``arena snapshot cannot contain an erased value, closure or mutable borrow`` | value expression | none | `storage/diag_snapshot_rebox`, `storage/diag_snapshot_mutable` |
| E0436 | ``cannot store linear value of type `{type}` in an arena`` | value expression | none | `names/arena_linear_payload`, `names/arena_linear_nested` |
| E0437 | ``borrow of `{name}` does not live long enough for the destination arena`` | primary: the store; secondary: `borrowed here` | none | `names/arena_store_inner`, `names/slice_from_scratch_element`, `names/slice_from_heap_owner_growth`, `names/container_nested_static`, `names/arena_store_container`, `names/arena_store_field_mut`, `names/arena_store_helper`, `names/arena_store_main_arena`, `names/arena_store_nested`, `names/arena_store_out_param`, `names/buf_out_store_local`, `names/collection_nested_borrow_escape`, `names/proven_outlives_unguarded`, `names/storage_return_helper_scratch`, `names/storage_return_scratch` |
| E0438 | `cannot allocate a bare borrow on the global heap` | destination or call | none | `names/arena_heap_destination`, `names/slice_from_heap`, `names/arena_box_heap_dest`, `names/heap_scope_borrow` |
| E0438 | same, when a helper inherits a heap destination | primary: the call | `names/call_scope_heap`, `names/call_scope_indirect_heap`, `names/heap_out_borrow` |
| E0439 | `atomic element type must be \`u8\`, \`u16\`, \`usize\`, or \`bool\`` | atomic type or `@atomic_new` | none | `names/atomic_invalid_elem` |
| E0440 | `` `enable @internals` is only allowed in standard library modules `` | `enable @internals` | none | `names/internals_not_std` |
| E0441 | `` `@internal` requires `enable @internals` in this file `` | `@internal` | none | `names/internal_no_enable` |
| E0442 | `` intrinsic `{name}` can only be called inside an `@internal` function `` | intrinsic name | none | `names/intrinsic_not_internal`, `names/buf_reserve_internal`, `names/intrinsic_statement_not_internal`, `names/meta_error`, `names/simd_internal`, `names/float_sqrt_internal` |
| E0443 | `` `{return, ?, break or continue}` cannot leave a `defer` `` | primary: the exit | `a defer runs while its scope is already ending; handle the case inside it`; a loop inside the defer can still use `break` and `continue` | `control-flow/defer_exits` |
| E0444 | `` cannot release buffer of linear type `{t}`; use `vec.drop_with` to consume its elements `` | `buf.release` call | none | `names/release_linear_elem` |
| E0445 | `` cannot free channel of linear type `{t}`; use `chan.free_with` to consume its queued elements `` | `@chan_release` call | none | `names/free_linear_chan` |
| E0448 | ``expected an element outlives bound or a named storage relation with `out` `` | bound | none | `names/slice_element_bound`, `names/scope_operator`, `names/scope_missing_out`, `names/scope_bound_no_out_result`, `names/scope_bound_out_outlives_element`, `names/scope_bound_unknown_name` |
| E0449 | `argument storage does not satisfy the selected scope constraint` | call | none | `names/container_scope_constraint`, `names/scope_bound_input_outlives`, `names/scope_bound_output_outlives` |
| E0479 | `storage arguments must match the declared backing parameters` | storage argument, duplicate binder or incompatible impl | none | `names/storage_arity`, `names/storage_duplicate`, `names/storage_impl_heap` |
| E0480 | `backing does not match the storage parameter` | initializer, write or call | `backing established here` when known | `names/storage_shared_mixed`, `names/storage_shared_call`, `names/storage_field_write`, `names/storage_nested_heap`, `names/storage_nested_erased`, `names/storage_pending`, `names/storage_forwarded`, `names/storage_projection`, `names/storage_receiver` |
| E0481 | ``a mutable reference only accepts `<out>` on a function result, or the storage name of returned text`` | storage tag | none | `names/mut_ref_loan_tag` |
| E0482 | `a borrowed function type cannot carry a loan tag` | storage tag | none | `names/fun_ref_loan_tag` |
| E0483 | ``reference loan tags belong immediately after `&` `` | `<` token | ``write `&<tag>Slice[T]` instead of `&Slice[T]<tag>` `` | `names/postfix_slice_loan_tag` |
| E0484 | ``writing to `{a}` changes the bytes of a string that is still in use`` | the write or call; secondary: where the bytes became text | `finish using the string first, or copy it` | `names/text_raw_write`, `names/text_helper`, `names/text_alias_args`, `names/text_indirect`, `names/text_iterator`, `names/text_map`, `names/text_closure`, `names/text_nested`, `names/text_through_struct` |
| E0485 | `a bits declaration requires public fields and no type parameters` | the declaration or field use | [Bit fields](BIT-FIELDS.md) | `bits/diag_bit_empty` |
| E0486 | `expected an unsigned integer backing type` | the declaration or field use | [Bit fields](BIT-FIELDS.md) | `bits/diag_bit_backing` |
| E0487 | `expected an unsigned integer or a single bool bit` | the declaration or field use | [Bit fields](BIT-FIELDS.md) | `bits/diag_bit_field` |
| E0488 | `bit width must be positive and fit the unsigned field type` | the declaration or field use | [Bit fields](BIT-FIELDS.md) | `bits/diag_bit_width` |
| E0489 | `bit field exceeds the backing word capacity` | the declaration or field use | [Bit fields](BIT-FIELDS.md) | `bits/diag_bit_capacity` |
| E0490 | `cannot borrow a bit field` | the declaration or field use | [Bit fields](BIT-FIELDS.md) | `bits/diag_bit_borrow` |
| E0491 | `integer literal does not fit the bit field` | the declaration or field use | [Bit fields](BIT-FIELDS.md) | `bits/diag_bit_literal`, `bits/diag_inline_literal` |
| E0492 | `bits values do not support destructuring, generated fields or Drop` | the declaration or field use | [Bit fields](BIT-FIELDS.md) | `bits/diag_bit_operation` |
| E0450 | `returned elements do not preserve their declared storage` | return value | none | `names/container_nested_return` |
| E0452 | ``unpack requires an owned struct, found `{type}``` | RHS expression | [Destructuring](MEMORY.md#destructuring) | `names/unpack_owner`, `names/unpack_borrowed`, `ownership/diag_names_unpack_tuple_as_struct` |
| E0453 | ``unpack of `{type}` is only allowed in its defining module`` | source binding | none | `names/unpack_module` |
| E0454 | ``unpack of `{type}` omits field `{field}``` | source binding | none | `names/unpack_missing` |
| E0455 | ``Drop requires `fun drop(self: Self)``` | method name | none | `names/invalid_drop` |
| E0456 | ``cannot move a field out of `{name}` because it implements Drop`` | owner binding | none | `names/drop_partial_move`, `names/drop_nested_field`, `names/drop_temporary_field` |
| E0457 | `the destructor must consume its receiver before running other code` | method | none | `names/direct_drop` |
| E0458 | ``pattern `{name}` cannot destructure a value of type `{type}``` | pattern type | none | `names/unpack_type` |
| E0459 | `a pattern with a positional hole must use declaration order` | pattern | none | `names/unpack_order` |
| E0460 | ``a hole cannot discard a linear field of type `{type}``` | hole | [Destructuring](MEMORY.md#destructuring) | `names/unpack_linear_hole`, `ownership/diag_names_tuple_unpack_linear_hole` |
| E0940 | ``tuple unpack requires a tuple, found `{type}``` | RHS expression | [Destructuring](MEMORY.md#destructuring) | `ownership/diag_names_tuple_unpack_owner`, `ownership/diag_names_tuple_unpack_borrowed` |
| E0941 | ``tuple pattern has {n} positions, but `{type}` has {m} elements`` | tuple pattern | [Destructuring](MEMORY.md#destructuring) | `ownership/diag_names_tuple_unpack_arity` |
| E0461 | ``insertion of `{type}` requires Drop for unwind cleanup`` | insertion | none | `names/chunked_push_needs_drop`, `names/map_insert_needs_drop`, `names/map_owned_needs_drop`, `names/queue_push_needs_drop`, `names/vec_push_needs_drop` |
| E0462 | ``owned type `{type}` needs Drop while a later expression can exit`` | later expression | none | `names/staged_manual_argument` |
| E0468 | `` `{name}` is private `` | primary: the qualified type, with its declaration as secondary | none | `names/namespace_private` |
| E0469 | ``field `{field}` of `{type}` is private`` | primary: the field access, assignment, or struct literal; secondary: the `priv` field declaration | none | `names/private_field`, `names/file_positional_owner` |
| E0470 | ``public function `{name}` exposes private type `{type}` in its signature`` | primary: the public function name; secondary: the private type declaration | none | `names/private_type_in_public_sig` |
| E0470 | ``public relation `{a}.{b}` exposes private type `{t}` `` | primary: public relation, secondary: private row declaration | none | `flow/priv_row` |
| E0471 | ``unknown loop label `{name}` `` | the label on `break` or `continue` | none | `control-flow/unknown_loop_label` |
| E0472 | ``duplicate loop label `{name}` `` | primary: redeclared label; secondary: enclosing loop label | none | `control-flow/duplicate_loop_label` |

#### 8.4.1 Closures

These codes cover [closures](LANGUAGE.md#closures). Rows marked planned belong to the closure checks that haven't landed yet: result tags, precise closure effects in the borrow checker, and thread sends. The full list is in the [closure eval plan](analysis/CLOSURE-EVALS.md).

| Code | Message | Labels | Notes | Case |
| --- | --- | --- | --- | --- |
| E0473 | ``closure cannot capture move-only value `{name}` `` | primary: the use in the closure body; secondary: `declared here` | `capture a borrow instead, such as b := &{name};` | `closures/move_only_capture` |
| E0474 | ``closure `{name}` is used after its literal was evaluated again`` | primary: the use; secondary: `evaluated again here` | `each evaluation reuses the closure's frame slot; store fun<heap>(...) to keep one per iteration` | `closures/reused` |
| E0475 | `` `{break or continue}` cannot leave a closure `` | primary: the statement; secondary: `closure starts here` | `use a for loop or an or block to leave an enclosing loop`; also for labeled forms, instead of E0471 | `closures/loop_exit`, `closures/loop_exit_labeled` |
| E0476 | ``cannot assign to captured copy `{name}` `` | primary: the assignment or `&!` borrow; secondary: `captured here` | `captured copies are read-only` | `closures/captured_assign`, `closures/captured_borrow_mut`, `closures/captured_field_assign` |
| E0418 | ``cannot return closure `{name}`, which borrows this function's frame`` | primary: the returned expression; secondary: `created here` | none | `closures/return` |
| E0539 | `closure parameter or result types are needed here` | primary: the closure's parameter list | `annotate the closure or pass it where a function type is expected` | `closures/types_needed` |
| E0478 | ``closure result borrows captured `{name}` `` | primary: the returned expression; secondary: `captured here` | `a closure's result may borrow only <out>, <static>, or storage named by a tag on one of its parameters`; also for structs, optionals, `any` and closures | `closures/result_capture` |
| E0478 | `` a closure cannot return `&!T` `` | primary: the result type, in a literal, `&fun` or `fun<heap>` | none; also inside an optional or a result | `closures/mut_result` |
| E0401 | same, for a closure that names itself | the name | none | planned |
| E0411 | same, for capturing a moved local | the use in the closure body; secondary: `moved here` | none | planned |
| E0419 | `` calling `{closure}` invalidates a borrow of `{name}` that is still in use `` | primary: the call; secondary: `borrowed here` | names the closure's invalidating operation | planned |
| E0420 | ``closure `{name}` is stored where it outlives a borrow it captured`` | primary: the store; secondary: `captured here` | closure wording of the existing store escape | planned |
| E0420 | ``closure `{closure}` stores a borrow of `{name}` where it outlives `{name}` `` | primary: the call that passes the closure; secondary: `stored here` in the closure body, when the body is known | `{name}` is a local of the function that calls the closure. When the caller itself passes the borrow, the call follows the ordinary store rules (E0419, E0420, E0437) | `closures/stores_argument`, `closures/stored_argument_invalidated`, `closures/stores_capture` |
| E0421 | `` closure `{name}` can't be sent to another thread: it holds a borrow `` | the call that passes the closure; secondary: `captured here` | found through the callee's "sends `p`'s captures" fact, as in `thread.spawn` | planned |
| E0422 | `` {access} of `{name}` while closure `{closure}` is lent to a running thread `` | conflicting access | exclusive when the closure's effects write the region; re-evaluating a lent closure's literal is a write to its slot | planned |
| E0427 | ``function `{name}` can't be a function value: its {reason} can't be checked through an indirect call`` | function reference | `{reason}` is `proven` test, `where` clause, or static-element parameter; relaxed form of the existing `<out>` rule | planned |
| E0438 | `` calling closure `{name}` would place its `<out>` borrow on the global heap `` | primary: the call that selects or inherits the heap | the closure's result names `<out>` | planned |

### 8.5 Types (E05xx)

| Code | Message | Labels | Notes | Case |
| --- | --- | --- | --- | --- |
| E0501 | ``expected `{expected}`, found `{found}` `` | primary: the value | none | `types/mismatch_local`, `types/arena_size_not_usize`, `types/array_element_mismatch`, `types/condition_not_bool`, `types/dead_branch_still_checked`, `types/function_value_mismatch`, `types/mismatch_operand`, `types/suffix_mismatch`, `types/suffix_mixed`, `ast/suffix_type` |
| E0501 | same, for incompatible anonymous types | primary: the value | none | `types/inline_identity`, `bits/diag_inline_word`, `bits/diag_inline_order`, `bits/diag_inline_field`, `bits/diag_inline_width`, `bits/diag_inline_record` |
| E0501 | same, for a qualified match arm from a different type | primary: the arm’s type | none | `types/namespace_match_owner` |
| E0501 | same, for an argument | same | none | `types/mismatch_arg`, `types/slice_copy_mismatch`, `types/trailing_lexeme_arg`, `types/infer_conflict`, `types/mem_hook_bad_sig`, `types/shared_to_mut_ref`, `types/simd_width`, `types/simd_intrinsics`, `types/float_sqrt` |
| E0501 | same, for a return value | same | none | `types/mismatch_return` |
| E0501 | same, for a field initializer | same | none | `types/mismatch_field` |
| E0501 | same, for an assignment | same | none | `types/mismatch_assign` |
| E0501 | same, between two instances of a generic struct, named with their type arguments | same | none | `types/struct_instance_mismatch` |
| E0501 | same, in an imported module | primary in `support/` | none | `types/mismatch_imported` |
| E0501 | ``expected `{type}`, found an integer literal`` | primary: the literal | none | `types/literal_mismatch`, `types/suffix_negative`, `types/std_format_args_not_slice` |
| E0502 | `` `void` function `{name}` cannot be used as a value `` | primary: the callee | none | `types/void_value` |
| E0502 | `` cannot return a value from a `void` function `` | primary: `return` | none | `types/return_in_void` |
| E0502 | ``generic function `{name}` cannot be used as a value`` | primary: the name | none | `types/generic_function_value` |
| E0503 | `` `?` requires a fallible value, found `{type}` `` | primary: the `?` | none | `types/question_not_fallible` |
| E0503 | `` `?` can only be used in a function that returns a fallible value `` | primary: the `?` | none | `types/question_outside_fallible` |
| E0503 | ``cannot propagate error `{err}` from a function returning error `{err}` `` | primary: the `?` | none | `types/propagate_mismatch` |
| E0503 | `` `or` requires an optional or fallible value, found `{type}` `` | primary: `or` | none | `types/or_not_optional` |
| E0503 | `` `if {name} := ...` requires an optional value, found `{type}` `` | primary: the name | none | `types/if_bind_not_optional` |
| E0503 | `` `none` requires an optional type, found `{type}` `` | primary: `none` | none | `types/none_not_optional` |
| E0503 | `` `!` requires a fallible or optional value, found `{type}` `` | primary: the `!` | none | `types/bang_not_fallible` |
| E0504 | ``arithmetic requires integer operands, found `{type}` `` | primary: the operator | none | `types/arith_non_integer` |
| E0504 | same, for `^` and `\|` | same | none | `types/bitwise_non_integer` |
| E0504 | ``cannot compare values of type `{type}` `` | primary: the operator | none | `types/compare_invalid`, `types/function_value_compare` |
| E0504 | ``cannot index into `{type}` `` | primary: the index | none | `types/index_invalid` |
| E0504 | ``cannot slice `{type}` `` | primary: the range | none | `types/slice_invalid` |
| E0504 | ``cannot mutably index into `{type}` `` | primary: the target | none | `types/index_mut_invalid` |
| E0504 | ``cannot assign to a field of `{type}` `` | primary: the target | none | `types/assign_field_invalid` |
| E0504 | `` `@cast` requires integer types, found `{type}` `` | primary: the cast | none | `types/cast_non_integer`, `types/char_to_float` |
| E0504 | ``cannot cast payload enum `{type}` to an integer`` | primary: the cast | ``use `@enum_tag(e)` to read its discriminant`` | `enum/payload_cast` |
| E0504 | ``cannot match on `{type}` `` | primary: `match` | none | `types/match_invalid` |
| E0504 | `` `print_bytes` cannot print `{type}` `` | primary: `print_bytes` | none | `types/print_invalid` |
| E0504 | `` `{builtin}` requires {what}, found `{type}` `` | primary: the builtin | none | `types/builtin_arg`, `types/mem_replace_arg`, `types/shared_buf_push` |
| E0504 | same, for `@wrapping_mul` | same | none | `types/wrapping_mul_non_integer` |
| E0504 | same, for `@mul_high` | same | none | `types/mul_high_signed` |
| E0504 | same, for `pop` | same | none | `types/pop_invalid` |
| E0504 | same, for `@opt_borrow` and `@opt_expect_none` | same | none | `types/opt_borrow_arg`, `types/opt_expect_none_arg` |
| E0504 | ``cannot borrow `{type}` as a slice`` | primary: the name | none | `types/borrow_invalid` |
| E0504 | ``cannot borrow an element of `{type}` `` | primary: the name | none | `types/elem_borrow_invalid` |
| E0504 | ``cannot borrow an element of `{type}` mutably`` | primary: the borrow | none | `types/elem_borrow_immutable` |
| E0504 | ``cannot slice `{type}` mutably`` | primary: the mutable slice | none | `types/mut_subslice_shared_slice` |
| E0504 | ``cannot assign to `{path}` through a shared `&` reference`` | primary: the field path | none | `types/assign_through_shared_ref`, `types/shared_field_no_write` |
| E0504 | ``cannot borrow `{path}` mutably through a shared `&` reference`` | primary: the field path | none | `types/mut_borrow_through_shared_ref` |
| E0504 | `` `@mem_set_hook` needs a `MemEvent` of at most 64 bytes with a one-byte `op` and `usize` fields `id`, `bytes`, and `address` `` | primary: the intrinsic | none | `runtime/diag_mem_hook_event_address` |
| E0505 | ``function `{name}` takes {n} argument(s), found {m}`` | primary: the callee; secondary: the declaration, `declared here` | none | `types/arity_call`, `types/trailing_lexeme_arity`, `types/arity_function_value`, `types/buf_call_arity` |
| E0505 | `` `{builtin}` takes {n} argument(s), found {m} `` | primary: the builtin | none | `types/arity_builtin` |
| E0505 | ``generic function `{name}` takes {n} type argument(s), found {m}`` | primary: the callee | none | `types/arity_type_args`, `types/buf_intrinsic_args` |
| E0505 | ``function `{name}` is not generic`` | primary: the callee | none | `types/arity_not_generic` |
| E0505 | ``generic struct `{name}` takes {n} type argument(s), found {m}`` | primary: the struct name | none | `types/arity_struct_type_args` |
| E0505 | same, for a generic struct named without type arguments | same | none | `types/arity_struct_missing` |
| E0505 | ``struct `{name}` is not generic`` | primary: the struct name | none | `types/struct_not_generic` |
| E0505 | ``variant `{type}.{name}` takes {n} payload value(s), found {m}`` | primary: the variant | none | `types/arity_variant` |
| E0505 | ``generic enum `{name}` takes {n} type argument(s), found {m}`` | primary: the enum name | none | `enum/arity` |
| E0505 | ``enum `{name}` is not generic`` | primary: the enum name | none | `enum/not_generic` |
| E0505 | `cannot call a unit variant` | primary: the variant | `write the variant name without parentheses` | `enum/unit_parens`, `names/call_not_callable` |
| E0505 | `struct literal needs {n} field value(s), found {m}` | the literal | none | `types/positional_count` |
| E0506 | `cannot mix named and positional fields in a struct literal` | first conflicting field | none | `types/mixed_fields` |
| E0506 | ``missing field `{name}` in `{type}` literal`` | primary: the literal | none | `types/missing_field` |
| E0506 | ``missing field `{name}` in `{type}` pattern`` | primary: the pattern | none | `enum/struct_missing_field_pat` |
| E0507 | ``field `{name}` is matched twice`` | primary: the second occurrence, secondary: `first matched here` | none | `enum/struct_dup_field_pat` |
| E0507 | ``field `{name}` is set twice`` | primary: the second; secondary: the first, `first set here` | none | `types/duplicate_field_init`, `types/unpack_duplicate_field` |
| E0508 | ``non-exhaustive match: missing `{type}.{name}` `` | primary: `match` | none | `types/non_exhaustive`, `types/match_non_exhaustive` |
| E0509 | ``duplicate match arm `{type}.{name}` `` | primary: the second arm's variant; secondary: the first, `first matched here` | none | `types/duplicate_arm` |
| E0510 | ``function `{name}` must return a value of type `{type}` `` | primary: the function name | none | `types/missing_return` |
| E0510 | `` `or` block must return `` | primary: `or` | none | `types/or_block_falls_through` |
| E0511 | ``missing return value of type `{type}` `` | primary: `return` | none | `types/missing_return_value` |
| E0512 | ``integer literal `{text}` is out of range for `{type}` `` | primary: the literal | `` `{type}` holds 0..={max} `` | `types/range_u8`, `types/suffix_overflow`, `ast/suffix_range` |
| E0512 | same, for signed integers | same | `` `{type}` holds -{magnitude}..={max} `` | `types/range_i8`, `types/suffix_underflow` |
| E0512 | same, for `u16` | same | same | `types/range_u16` |
| E0512 | same, for `usize` | same | same | `types/range_usize` |
| E0513 | `a struct literal needs an expected struct type` | the literal | none | `types/struct_no_context` |
| E0513 | `an inferred array length needs an array literal initializer` | `_` | none | `types/inferred_array_source`, `types/inferred_array_param` |
| E0513 | `cannot infer the type of this integer literal` | primary: the literal | none | `types/infer_literal`, `types/suffix_context` |
| E0513 | ``cannot infer the type of `none` `` | primary: `none` | none | `types/infer_none` |
| E0514 | `` `{keyword}` outside of a loop `` | primary: `break` or `continue` | none | `types/loop_control_outside`, `types/continue_outside_loop` |
| E0515 | `the wildcard arm must be the last arm` | primary: `_` | none | `types/match_wildcard_not_last` |
| E0516 | `a wildcard arm cannot cover a variant with an owned payload` | primary: `_` | `an owned payload must be bound and freed by its own arm` | `types/match_wildcard_linear` |
| E0516 | ``arm `{variant}` drops an owned payload `` | primary: the variant name | `bind the payload and consume it in this arm` | `types/unbound_owned_payload` |
| E0517 | ``type `{name}` contains itself by value`` | primary: the type's name | `store it behind a buffer or slice instead` | `types/recursive_type` |
| E0518 | ``` `@stack_capture` needs a struct `Frame` with fields `function`, `file`, `line` and `column` ``` | primary: the intrinsic | none | `types/frame_shape` |
| E0519 | ``` `@panic_set_reporter` needs `Panic`, `PanicSite` and `PanicReport` as `std/panic` declares them ``` | primary: the intrinsic | none | `types/report_shape` |
| E0520 | ``array element of type `{type}` would copy an owned value`` | primary: the literal's `[` | `only values without owned buffers can be copied into a slice` | `types/linear_element` |
| E0520 | ``a value of type `{type}` would copy an owned value into `any` `` | primary: the expression | `only values without owned buffers can be wrapped` | `types/linear_any` |
| E0521 | `a match on `any` needs a wildcard arm` | primary: `match` | `the set of types an `any` can hold is open` | `types/any_no_wildcard` |
| E0521 | `an arm of a match on `any` must name a type` | primary: the arm | none | `types/any_arm` |
| E0523 | `cannot infer the element type of an empty array literal` | primary: `[` | none | `types/empty_array` |
| E0524 | ``cannot infer type argument `{param}` for generic function `{name}` `` | primary: call expression | ``pass type arguments explicitly, e.g. `f[T](...)` `` | `types/infer_type_arg` |
| E0524 | ``cannot infer type argument `{param}` for generic enum `{name}` `` | primary: the constructor | ``pass type arguments explicitly, as in `E[T].V` `` | `enum/infer_unit` |
| E0525 | ``implementation of `{trait}` is missing associated type `{name}` `` | primary: the impl | none | `types/missing_assoc_type` |
| E0526 | ``implementation of `{trait}` is missing function `{name}` `` | primary: the impl | none | `types/missing_trait_fun` |
| E0527 | ``trait `{trait}` has no member `{name}` `` | primary: the member | none | `types/unknown_trait_member`, `types/unknown_assoc_binding`, `types/unknown_trait_call` |
| E0528 | ``implementation of `{fun}` does not match trait `{trait}` `` | primary: the impl function | none | `types/trait_sig_mismatch`, `types/trait_sig_arity`, `types/trait_sig_param` |
| E0529 | ``type `{type}` does not implement trait `{trait}` `` | primary: call expression | none | `types/trait_bound_unsatisfied`, `types/assoc_bound_unsatisfied`, `types/collection_drop_manual_elements`, `types/drop_without_impl`, `types/drop_plain`, `types/drop_values`, `types/scratch_vector_drop`, `types/typed_backing`, `types/scratch_reserve_like`, `types/for_iter_unsatisfied`, `types/for_move_only_elements`, `types/for_shared_iter`, `types/trait_call_unimplemented`, `types/trait_impl_bound_unsatisfied`, `types/trait_second_bound` |
| E0530 | ``type `{type}` is not copyable and cannot satisfy `Copy``` | type application or call | none | `types/map_linear_key`, `types/set_move_only_key`, `types/copy_move_only`, `types/copy_assoc_type`, `types/copy_drop_type`, `types/slice_from_linear`, `types/std_bytes_same_linear`, `types/vec_clear_owned` |
| E0531 | ```Copy` is determined by the compiler`` | trait name | none | `types/copy_impl`, `types/copy_trait_declaration` |
| E0532 | ``ambiguous call `{a}.{b}`: multiple traits implement `{b}` `` | call expression | none | `types/ambiguous_trait_call`, `types/ambiguous_drop_bound`, `types/ambiguous_concrete_trait_call` |
| E0533 | ``cannot implement trait `{a}` for `{b}` `` | `impl` declaration | none | `types/invalid_impl_target`, `types/blanket_impl_target` |
| E0534 | ``fallible result of `{a}` is discarded`` | call expression | none | `types/discarded_result` |
| E0535 | ``duplicate `any` match arm for `{t}` `` | match arm | `first matched here` | `types/duplicate_any_arm` |
| E0536 | ``monomorphization recursion limit exceeded for `{a}` `` | recursive generic call | none | `types/polymorphic_recursion` |
| E0537 | ``cannot dereference `{type}` `` | the `*` operator | none | `types/deref_invalid` |
| E0538 | ``result error type `{type}` must be an `error` type`` | error type | none | `types/result_error_not_error`, `types/result_error_alias`, `types/result_error_generic`, `types/result_error_fun_type` |
| E0538 | ``error variant payload type `{type}` is not allowed in an `error` type`` | variant name | error payloads must be acyclic, borrow-free (except `<static>` slices), and copyable or `<heap>`-pinned `DropSafe` | `types/error_payload_borrow`, `types/error_payload_callable`, `types/error_payload_linear` |
| E0538 | ``cannot implement `Drop` for `error` type `{type}` `` | error type | error types use synthesized cleanup and cannot define a custom `Drop` | `types/error_drop_forbidden` |
| E0540 | `` `inspect.{name}` needs a pointer-like value, found `{type}` `` | the argument | planned with [`std:inspect`](LANGUAGE.md#inspecting-values-stdinspect); `pointer-like types are borrows, VecBuffer and function values` | planned |
| E0541 | ``empty range pattern `{range}` `` | primary: the range | none | `types/empty_range_pattern` |
| E0542 | ``alternatives must bind the same names with the same types`` | primary: the binding | none | `types/is_binding_in_or` |
| E0543 | ``pattern binding in `is` is only allowed in an `if` or `for` condition`` | primary: the binding | none | `types/is_binding_context` |
| E0544 | ``optional `or` cannot bind an error value`` | primary: the binding | none | `types/or_optional_binding` |
| E0545 | ``discard-only binding in `is` pattern`` | primary: the pattern | `use the variant name alone to test the tag` | `enum/is_discard_rejected` |
| E0546 | `wrong variant constructor form` | primary: the variant | `use parentheses for a single payload and braces for inline fields` | `enum/wrong_ctor_form` |
| E0547 | ``cannot zero-initialize buffer elements of type `{t}` `` | primary: allocation call | reserve capacity and push valid values, or allocate optional elements | `types/niche_initialization` |
| E0548 | trait `{a}` does not accept an item type argument | trait name | omit the argument | `types/trait_argument` |
| E0549 | an item type argument cannot be combined with an associated type binding | extra binding | specify Item once | `types/extra_item` |
| E0550 | ``invalid flow row type `{t}` `` | row type ref or column field | ``row types must be nonempty structs whose fields are integers, `bool`, fieldless `enum`s, or nested structs thereof`` | `flow/row_non_struct`, `flow/row_linear_col`, `flow/row_float_col`, `flow/row_borrow_col`, `flow/row_payload_enum`, `flow/row_array`, `flow/row_optional`, `flow/row_manual_drop` |
| E0551 | ``relation `{a}` has {n} column(s), found {m}`` | `a`: atom; sec: relation decl (`declared here`) | none | `flow/arity` |
| E0552 | ``duplicate column `{a}` in index`` | `a`: second col; sec: first (`first indexed here`) | none | `flow/index_dup_col` |
| E0553 | ``cannot derive rules into input relation `{a}` `` | `a`: rule head; sec: `in` decl (`declared as input here`) | ``only `rel` relations can appear in a rule head`` | `flow/rule_writes_in` |
| E0554 | ``unknown relation `{a}` in flow `{b}` `` | `a`: relation name in rule or `index` | none | `flow/unknown_rel`, `flow/index_unknown_rel` |
| E0555 | ``relation `{a}` is not declared as an input `in` relation`` | `flow.insert`/`remove`/`clear` call; sec: `rel` decl (`declared here`) | ``only `in` relations support external writes`` | `flow/insert_into_rel`, `flow/remove_from_rel` |
| E0556 | `` `{a}` is not allowed in a rule head`` | `_` or `..` token in head | `rule heads must construct complete rows` | `flow/head_wildcard`, `flow/head_rest` |
| E0557 | ``aggregate `{a}` is only allowed as a direct rule head argument`` | aggregate expression in body/guard/nested expr | none | `flow/agg_in_body`, `flow/nested_agg` |
| E0558 | ``aggregate `{a}` cannot output type `{t}` `` | head aggregate expr | `` `count` and `sum` require an integer column; `min` and `max` require a valid row column type`` | `flow/agg_type` |
| E0559 | ``unbound variable `{a}` in flow rule`` | offending variable in guard, `!` atom, or head | `every variable must appear in a positive body atom or be equated to bound variables` | `flow/unbound_head`, `flow/unbound_guard`, `flow/unbound_neg` |
| E0560 | ``relation `{a}` with an aggregate cannot be defined by multiple rules`` | second rule head; sec: first rule head (`first defined here`) | `combine inputs in an intermediate relation first` | `flow/agg_multi_rule` |
| E0561 | ``unstratifiable dependency cycle through `{a}` `` | cyclic head/atom; sec: strict edge (`negated atom here` or `aggregate here`) | edge chain witness `r1 -> ... -> r1` | `flow/unstratified_neg`, `flow/unstratified_agg` |
| E0562 | ``disallowed operation `{a}` in flow rule`` | impure op, call, or `&!` mutation | `flow rules and queries must be pure` | `flow/impure_guard`, `flow/impure_where` |
| E0563 | ``expected a flow relation expression in `flow.{a}` `` | `rel` argument expression | ``pass `&flow_val.rel_name` directly so the compiler can resolve its schema`` | `flow/where_detached`, `flow/new_non_flow` |
| E0564 | `` `flow.where` requires an inline pure closure literal`` | predicate argument | none | `flow/where_non_literal` |
| E0573 | ``bare `dyn` trait type must be behind `&`, `&!`, or `dyn<heap>` `` | the `dyn` token | none | `types/dyn_bare` |
| E0574 | ``trait `{a}` is not dyn-compatible: {u}`` | the trait path | none | `types/dyn_not_compatible` |
| E0575 | ``cannot coerce `{t}` to `&dyn {a}`: {u}`` | the coerced expression | none | `types/dyn_invalid_concrete` |
| E0576 | ``cannot call `&!Self` method `{a}` on shared `&dyn {b}` `` | the method name | none | `types/dyn_mut_on_shared` |
| E0577 | `` `{a}` is not a trait`` | the non-trait type | none | `types/dyn_not_trait` |
| E0580 | `duplicate tensor index binder` | offending tensor token | none | `tensor/dup_binder` |
| E0581 | `unbound tensor index` | offending tensor token | none | `tensor/unbound_index` |
| E0582 | `tensor output index has no extent` | offending tensor token | none | `tensor/unknown_extent` |
| E0583 | `unused reduction binder` | offending tensor token | none | `tensor/unused_reduction` |
| E0584 | `unsupported tensor operand rank` | offending tensor token | none | `tensor/bad_rank` |
| E0585 | `unsupported expression in tensor body` | offending tensor token | none | `tensor/constant_index` |
| E0586 | `invalid tensor schedule` | offending tensor token | none | `tensor/bad_schedule` |
| E0587 | `incompatible tensor vectorization` | offending tensor token | none | `tensor/scalar_lanes` |
| E0588 | `tensor destination must be mutable` | offending tensor token | none | `tensor/immutable` |
| E0589 | `unsupported tensor fusion plan` | offending binding or use | none | `tensor/fusion_plan` |
| E0590 | `parallel assignment has {n} target(s), found {m} value(s)` | first target | supply one value per target | `syntax/diag_types_multi_assign_arity` |
| E0591 | `expected a writable assignment target` | invalid target | use a local, field, index or dereference | `syntax/diag_parallel_invalid_target` |
| E0592 | `` `@cast` cannot produce a `char` `` | the cast | ``use `char.from_u32` from `std/char`, which rejects values that are not Unicode scalars`` | `types/cast_to_char` |
| E0593 | `` `&str` cannot be indexed `` | the index | ``use `str.as_bytes(s)[i]` for a byte or `str.chars(s)` for characters`` | `types/str_index`, `types/str_index_field`, `types/str_index_ref` |
| E0594 | `` `str` has no size of its own `` | the type | ``write `&str` `` | `types/str_unsized`, `types/str_unsized_array`, `types/str_unsized_type_arg` |
| E0595 | `a stack frame or a value in this function is too large` | the function, constant or type with a drop | none. The limit is 4 GiB, or 512 MiB for the offset of a thread's stack size | `types/function_too_large`, `types/function_too_large_constant`, `types/function_too_large_drop`, `types/function_too_large_last_slot` |
| E0596 | `` unknown target `{a}` `` | the target | use `macos-arm64` or `linux-x64` | `decl/asm_unknown_target` |
| E0596 | `` a second `asm` block for `{a}` `` | the target | keep one block per target | `decl/asm_repeated_target` |
| E0596 | `` `{a}` is not an instruction that `asm` blocks for `{b}` allow `` | the mnemonic | see the instruction table in docs/ASSEMBLY.md | `decl/asm_unknown_instruction` |
| E0596 | `` `{a}` doesn't take these operands `` | the mnemonic | see the instruction's forms in docs/ASSEMBLY.md | `decl/asm_wrong_operands` |
| E0596 | `` `{a}` is not a parameter, output, register, condition or label here `` | the name | declare it as a parameter or output, or use a fixed register | `decl/asm_unknown_name` |
| E0596 | `` the block never writes output `{a}` `` | the output | write the output before the block ends | `decl/asm_unwritten_output` |
| E0596 | `` `{a}` is read before the block writes it `` | the operand | write it first | `decl/asm_read_before_write` |
| E0596 | `` `{a}` reads flags that no earlier instruction set `` | the mnemonic | set the flags first, after the last label | `decl/asm_flags_unset` |
| E0596 | `` label `{a}` is defined twice `` | the second label | rename one label | `decl/asm_label_twice` |
| E0596 | `` label `{a}` isn't defined in this block `` | the branch's label | define the label in the same block | `decl/asm_label_missing` |
| E0596 | `the block needs {n} registers, and the target has {m}` | the target | use fewer fixed registers | `decl/asm_too_many_registers` |
| E0596 | `` an `asm` block takes 64-bit integers and slices of `u64`, not `{t}` `` | the parameter or function name | pass `u64`, `i64`, `usize` or a slice of `u64` | `decl/asm_param_type` |
| E0596 | `the block names {n} outputs, and the result needs {m}` | the target | name one output per value of the result | `decl/asm_output_count` |
| E0596 | `` `{a}` doesn't fit in this instruction `` | the number | load the number into a register first | `decl/asm_immediate_range` |
| E0596 | `` `{a}` already names a parameter, output, register, condition or label `` | the output or label | choose a name nothing else uses | `decl/asm_name_taken` |
| E0596 | `` this branch back to its label leaves unwritten what the label counts on `` | the branch | write the register before the loop, or before the branch | `decl/asm_branch_back` |
| E0596 | `` `{a}` can't be used twice here: the instruction needs different registers `` | the repeated register | use another register | `decl/asm_load_base` |
| E0497 | `cannot prove the argument bound for this call` | call or function value | guard the index against the declared owner and call directly | `decl/argument_bound` |
| E0498 | `cannot prove the declared index bound` | the bound or return | return the range index or use an inclusive bound for a length sentinel | `decl/result_bound` |
| E0499 | `expected a bounded comparison over a shared slice` | the clause | use a shared slice and valid element projections | `decl/constraint_range` |
| E0493 | `expected <= or == on two usize fields, matching unsigned bit fields, or shared slice lengths` | the constraint | use two matching fields | `decl/constraint_fields` |
| E0494 | `cannot prove the field constraint for this value` | the literal or cast | check the relation before construction | `types/constraint_proof` |
| E0495 | `replace the constrained value as a whole` | the field | construct a valid pair | `types/constraint_write` |
| E0496 | ``use of uninitialized local `{name}` `` | primary: the use; secondary: `declared here` | ``initialize `{name}` before using it`` | `ownership/diag_uninit_use`, `ownership/diag_uninit_self_assign`, `ownership/diag_uninit_field_assign`, `ownership/diag_uninit_index_call`, `ownership/diag_uninit_closure_capture`, `ownership/diag_uninit_defer_read` |
| E0496 | ``use of possibly uninitialized local `{name}` `` | primary: the use; secondary: `declared here` | ``initialize `{name}` on every branch before using it`` | `ownership/diag_uninit_maybe`, `ownership/diag_uninit_comptime_continue` |
| E0496 | ``owned value `{name}` is initialized inside a loop without being consumed`` | primary: the initialization; secondary: `declared here` | `consume it before the next iteration, or initialize it only on a path that breaks or returns` | `ownership/diag_uninit_linear_in_loop` |
| E0496 | ``cannot initialize outer local `{name}` inside `defer` `` | primary: the assignment; secondary: `declared here` | ``initialize `{name}` before registering `defer` `` | `ownership/diag_uninit_defer_init` |
| E0597 | `cannot infer map key and value types; use Map[K, V] { ... }` | the literal or entry | supply both types | `collections/diag_map_needs_type` |
| E0598 | `map literals require an import of std:map` | the literal | import `std:map` | `collections/diag_map_needs_import` |
| E0599 | `duplicate key in map literal` | the repeated key | keep one entry for that key | `collections/diag_duplicate_map_key`, `collections/diag_duplicate_map_bytes` |

#### 8.5.1 Comptime, const generics, and reflection (E07xx)

These codes are reserved for [comptime, const generics, and reflection](COMPTIME.md) (compile-time rejection, exit 1). Rows marked `planned` are reserved in Stage 0 and receive exact `diag_comptime_*` / `diag_const_generic_*` / `diag_meta_*` fixtures in the stage that implements them.

| Code | Message | Labels | Notes | Case |
| --- | --- | --- | --- | --- |
| E0701 | ``cyclic constant dependency through `{name}` `` | primary: the constant | dependency chain notes | `comptime/const_cycle` |
| E0702 | ``cyclic layout dependency through `{name}` `` | primary: the type or constant | dependency chain notes | `comptime/layout_cycle` |
| E0703 | ``disallowed operation `{op}` in `comptime` `` | primary: the comptime expression or call | names cleanup path when reached via `Drop`/`defer`, plus comptime stack trace | `comptime/non_pure_io`, `comptime/non_pure_in_drop`, `comptime/non_pure_thread`, `comptime/simd_op` |
| E0704 | `` `comptime` instruction budget exceeded `` | primary: the comptime expression | comptime stack trace | `comptime/fuel_exhausted` |
| E0705 | `` `comptime` expansion budget exceeded `` | primary: the `comptime for` loop | none | `comptime/for_expansion_limit` |
| E0706 | ``indirect or closure call is not supported in `comptime` `` | primary: the call | comptime stack trace | `comptime/indirect_call` |
| E0707 | `` `comptime` panic: {msg} `` | primary: the comptime expression | comptime stack trace | `comptime/panic` |
| E0708 | `` `comptime` call depth limit exceeded `` | primary: the comptime expression | comptime stack trace | `comptime/depth_exhausted` |
| E0709 | `` `comptime` scratch memory budget exceeded `` | primary: the comptime expression | comptime stack trace | `comptime/mem_budget`, `comptime/lexeme_budget` |
| E0710 | `expression is not known at compile time` | primary: the non-comptime expression | none | `comptime/runtime_var`, `comptime/runtime_error_at`, `comptime/indirect_error` |
| E0711 | `` `comptime` trap: {reason} `` | primary: the comptime expression | names overflow, division by zero, cast range, or bounds failure + comptime stack trace | `comptime/overflow`, `comptime/oob`, `comptime/div_zero`, `comptime/unused_invalid` |
| E0712 | ``linear or `Drop` type `{type}` cannot cross `comptime` boundary`` | primary: the comptime expression or publication call | none | `comptime/leak_linear` |
| E0713 | ``cannot publish mutable reference `{type}` as static data`` | primary: the publication call | none | `comptime/publish_mut_ref` |
| E0714 | ``cannot publish non-static borrow in `{type}` `` | primary: the publication call | none | `comptime/publish_dangling` |
| E0715 | ``cannot publish callable object `{type}` as static data`` | primary: the publication call | none | `comptime/publish_closure` |
| E0716 | ``const-generic instantiation limit exceeded for `{name}` `` | primary: the generic instantiation | none | `comptime/const_generic_expansion_cap` |
| E0717 | ``layout size overflow for type `{type}` `` | primary: the type | none | `comptime/layout_overflow` |
| E0718 | `` `@fields` requires a `struct` type, found `{type}` `` | primary: the type argument | none | `comptime/meta_fields_non_struct` |
| E0719 | ``comptime reflection descriptor `{name}` cannot escape its `comptime for` loop`` | primary: the escaping use | none | `comptime/meta_descriptor_escape` |
| E0720 | ``reflection descriptor `{name}` belongs to `{owner}`, not `{target}` `` | primary: the reflection descriptor | none | `comptime/meta_field_wrong_struct`, `enum/meta_foreign_field_descriptor`, `enum/meta_foreign_variant_descriptor` |
| E0721 | ``comptime type projection `{expr}` cannot be used as a value`` | primary: the type projection | none | `comptime/meta_field_type_escape` |
| E0722 | `` `@variants` requires an `enum` or `error` type, found `{type}` `` | primary: the type argument | none | `comptime/meta_variants_non_sum` |
| E0723 | ``type projection `{a}` requires a variant with a payload`` | primary: the type projection | ``guard the projection with `comptime if v.has_payload` `` | `enum/meta_payload_on_unit` |
| E0724 | `{msg}` | primary: supplied `SourceSpan` (from `meta.error_at`) or comptime invocation (from `meta.error`) | comptime stack trace | `comptime/user_error`, `comptime/trailing_lexeme`, `comptime/empty_input`, `comptime/imported_span`, `comptime/simd_lane`, `comptime/tensor_block`, `comptime/tensor_empty_block` |
| E0725 | ``invalid source span passed to `meta.error_at` `` | primary: the `meta.error_at` call | comptime stack trace | `comptime/invalid_span` |
| E0726 | `` `@ast` expansion budget exceeded `` | expansion call | | `ast/depth` |
| E0727 | `invalid or escaping syntax handle` | escaping expression | | `ast/escape` |
| E0728 | ``syntax inspection requires an active `@ast` expansion`` | parameter or inspection operation | | `ast/outside` |
| E0729 | ``invalid `@splice` binding`` | offending expression or binding | | `ast/rebind` |
| E0730 | `` `ast.of` requires an `@ast` parameter of the enclosing function `` | inspection operation | | `ast/of_ordinary` |
| E0731 | ``cannot splice and materialize the same `@ast` parameter`` | offending expression or binding | | `ast/mixed` |
| E0732 | ``invalid generated syntax`` | constructor expression | | `ast/integer` |
| E0733 | ``spliced expression cannot transfer control to its caller`` | offending expression or binding | | `ast/control` |
| E0734 | ``caller binding is unavailable at this splice`` | offending expression or binding | | `ast/invisible` |
| E0735 | ``unverified syntax must be spliced or materialized`` | offending expression or binding | | `ast/discard` |
| E0736 | ``a comptime map cannot select an allocation scope`` | allocation scope | | `collections/diag_static_map_scope` |
| E0737 | ``comptime maps require a standard integer, bool, char, byte slice or text key`` | map literal | | `collections/diag_static_map_key` |
| E0738 | ``cannot publish move-only resource `{t}` as static data`` | published type | | `collections/diag_static_map_atomic` |

### 8.6 Runtime panics (E06xx, exit 3)

Each panic's primary span is the expression that failed: the operator, the index or range, the cast, the push, or the call. Its file is wherever that expression lives, which may be an imported module.

| Code | Message | Case |
| --- | --- | --- |
| E0601 | `index {i} out of bounds for length {n}` | `panic/index_bounds` |
| E0601 | same, for a store | `panic/store_bounds` |
| E0602 | `slice range {a}..{b} out of bounds for length {n}` | `panic/slice_bounds`, `panic/simd_store` |
| E0603 | `push exceeds capacity {cap}` | `panic/push_capacity`, `panic/extend_capacity` |
| E0604 | `integer overflow in {op}` | `panic/overflow_add` |
| E0604 | same, for multiplication | `panic/overflow_mul` |
| E0604 | same, in an imported module | `panic/imported_module` |
| E0605 | `division by zero` | `panic/div_zero`, `panic/defer_panics_normal`, `panic/loop_mutated_div_zero` |
| E0606 | ``value {v} does not fit in `{type}` `` | `panic/cast_overflow`, `panic/cast_overflow_signed`, `panic/cast_negative` |
| E0607 | `stack overflow` (native stack red-zone limit exhausted; frame-size dependent) | `panic/stack_overflow`, `panic/stack_depth_after_cleanup_pruning` |
| E0608 | `free of a buffer that is not live` | none (the move checker rejects every program that could reach it) |
| E0609 | `{msg}`, from `@panic(msg)` | `panic/explicit`, `panic/opt_expect_none`, `panic/pruned_defer_paths`, `panic/tensor_depth` |
| E0610 | `panic while unwinding`, after both panics' reports | `panic/double_panic`, `panic/double_panic_destructor`, `panic/double_panic_thread`, `panic/double_panic_worker` |
| E0611 | `grow to capacity {cap} below length {len}` | `panic/grow_below_len` |
| E0612 | `free of a buffer holding {n} owned element(s)` | `panic/free_owned_elements` |
| E0613 | `string index {n} is out of range or inside a character` | `panic/str_boundary` |
| E0614 | ``the sandbox doesn't allow `{intrinsic}`, which needs `{capability}` `` | `interpreter/diag_sandbox_refused`, `interpreter/diag_sandbox_allowed_other`, `interpreter/diag_sandbox_exec` |
| E0615 | `the program ran more than {n} steps`: not a panic, so nothing catches it | `interpreter/diag_sandbox_steps` |
| E0616 | `the program printed more than {n} bytes`: not a panic either | `interpreter/diag_sandbox_output` |
| E0617 | `at step {n}, the program isn't where the last recording ended`: not a panic either | `interpreter/diag_record_diverged` |
| E0618 | ``at step {n}, there is no variable `{name}` with a value``: not a panic either | `interpreter/diag_record_variable` |
| E0619 | `all running threads wait for each other: {n}`: not a panic either | `interpreter/diag_sandbox_deadlock` |

A panic runs the trap: it reports, then unwinds through every frame's defers. [Panics](RUNTIME.md#panics-and-recovery) specifies the trap sequence and the frame lines every report gains.

### 8.7 Lint (E08xx, `tinfold lint`)

| Code | Message | Case |
| --- | --- | --- |
| E0801 | ``function `{name}` has cyclomatic complexity {n}, exceeding limit {m}`` | `lint/complexity` |
| E0802 | ``function `{name}` has {n} lines, exceeding limit {m}`` | `lint/function_lines` |
| E0803 | ``function `{name}` has nesting depth {n}, exceeding limit {m}`` | `lint/nesting_depth` |
| E0804 | `file has {n} lines, exceeding limit {m}` | `lint/file_lines` |
| E0805 | ``unused import `{name}` `` | `lint/unused_import` |
| E0806 | ``unused local `{name}` `` | `lint/unused_local` |
| E0807 | ``unused parameter `{name}` `` | `lint/unused_param` |
| E0808 | `` `{name}` should use snake_case `` | `lint/snake_case` |
| E0809 | `` `{name}` should use PascalCase `` | `lint/pascal_case` |
| E0810 | `trailing whitespace` | `lint/trailing_whitespace` |
| E0811 | `tab character found; use spaces` | `lint/tab_indent` |
| E0812 | `line has {n} characters, exceeding limit {m}` | `lint/line_length` |
| E0813 | `file does not end with a newline` | `lint/missing_newline` |
| E0814 | `` `{path}` needs formatting `` | `fmt/drift` |
| E0815 | ``parameter `{name}` passes large array by value`` | `tooling/lint_large_array_param` |

### 8.8 Driver and internal (E09xx, exit 2)

| Code | Message | Case |
| --- | --- | --- |
| E0901 | `usage: tinfold <run\|check\|build\|lint> [--color=always\|never] [--release\|--release-small\|--debugger] [--interpret] [--sandbox] [--allow=<name>,<name>] [--max-steps=<n>] [--max-memory=<bytes>] [--max-output=<bytes>] [--record=<module>] [--from=<n>] [--count=<n>] [--until=<line>,<line>] [--expect=<state>] [--inspect=<variable>] [--no-overflow-checks] [--prove-checks=off\|remove\|audit] [--verbose] [--warn-copy=<bytes>] [--check-library] [--mem-hooks] [--mem-profile=summary\|verbose\|arena-chunks\|copies\|trace] [--cpu-profile=summary\|folded] [--target=<name>] [--cc=<exe>] [--cache-dir=<dir>] [--cache-mode=read-write\|read-only\|refresh\|off] [--fresh] [--cache-max-mb=<n>] [--temp-dir=<dir>] [--jobs=<n>] [--source-root <dir>] [--import-root <dir>] [--module <name>=<file>] [--imports <module>=<names>] [-o <out>] <file.tin> [-- args] or tinfold fmt [--check] [--color=always\|never] [--target=<name>] [--] <file>...` | `driver/usage_unknown_command` |
| E0901 | same | `driver/usage_bad_color` |
| E0901 | same | `driver/usage_bad_mem_profile` |
| E0901 | same | `driver/usage_bad_cpu_profile` |
| E0901 | same | `driver/usage_build_no_output` |
| E0901 | same | `driver/usage_output_not_build` |
| E0901 | same | `driver/usage_no_source` |
| E0901 | same | `driver/debugger_small` |
| E0901 | same | `driver/debugger_release` |
| E0901 | same | `driver/usage_cc_empty` |
| E0901 | same | `driver/usage_cc_repeated` |
| E0901 | same | `driver/usage_target_repeated` |
| E0901 | same | `driver/usage_cache_dir_empty` |
| E0901 | same | `driver/usage_cache_mode`, `driver/usage_cache_size`, `driver/usage_fresh_duplicate` |
| E0901 | same | `driver/usage_temp_dir_empty` |
| E0901 | same | `driver/usage_fmt_cc` |
| E0901 | same | `fmt/usage` |
| E0902 | ``could not read `{path}` `` | `driver/missing_file`, `driver/lint_missing_file` |
| E0902 | same | `fmt/read`, `modules/diag_module_missing_file` |
| E0903 | ``could not write `{path}` `` | `driver/write_failed` |
| E0903 | same | `fmt/write` |
| E0904 | ``could not compile and link `{path}` `` (after any output from the C compiler itself) | `driver/link_failed` |
| E0905 | ``could not run `{path}` `` | none (the program was just built) |
| E0906 | ``could not find the native runtime `{path}` `` | none (cases always run inside the repository) |
| E0910 | `entry file must be inside its source root` | `driver/namespace_source_root` |
| E0911 | `incomplete TINFOLD_HOME (need std/drop.tin and runtime/tinfold-rt.c). Re-run scripts/install-home.sh` | `driver/namespace_library_missing` |
| E0912 | ``invalid import root `{path}` `` | `driver/import_root_missing` |
| E0913 | ``unsupported target `{name}` (expected `macos-arm64` or `linux-x64`)`` | `driver/target_unknown`, `driver/target_empty`, `driver/target_environment`, `driver/target_fmt` |
| E0914 | ``cannot run target `{name}` on this host`` | `driver/target_cross_run` |
| E0915 | ``cannot cross-build target `{name}` without `--cc` or `TINFOLD_CC` `` | `driver/target_cross_build` |
| E0916 | `unsupported host platform` | none (cases run on supported hosts) |
| E0917 | ``invalid job count `{text}` (expected a number from 1)`` | `driver/jobs_zero`, `driver/jobs_environment` |
| E0918 | ``invalid limit `{value}` (expected a number from 1)`` | `interpreter/diag_sandbox_bad_limit` |
| E0919 | ``invalid module `{text}` (expected `<name>=<file>`)`` | `modules/diag_module_invalid`, `modules/diag_module_invalid_name`, `modules/diag_module_name_library` |
| E0920 | ``module name `{name}` is already in use`` | `modules/diag_module_name_repeated`, `modules/diag_module_name_entry` |
| E0921 | ``invalid import list `{text}` (expected `<module>=<name>,<name>`)`` | `modules/diag_import_list_invalid`, `modules/diag_import_list_invalid_name`, `modules/diag_import_list_invalid_prefix` |
| E0922 | ``import list for `{module}`, which is not the entry file or a `--module` `` | `modules/diag_import_list_target` |
| E0923 | ``more than one import list for `{module}` `` | `modules/diag_import_list_repeated` |
| E0924 | ``unknown capability `{name}` (expected `fs`, `net`, `process`, `env` or `native`)`` | `interpreter/diag_sandbox_capability_unknown` |
| E0925 | ``invalid step `{value}` (expected a number from 0)`` | `interpreter/diag_record_step` |
| E0926 | ``invalid lines `{value}` (expected numbers from 1 with commas between them)`` | `interpreter/diag_record_lines` |
| E0927 | ``invalid state `{value}` (expected the one that a recording ended with)`` | `interpreter/diag_record_state` |
| E0928 | ``cannot record `{module}`, which is not a module of the program`` | `interpreter/diag_record_module` |
| E0929 | ``invalid manifest `{path}` `` | `libraries/diag_invalid_manifest` |
| E0930 | ``library name `{name}` is reserved`` | `libraries/diag_reserved_lib_name` |
| E0932 | ``dependency `{name}` is not cached locally (run `tinfold lib fetch`)`` | `libraries/diag_offline_dep_missing` |
| E0933 | ``lockfile entry for `{name}` is missing or stale (run `tinfold lib fetch`)`` | `libraries/diag_stale_lockfile` |
| E0934 | ``conflicting dependency specs for `{name}` (pin it in the root `tinfold.json`)`` | none (reserved for multi-manifest conflict resolution) |
| E0935 | ``dependency manifest cycle involving `{name}` `` | none (reserved for multi-manifest cycle detection) |
| E0936 | ``remote manifest dependency `{path}` escapes its repository snapshot`` | `libraries/diag_remote_path_escape` |
| E0937 | ``integrity mismatch for cached library `{name}` `` | none (verified via `--verify-deps` / `tinfold lib verify`) |
| E0938 | ``invalid library override `{text}` (expected `<name>=<dir>`)`` | `libraries/diag_invalid_lib_override` |
| E0939 | ``this syntax requires the `{name}` library (add `{name}` to `tinfold.json` or pass `--lib`)`` | none (reserved for missing language library hints) |
| E0999 | `internal compiler error: out of memory` | none (no source triggers it by design) |

The hosted runtime does not report why a read failed, so E0902 names only the path.

### 8.9 Rendering cases

These cases each check one rule from section 4, with whatever code is simplest to trigger.

| Rule | Case |
| --- | --- |
| Tab expansion in snippet and markers | `render/tab_expansion` |
| Column counts scalars after non-ASCII text | `render/unicode_column` |
| CRLF source | `render/crlf` |
| Zero-width span at end of input, with and without a final newline | `render/eof_newline`, `render/eof_no_newline` |
| Span crossing a line break | `render/multiline_span` |
| Gutter width grows with line 10 or later | `render/gutter_width` |
| Adjacent shown lines | `render/adjacent_lines` |
| Shown lines two apart get the middle line | `render/gap_one_line` |
| Shown lines further apart get `...` | `render/gap_ellipsis` |
| Primary and secondary on the same line | `render/same_line_labels` |
| Secondary label in another file | `names/private_member` |
| Error inside an imported module | `render/imported_module_error` |
| Multiple errors, source order, summary line | `render/multiple_errors` |
| Errors in two files, ordered by file | `render/multiple_files` |
| Error cap at 20 | `render/error_cap` |
| One error per function body | `render/one_per_function` |
| `--color=always` escape bytes | `render/color_always` |
| A later `--color=never` wins over `--color=always` | `render/color_last_flag_wins` |
| An empty source row renders as `<n> \|` with no trailing space | `render/empty_line` |
| Exactly 20 errors print the plain summary line | `render/error_cap_exact` |

### 8.9 Warnings

A warning never stops a compile and never changes its exit status. It starts with `warning[` in bold instead of `error[`, and `run`, `check` and `build` write it to stderr before the program starts. A caller that collects the report, such as a batch run, gets no warnings.

| Code | Message | Labels | Notes | Case |
| --- | --- | --- | --- | --- |
| E0816 | `copy of {n} bytes, exceeding limit {m}` | primary: the value copied | ``a reference `&T` reads the value without copying it`` | `tooling/diag_warn_large_copy` |
| E0817 | `move this comment above the declaration tags` | primary: the first comment after a tag | none | `lint/doc_before_tags` |

`tinfold lint` and the language server warn once per tagged function or type when a comment follows a tag before the declaration. Put the documentation above the first tag. The rule name for `lint-allow` is `doc-before-tags`. E0817 alone leaves the lint exit status at zero.

E0816 reports an expression that names a variable, a field, an element or a dereference and uses its whole value. It stays silent where a reference can't help: a value that can only move, a local that the function returns, and a read in place, such as a field, an element, a comparison, `@enum_tag` or a `match`. The tag of an optional or a result does not count. Library modules and compile-time code are exempt too. A generic function gets one warning for each place, not one for each instance.

The default limit is 256 bytes. On an Apple silicon Mac, a copy of up to 128 bytes took 1.7 ns, 256 bytes took 2.5 ns, and the time then doubled with the size.

## 9. Evals

- Diagnostic cases live in themed folders under `evals/mainline/` and use `diag_<phase>_<name>.tin`. The phase in the filename identifies the diagnostic family. Place imported fixtures under `evals/mainline/support/`. The runner uses the suite root for imports and fixture paths.
- Each case has `NAME.expect` and either `NAME.tin` or a `file=` override. The expectation gives `exit=` and the complete stderr as a `stderr <<EOF` text block ([runner implementation](../tools/runner/expect.tin)). Output containing invalid UTF-8 or color escapes uses `stderr_hex`.
- `.expect` may also give `command=` (replaces `run`), `args=` (space-separated flags before the file), `file=` (replaces the case file name), `env=KEY=VALUE` (repeatable), and `toolchain=` (runs the compiler with an isolated library fixture).
- Write the case source and a matching `.expect` file. `scripts/bless-diagnostics.py PREFIX...` fills in expected stderr from the compiler output. Review the diff against the intended diagnostic.
- `scripts/compiler-evals.sh` runs exact diagnostic cases with the rest of the mainline suite.

## 10. Updating diagnostics

Update the diagnostic row and exact stderr fixture with the compiler change that produces it. Run `scripts/diagnostics-coverage.sh` and follow the [eval policy](DECISIONS.md#2-eval-suites).
