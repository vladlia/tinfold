# Strings and Characters

**Status:** All stages are implemented, except the optional Unicode tables. See [progress](#71-progress).
[Language](LANGUAGE.md) · [Memory](MEMORY.md) · [Niche optimization](NICHE-OPTIMIZATION.md) · [Comptime](COMPTIME.md) · [Lexeme literals](LEXEME-LITERALS.md) · [Runtime](RUNTIME.md) · [Diagnostics](DIAGNOSTICS.md) · [Decisions](DECISIONS.md)

## 1. Motivation and Design Goals

Today Tinfold represents text as raw byte slices (`&Slice[u8]`) and growable byte buffers (`VecBuffer[u8]` / `StrBuf`). That conflates arbitrary binary data with UTF-8 text: callers can slice or mutate mid-codepoint without compile-time protection, string literals cannot be distinguished from byte buffers in overload-free generic APIs (`fmt`, `Map` keys, `io`), and everyday text operations require manual `std/utf8` plumbing.

This specification introduces first-class UTF-8 string and Unicode scalar character types that fit Tinfold's standing contracts:

1. **Zero-overhead representation.** `&str` and `&!str` reuse Tinfold's 16-byte slice representation (including optional niches). `char` is a 4-byte `i32` with a niche so `?char` is 4 bytes.
2. **UTF-8 invariant enforced at the boundary and preserved under borrows.** Valid UTF-8 is checked once on construction from external bytes (`str.from_utf8`) and guaranteed by the compiler for every `"..."` literal. Safe code cannot observe invalid UTF-8 through `&str`, `&!str`, or `String`, enforced by an explicit text-borrow invalidation rule (§6.2).
3. **Explicit allocation scopes, no hidden allocations.** Owned `String<s>` is arena- or heap-scoped via `<out>` / `<heap>` / `<arena>`, is move-only (`Drop`), and reports allocation failure through `AllocErr`.
4. **No O(1) character indexing traps.** Indexing `&str` with `s[i]` is a compile-time error; callers explicitly choose checked byte-range slicing (`s[lo..hi]`), byte access (`str.as_bytes(s)[i]`), or zero-allocation iterators (`str.chars(s)`, `str.char_indices(s)`).
5. **Clear separation between text and bytes.** Once migrated (Stage 2B), `"..."` produces `&<static>str`, while raw static byte slices use `b"..."` (`&<static>Slice[u8]`), symmetric with `'a'` (`char`) vs `b'a'` (`u8`).
6. **Systems-grade standard library.** `std/str` and `std/char` build on `std/utf8` and provide iterators, splitting, searching, trimming, replacement, parsing, formatting, and `Eq`/`Ord`/`Hash` implementations.

---

## 2. Core Types and Representation

### 2.1 `char` — Unicode Scalar Value

- **Kind:** Built-in primitive type (`TypeKind.Char`, registered in `compiler/src/tables.tin` and `bootstrap/src/tables.c` as a primitive type name, not a reserved keyword, so `import char "std/char"` remains valid).
- **Domain:** Every valid Unicode scalar value: `0x0000..=0xD7FF` and `0xE000..=0x10FFFF`. UTF-16 surrogates (`0xD800..=0xDFFF`) and values `> 0x10FFFF` are invalid and cannot be constructed in safe code.
- **Traits:** `Copy`, `Eq`, `Ord`, `Hash`, `DropSafe` (trivially sendable across threads per [Runtime](RUNTIME.md#threads-and-synchronization)).
- **Layout & Niche:**
  - `meta.size_of[char]() == 4`, `meta.align_of[char]() == 4` (`i32` in LLVM IR).
  - Single upper niche interval `0x00110000..=0xFFFFFFFF` (niche count `0xFFEF0000`), matching Tinfold's single-interval niche model ([Niche optimization](NICHE-OPTIMIZATION.md)):
    - `meta.size_of[?char]() == 4` (`none` encoded as `0x00110000`).
    - `meta.size_of[??char]() == 4` (outer `none` consumes the next niche value `0x00110001`).
    - Niche propagates through structs and arrays identically to `bool` and enums.
    - Surrogate values `0xD800..=0xDFFF` remain invalid present values even though the niche interval starts at `0x110000`.
    - No unchecked path through numeric generics, casts, or zero/default initialization can construct an invalid present `char` (`0` is U+0000, which is valid).
    - VM, comptime, and native LLVM lowering share identical encodings.
- **Conversions:**
  - `@cast(u32, c)` and `@cast(usize, c)` are always valid (zero-extending the scalar value).
  - A cast to a narrower integer (`@cast(u8, c)`) is checked and traps with `E0606` when the value does not fit. A cast to a float is rejected (`E0504`).
  - `@cast(char, n)` is rejected at compile time (`E0592`, `CastToChar`). Use `char.from_u32(n) -> ?char` (validates scalar range) or `char.from_u8(b) -> char` (infallible: maps `0x00..=0xFF` to Unicode scalar `U+0000..=U+00FF`, independent of UTF-8 decoding).

### 2.2 `&str` and `&!str` — Borrowed UTF-8 String Views

- **Kind:** Built-in unsized/view type (`TypeKind.Str`, registered in the primitive/type tables rather than as a reserved lexer keyword so `import str "std/str"` remains valid). Always appears behind `&` or `&!`.
  - `&<owner>str`: shared, immutable UTF-8 view (`Copy`, `Eq`, `Ord`, `Hash`).
  - `&!<owner>str` *(Stage 3)*: mutable UTF-8 view, deliberately non-`Copy` (a stronger restriction than `&!Slice[T]`, which currently permits copying, so mutable text views have single-handle discipline alongside the text-borrow invalidation rule in §6.2).
- **Layout (identical to slices):**
  Reuses Tinfold's existing 16-byte slice layout ([Niche optimization](NICHE-OPTIMIZATION.md), `compiler/src/check/layout.tin`):

  | Offset | Field | Meaning |
  | ---: | :--- | :--- |
  | 0 | Data pointer (`ptr`) | Pointer to UTF-8 byte sequence (`0` for empty, or `>= 4096`; `1..=4095` encodes optional niches such as `?&str`, `??&str`) |
  | 8 | Byte length (`usize`) | Length in UTF-8 bytes (`s.len`) |

  | Type | Size (bytes) | Align (bytes) |
  | :--- | ---: | ---: |
  | `char`, `?char`, `??char` | 4 | 4 |
  | `&str`, `?&str` | 16 | 8 |
  | `&!str`, `?&!str` | 16 | 8 |

- **Invariants & Operations:**
  - `s.len` returns the **byte length** (`usize`), O(1).
  - Direct indexing `s[i]` is a compile-time error (`StrIndexDisallowed`, suggesting `str.as_bytes(s)[i]` or `str.chars(s)`).
  - Range slicing `s[lo..hi]`, `s[lo..]`, `s[..hi]`, `s[..]` always yields `&<owner>str`, and explicit mutable range slicing `&!s[lo..hi]` on a `&!<owner>str` yields `&!<owner>str`, verifying `lo <= hi <= s.len` **and** that both `lo` and `hi` lie on UTF-8 character boundaries; violations trap at runtime with `PanicStrBoundary`.
  - Safe code cannot write raw bytes into `&!str`; in-place mutations go through `std/str` functions that preserve valid UTF-8.

### 2.3 `String<s>` — Owned Growable UTF-8 String

- **Kind:** Standard-library owning struct in `std/str` (re-exported via `pub alias std.String = String`):
  ```tinfold
  pub type String<s> struct {
      priv buf: VecBuffer[u8]<s>;
  }
  ```
- **Ownership, Scopes, and Views:**
  - Move-only (`Drop`), parameterized by storage scope `<s>` (`<heap>`, `<arena>`, `<out>`).
  - Heap-backed `String<heap>` is sendable across threads under Tinfold's compiler-checked storage sendability rules ([Runtime](RUNTIME.md#threads-and-synchronization)); no new `Send` trait is introduced.
  - `priv buf` prevents external code from writing arbitrary bytes into the backing buffer.
  - **Explicit owner-to-view conversion:**
    ```tinfold
    pub fun as_str<owner>(s: &<owner>String) -> &<owner>str
    pub fun as_mut_str<owner, s>(s: &!<owner>String<s>) -> &!<owner>str  // Stage 3
    ```
    Using explicit `str.as_str(&s)` keeps the compiler independent of a nominal library struct and avoids ambiguity in generic inference and `any` boxing. Automatic coercion may be considered later once its rules for generics and `any` are specified separately.
- **Relationship to `StrBuf`:**
  - **`StrBuf` is NOT aliased to `String`.** Existing `lib/std/strbuf.tin` exposes `push_byte`, `push_repeat`, and a public `buf` field that allow arbitrary non-UTF-8 bytes and ignore allocation errors.
  - `StrBuf` remains a byte builder during migration. Callers building binary/path bytes move to `VecBuffer[u8]` (or keep `StrBuf` explicitly as a byte builder); validated text callers migrate to `str.String`. `StrBuf` is retired only after auditing all call sites.

---

## 3. Literals and Lexical Syntax

### 3.1 String Literals (`"..."`)

- **Type:**
  - **Stages 1A–2A:** `"..."` retains its existing `&<static>Slice[u8]` type (deterministic rule — no ambiguous dual coercion during Stage 1). Tests and Stage 1B/2A code construct `&<static>str` via `str.from_utf8("...")!` or `comptime` `meta.publish_str(...)`.
  - **Stage 2B onward:** `"..."` has type `&<static>str`.
- **Encoding & Escapes:**
  - Source files are validated UTF-8 (`LexInvalidUtf8`). String literals are placed in `.rodata` (deduplicated via `SymKind.Rodata`).
  - Supported escapes: `\n`, `\r`, `\t`, `\\`, `\"`, `\0`, and `\u{HEX}` (1 to 6 hex digits, no `_`; must be a valid Unicode scalar value, otherwise `LexInvalidUnicodeEscape`).
  - `\xHH` is **disallowed** in `"..."` (`E0106`) because arbitrary bytes `0x80..=0xFF` can violate UTF-8.

### 3.2 Byte String Literals (`b"..."`)

- **Type:** `&<static>Slice[u8]`.
- **Content:** Printable ASCII bytes plus escapes `\n`, `\r`, `\t`, `\\`, `\"`, `\0`, and `\xHH` (exact 2 hex digits, `0x00..=0xFF`). Raw non-ASCII bytes and raw control characters inside `b"..."` are rejected (`LexByteStringNonAscii`).
- **Byte literal symmetry (`b'...'`):** `\xHH` is also added to `b'...'` byte literals (existing `lexer.tin` does not yet support `\xHH`), with its own lexer diagnostic `LexInvalidHexEscape` and coverage.

### 3.3 Character Literals (`'...'`) and Loop Label Disambiguation

- **Type:** `char`.
- **Content:** Exactly one Unicode scalar value: either one raw UTF-8 scalar (other than `'`, `\`, `\n`, `\r`) or an escape (`\n`, `\r`, `\t`, `\\`, `\'`, `\0`, `\u{HEX}`).
- **Disambiguation with loop labels (`'label`):** Tinfold already uses `'ident` for loop labels (`'outer: for ...`, `break 'a;`, `continue 'a;`, preserving `evals/mainline/control-flow/ergonomics.tin`). When the lexer encounters `'` in normal source code:
  1. If immediately followed by `'` → emit `LexEmptyChar` (`''`).
  2. If followed by `\` (escape sequence) → lex as a `CharLiteral` (validating the escape and requiring a closing `'`, else `LexCharEscape` / `LexInvalidUnicodeEscape` / `LexUnterminatedChar`).
  3. If followed by a single non-newline scalar and an **immediately closing `'`** → lex as `CharLiteral` (so `'a'` is always a `char` literal).
  4. Otherwise, if followed by an identifier start (`[A-Za-z_]`), scan the identifier (`[A-Za-z0-9_]*`). If it is **immediately followed by `'`, `\` or a non-ASCII byte** (e.g., `'ab'`, `'e\u{301}'`, or a decomposed `'é'`) → emit `LexCharTooLong`, because no label can be followed by one of those; otherwise (e.g., `'outer`, `'a:`, `break 'a;`, `continue 'a;`) → lex as `Label` (`'ident`), preserving all existing loop-label syntax (including single-letter labels).
  5. Otherwise (e.g., `'🌍x'` or `'` followed by a non-identifier character without a closing `'`) → emit `LexCharTooLong` or `LexUnterminatedChar`.

### 3.4 Interaction with Lexeme Literals (`@[...]`)

Per [Lexeme literals](LEXEME-LITERALS.md), `@[...]` preserves its existing DSL-neutral scanning rules unchanged:
- Apostrophe `'` remains punctuation inside `@[...]` (preserving `evals/mainline/lexemes/lexeme_vocabulary.tin`, including `f'` and `b'x'`).
- `b"..."` continues to scan as word `b` followed by string `"..."` under the existing 7-kind DSL-neutral `LexemeKind` vocabulary. The string part follows the string rules of §3.1: inside `@[...]`, `b"\xff"` is rejected and `b"\u{e9}"` is accepted.
- `meta.Lexeme.text` migrates from `&Slice[u8]` to `&str` in Stage 2B (valid because Tinfold source files are already validated UTF-8).

### 3.5 Raw String Literals (`r"..."`, `r#"..."#`) — Stage 3

- Type: `&<static>str`. Nothing between the quotes is an escape.
- `r`, any number of `#`s and `"` open the literal, and `"` with the same number of `#`s closes it. `r` before anything else is an identifier.
- The text may span lines and keeps its line breaks. The formatter leaves it as written.
- An unterminated one is E0105 at its opening quote.
- Raw strings are patterns wherever string literals are. An `import` path takes an ordinary string.
- Inside `@[...]`, `r"..."` stays the word `r` and a string (§3.4).

---

## 4. Operators, Pattern Matching, Traits, and Iteration

### 4.1 Equality, Ordering, and Normalization

- **`char`:** `==`, `!=`, `<`, `<=`, `>`, `>=` compare Unicode scalar values (`u32`). `match` and `is` support `char` literals and inclusive/half-open ranges (`'a'..='z'`, `'0'..='9'`, `'🌍'`). A range loop (`for c in 'a'..'z'`) is rejected, because the step would be arithmetic, and `char` is not a Flow key type.
- **`&str`:**
  - `==`, `!=` compare byte-for-byte equality.
  - `<`, `<=`, `>`, `>=` compare lexicographically by unsigned UTF-8 bytes (mathematically identical to Unicode scalar order).
  - **No Unicode normalization:** `"é"` (U+00E9) and `"e\u{301}"` (U+0065 U+0301) are distinct under `==`, `<`, and `Hash`.
  - `match` and `is` support `&str` string-literal patterns (`"build" | "check" -> ...`), requiring a `_` wildcard arm for exhaustiveness.
- **`String<s>`:** Operators compare views explicitly (`str.as_str(&a) == str.as_str(&b)` or `str.same(str.as_str(&a), str.as_str(&b))`).

### 4.2 Trait Implementations and Collections

Existing `std/cmp.Eq`, `std/cmp.Ord`, and `std/hash.Hash` take `Self` by value (`fun eq(a: Self, b: Self) -> bool`, `fun hash(v: Self) -> usize`), and [Language](LANGUAGE.md) requires primitive impls to live in the trait-defining module (orphan rule). Furthermore, `Map[K, V]` and `Set[K]` require `K: Copy`.

Therefore:
- **`char`** and **`&str`** implement `Eq` and `Ord` in `lib/std/cmp.tin`, and `Hash` in `lib/std/hash.tin`.
- **`String<s>`** does **not** implement by-value `Eq`/`Ord`/`Hash` (which would consume the owner) and is **not** a `Map`/`Set` key in Stages 1–2.
- **`Map[&str, V]` and `Set[&str]`** work out of the box (with `str.copy<arena>` to allocate durable borrowed `&<arena>str` keys in an enclosing arena, analogous to `slice.from`, and `map.get_ref_by` / `map.get_mut_by` for custom lookups). Owned `String` keys are deferred to a future borrowed-key / by-ref trait extension.
- **No implicit `Iterable` on `&str`:** Callers always choose the iteration unit explicitly (`str.chars`, `str.bytes`, `str.lines`).

| Type | `Copy` | `Drop` | `Eq` / `Ord` (`std/cmp`) | `Hash` (`std/hash`) |
| :--- | :---: | :---: | :---: | :---: |
| `char` | Yes | — | Yes | Yes |
| `&str` | Yes | — | Yes | Yes |
| `&!str` *(Stage 3)* | No | — | — | — |
| `String<s>` | No | Yes | — *(use `str.as_str`)* | — *(use `str.as_str`)* |

---

## 5. Standard Library API Design

Conventions ([Decisions](DECISIONS.md) §7): data first, options second, closure last; explicit `<out>` allocation scopes; explicit `<owner>` loan parameters declared on every returning view function; Markdown doc comments on every `pub` item.

### 5.1 `std/char`

```tinfold
pub fun from_u32(n: u32) -> ?char
pub fun from_u8(b: u8) -> char              // 0x00..=0xFF -> U+0000..=U+00FF (not UTF-8)
pub fun to_u32(c: char) -> u32
pub fun len_utf8(c: char) -> usize          // 1..=4
// Stage 1A: writes UTF-8 bytes into `dst[0..n]` and returns `Some(n)`.
// If `dst.len < len_utf8(c)`, returns `none` and leaves `dst` unmodified.
// `dst` can come from a `VecBuffer`, mutable slice, or fixed-size array via `&!arr[..]`.
pub fun encode_utf8(c: char, dst: &!Slice[u8]) -> ?usize
// Stage 3:
pub fun encode_utf8_str<owner>(c: char, dst: &!<owner>Slice[u8]) -> ?&<owner>str

pub fun is_ascii(c: char) -> bool
pub fun is_ascii_digit(c: char) -> bool
pub fun is_ascii_hex_digit(c: char) -> bool
pub fun is_ascii_alphabetic(c: char) -> bool
pub fun is_ascii_alphanumeric(c: char) -> bool
pub fun is_ascii_whitespace(c: char) -> bool
pub fun is_ascii_lowercase(c: char) -> bool
pub fun is_ascii_uppercase(c: char) -> bool
pub fun is_ascii_control(c: char) -> bool
pub fun is_ascii_punctuation(c: char) -> bool
pub fun is_combining_accent(c: char) -> bool
pub fun to_ascii_lowercase(c: char) -> char
pub fun to_ascii_uppercase(c: char) -> char
pub fun to_digit(c: char, radix: u32) -> ?u32 // radix must be in 2..=36; returns none otherwise

// Unicode 15.1 White_Space property (compact sorted range check)
pub fun is_whitespace(c: char) -> bool
```

### 5.2 `std/str` — Validation and Conversion (Built on `std/utf8`)

`std/str` and `std/utf8` share a single internal UTF-8 validator/decoder so error classification and lossy repair never drift.

```tinfold
pub type Utf8Err error {
    InvalidLead;        // stray continuation byte 0x80..=0xBF at sequence start
    InvalidContinuation;// expected 0x80..=0xBF continuation byte at byte 2..4
    TruncatedSequence;  // valid lead and valid available prefix cut off by end of slice
    OverlongEncoding;   // 0xC0..=0xC1 at lead, or overlong 3/4-byte prefix (E0 80..9F, F0 80..8F)
    SurrogateCodePoint; // U+D800..=U+DFFF (ED A0..BF)
    OutOfRange;         // 0xF5..=0xFF at lead, or > U+10FFFF (F4 90..BF)
}

pub fun is_utf8(bytes: &Slice[u8]) -> bool
pub fun first_invalid_utf8(bytes: &Slice[u8]) -> ?usize     // byte offset of the offending sequence start
pub fun from_utf8<owner>(bytes: &<owner>Slice[u8]) -> &<owner>str ! Utf8Err
pub fun from_utf8_owned<s>(buf: VecBuffer[u8]<s>) -> String<s> ! Utf8Err
// On error, `from_utf8_owned` drops `buf`. For non-destructive recovery (per `*_pending` convention):
// - If `*pending` is `none`, returns `none` (no-op, no error).
// - On valid UTF-8, empties `*pending` to `none` and returns `Some(String<s>)`.
// - On invalid UTF-8, leaves `*pending` unchanged (`Some(buf)`) and returns `Utf8Err`.
pub fun from_utf8_owned_pending<s>(pending: &!?VecBuffer[u8]<s>) -> ?String<s> ! Utf8Err
pub fun from_utf8_lossy(bytes: &Slice[u8]) -> String<out> ! AllocErr
// Replaces each maximal invalid prefix (matching `std/utf8.repair`) with U+FFFD, propagating `AllocErr`.

// Stage 3:
pub fun from_utf8_mut<owner>(bytes: &!<owner>Slice[u8]) -> &!<owner>str ! Utf8Err

// Zero-cost raw byte access
// Note: `from_utf8_owned<s>`, `from_utf8_owned_pending<s>`, and `into_bytes<s>` require
// backing-preserving ownership transfers on consumed `<s>` parameters (a Stage 2A compiler
// prerequisite, extending the open contract noted in `MEMORY.md`).
pub fun as_bytes<owner>(s: &<owner>str) -> &<owner>Slice[u8]
pub fun into_bytes<s>(s: String<s>) -> VecBuffer[u8]<s>
```

**Error classification precedence:** At sequence start `offset`, validate each available byte in sequence:
1. Check lead byte: `0x00..=0x7F` (valid ASCII), `0x80..=0xBF` → `InvalidLead`, `0xC0..=0xC1` → `OverlongEncoding`, `0xF5..=0xFF` → `OutOfRange`, `0xC2..=0xF4` → valid multi-byte lead.
2. For each subsequent expected byte `k` in `1..width`:
   - If `offset + k >= bytes.len`, the prefix validated so far is valid → report `TruncatedSequence`.
   - For `k == 1`, check restricted second-byte ranges first: `E0` with `0x80..=0x9F` → `OverlongEncoding`; `ED` with `0xA0..=0xBF` → `SurrogateCodePoint`; `F0` with `0x80..=0x8F` → `OverlongEncoding`; `F4` with `0x90..=0xBF` → `OutOfRange`; any byte outside `0x80..=0xBF` → `InvalidContinuation`.
   - For `k >= 2`, any byte outside `0x80..=0xBF` → `InvalidContinuation`.
Thus `E2 41` reports `InvalidContinuation` (the available second byte `0x41` is already invalid), while `E2 82` at EOF reports `TruncatedSequence`. `first_invalid_utf8` always reports the **start offset of the invalid sequence**.

### 5.3 `std/str` — Inspection and Slicing

```tinfold
pub fun len(s: &str) -> usize
pub fun is_empty(s: &str) -> bool
pub fun is_ascii(s: &str) -> bool
pub fun char_count(s: &str) -> usize
pub fun is_char_boundary(s: &str, index: usize) -> bool
pub fun floor_char_boundary(s: &str, index: usize) -> usize
pub fun ceil_char_boundary(s: &str, index: usize) -> usize

pub fun slice<owner>(s: &<owner>str, lo: usize, hi: usize) -> ?&<owner>str
pub fun split_at<owner>(s: &<owner>str, mid: usize) -> ?(&<owner>str, &<owner>str)
pub fun slice_mut<owner>(s: &!<owner>str, lo: usize, hi: usize) -> ?&!<owner>str  // Stage 3

pub fun char_at_byte(s: &str, byte_index: usize) -> ?char
pub fun first_char(s: &str) -> ?char
pub fun last_char(s: &str) -> ?char
pub fun nth_char(s: &str, n: usize) -> ?char
```

### 5.4 `std/str` — Zero-Allocation Iterators

**Iterator loan tracking:** A struct that holds one borrowed `&str` needs no loan parameter, because the checker follows the stored view (§6.2). That holds for two stored views as well, so no loan tags are needed on the iterator types.
- Single-borrow iterators (`CharIter`, `RevCharIter`, `CharIndexIter`, `LineIter`, `SplitCharIter`, `SplitWhitespaceIter`) depend only on the source `<owner>` and land in **Stage 1B**.
- Two-borrow iterators (`SplitIter`, `RSplitIter`, `SplitNIter`) hold both the source and the delimiter, and cannot outlive either. The checker does not tell the two apart across a function boundary, so a piece keeps the delimiter borrowed too. They land in **Stage 3**. In Stage 1B, `split_once` / `rsplit_once` and `split_char` cover common splitting needs with a single loan.

```tinfold
// Stage 1B
pub fun chars<owner>(s: &<owner>str) -> CharIter
pub fun rev_chars<owner>(s: &<owner>str) -> RevCharIter
pub fun char_indices<owner>(s: &<owner>str) -> CharIndexIter
pub fun bytes<owner>(s: &<owner>str) -> SliceIter[u8]       // borrows s's bytes
pub fun lines<owner>(s: &<owner>str) -> LineIter
pub fun split_char<owner>(s: &<owner>str, delim: char) -> SplitCharIter
pub fun split_whitespace<owner>(s: &<owner>str) -> SplitWhitespaceIter
pub fun split_once<owner>(s: &<owner>str, delim: &str) -> ?(&<owner>str, &<owner>str)
pub fun rsplit_once<owner>(s: &<owner>str, delim: &str) -> ?(&<owner>str, &<owner>str)

// Stage 3 (two-loan iterators)
pub fun split(s: &str, delim: &str) -> SplitIter
pub fun rsplit(s: &str, delim: &str) -> RSplitIter
pub fun split_n(s: &str, max: usize, delim: &str) -> SplitNIter
```

**Stage 1B single-loan iterator shape (`LineIter`, pseudocode skeleton):**
```tinfold
pub type LineIter struct {
    priv rest: &str;
}

pub fun lines<owner>(s: &<owner>str) -> LineIter {
    return LineIter { rest = s };
}

impl Iter for LineIter {
    type Item = &str;
    fun next(it: &!Self) -> ?&str {
        if it.rest.len == 0 {
            return none;
        }
        line := it.rest; // real impl splits at '\n' (stripping preceding '\r') and advances `it.rest`
        it.rest = it.rest[it.rest.len..it.rest.len];
        return line;
    }
}
```
Crucially, `it: &!Self` borrows the iterator only for the duration of `next`, while the returned `?&str` carries the loan of the original text. A yielded line can therefore **outlive the iterator itself** while remaining tied to (and invalidated by mutation/drop of) the underlying `<owner>` storage.

### 5.5 `std/str` — Searching, Prefix/Suffix, and Trimming

```tinfold
pub fun same(a: &str, b: &str) -> bool
pub fun less_lex(a: &str, b: &str) -> bool
pub fun starts_with(s: &str, prefix: &str) -> bool
pub fun ends_with(s: &str, suffix: &str) -> bool
pub fun contains(s: &str, needle: &str) -> bool
pub fun contains_char(s: &str, ch: char) -> bool

pub fun find(s: &str, needle: &str) -> ?usize
pub fun rfind(s: &str, needle: &str) -> ?usize
pub fun find_char(s: &str, ch: char) -> ?usize
pub fun rfind_char(s: &str, ch: char) -> ?usize
pub fun find_by(s: &str, pred: &fun(char) -> bool) -> ?usize
pub fun rfind_by(s: &str, pred: &fun(char) -> bool) -> ?usize

pub fun strip_prefix<owner>(s: &<owner>str, prefix: &str) -> ?&<owner>str
pub fun strip_suffix<owner>(s: &<owner>str, suffix: &str) -> ?&<owner>str

pub fun trim<owner>(s: &<owner>str) -> &<owner>str
pub fun trim_start<owner>(s: &<owner>str) -> &<owner>str
pub fun trim_end<owner>(s: &<owner>str) -> &<owner>str
pub fun trim_char<owner>(s: &<owner>str, ch: char) -> &<owner>str
pub fun trim_by<owner>(s: &<owner>str, pred: &fun(char) -> bool) -> &<owner>str
```

### 5.6 `std/str` — Owned `String<s>` Construction, Mutation, and Transforms

```tinfold
// Construction, durable arena copy, & explicit view (Stage 1B / 2A)
pub fun copy(s: &str) -> &<out>str ! AllocErr    // arena/out-allocated borrowed view (analogous to `slice.from`)
pub fun new() -> String<out>
pub fun with_cap(cap: usize) -> String<out> ! AllocErr
pub fun from(s: &str) -> String<out> ! AllocErr
pub fun from_char(c: char) -> String<out> ! AllocErr
pub fun as_str<owner>(s: &<owner>String) -> &<owner>str

// Capacity & mutation (Stage 2A)
pub fun cap<s>(s: &String<s>) -> usize
pub fun reserve<s>(s: &!String<s>, additional: usize) -> void ! AllocErr
pub fun clear<s>(s: &!String<s>)
pub fun push<s>(s: &!String<s>, part: &str) -> void ! AllocErr
pub fun push_all<s>(s: &!String<s>, parts: &Slice[&str]) -> void ! AllocErr
pub fun push_char<s>(s: &!String<s>, c: char) -> void ! AllocErr
pub fun pop_char<s>(s: &!String<s>) -> ?char
pub fun truncate<s>(s: &!String<s>, byte_len: usize)
pub fun insert_str<s>(s: &!String<s>, at: usize, part: &str) -> void ! AllocErr
pub fun remove_char<s>(s: &!String<s>, at: usize) -> char

// Allocating transforms (Stage 2A / Stage 3)
pub fun reversed(s: &str) -> String<out> ! AllocErr
pub fun to_ascii_lowercase(s: &str) -> String<out> ! AllocErr
pub fun to_ascii_uppercase(s: &str) -> String<out> ! AllocErr
pub fun repeat(s: &str, count: usize) -> String<out> ! AllocErr
pub fun concat(parts: &Slice[&str]) -> String<out> ! AllocErr
pub fun join(parts: &Slice[&str], sep: &str) -> String<out> ! AllocErr
pub fun concat_view(parts: &Slice[&str]) -> &<out>str ! AllocErr
pub fun join_view(parts: &Slice[&str], sep: &str) -> &<out>str ! AllocErr
pub fun replace(s: &str, from: &str, to: &str) -> String<out> ! AllocErr
pub fun replace_n(s: &str, from: &str, to: &str, count: usize) -> String<out> ! AllocErr

// In-place UTF-8-preserving transforms on `&!str` (Stage 3)
pub fun make_ascii_lowercase(s: &!str)
pub fun make_ascii_uppercase(s: &!str)
pub fun reverse_in_place(s: &!str)

// Strict parsing (Stage 2A)
// `T` for `parse_uint`: `u8`, `u16`, `u32`, `u64`, `usize`.
// `T` for `parse_int`:  `i8`, `i16`, `i32`, `i64`, `isize`.
pub fun parse_uint[T](s: &str, radix: u32) -> ?T
pub fun parse_int[T](s: &str, radix: u32) -> ?T
pub fun parse_bool(s: &str) -> ?bool
pub fun parse_f64(s: &str) -> ?f64
```

### 5.7 Behavioral Contracts (Edge Cases)

| Operation | Exact Contract |
| :--- | :--- |
| `find(s, "")` / `rfind(s, "")` | Returns `Some(0)` and `Some(s.len)` respectively. |
| `split_once(s, "")` / `rsplit_once(s, "")` | Returns `Some(("", s))` and `Some((s, ""))`. |
| `split(s, "")` | Yields `""`, then each 1-scalar slice, then trailing `""` (advancing by scalar width; guarantees termination). |
| `split_n(s, max, delim)` | `max == 0` yields nothing; `max == 1` yields `s` unchanged; `max >= 2` yields up to `max - 1` split segments plus the unsplit remainder (including trailing empty piece if `s` ends with `delim`). |
| `replace(s, from, to)` / `replace_n` | Left-to-right non-overlapping matches (`replace("aaa", "aa", "x") == "xa"`). For `from == ""`, inserts `to` before each scalar and after the last scalar (guaranteeing termination). `replace_n(..., 0)` returns a copy of `s`. |
| `lines(s)` | Empty `""` yields 0 lines. A final `\n` or `\r\n` does **not** produce a trailing empty line; consecutive `\n\n` yields an empty line between them; lone `\r` is preserved as content (not a line break). |
| `char_at_byte(s, i)` | Returns `none` if `i >= s.len` or `!is_char_boundary(s, i)`. |
| `floor_char_boundary(s, i)` / `ceil_char_boundary(s, i)` | If `i >= s.len`, both return `s.len`. Otherwise snaps down/up to the nearest valid UTF-8 boundary (`0..=s.len`). |
| `truncate(s, byte_len)` | If `byte_len >= s.len`, no-op. If `byte_len < s.len` and `!is_char_boundary(s, byte_len)`, traps with `PanicStrBoundary`. |
| `remove_char(s, at)` | Traps as slicing does: with `PanicStrBoundary` if `at` is out of range or inside a character, and with an index error (`E0601`) if `at >= s.len`. |
| `push(s, part)` / `insert_str(s, at, part)` | Borrow-checker text-invalidation (§6.2) prevents `part` from aliasing `s`'s live buffer while mutating `s` (rejecting self-aliasing at compile time). `insert_str` traps with `PanicStrBoundary` if `at > s.len` or `!is_char_boundary`. |
| `repeat` / `join` / `replace` | Checked byte-size arithmetic (`num.checked_mul` / `checked_add`); overflow returns `AllocErr`. `repeat(s, 0)` and `join([], sep)` return empty `String` without allocating. |
| `trim` / `split_whitespace` | Uses `char.is_whitespace` (Unicode 15.1 `White_Space` property). `split_whitespace` skips leading, trailing, and consecutive runs of whitespace. |
| `reverse_in_place` / `reversed` | Reverses characters and keeps each combining accent on its letter: `"e\u{301}a"` becomes `"ae\u{301}"`. The accents are those of `char.is_combining_accent`: U+0300–U+036F, U+1AB0–U+1AFF, U+1DC0–U+1DFF, U+20D0–U+20FF and U+FE20–U+FE2F. Other extended grapheme clusters (script-specific marks, flags, joined emoji) come apart. `reverse_in_place` executes with no callbacks and no panicking operations after initial bounds, so no intermediate invalid UTF-8 state is ever observable even under panic recovery. |
| `parse_uint` / `parse_int` / `parse_bool` / `parse_f64` | Strict parsing: no leading/trailing whitespace, no `_` separators; `radix` in `2..=36`; optional leading `-` (and `+`) for `parse_int`; overflow returns `none`; `parse_bool` accepts only `"true"` / `"false"`; `parse_f64` accepts standard decimal `[+-]?digits(.digits)?([eE][+-]?digits)?`. |

### 5.8 Formatting, I/O, and Filesystem Boundary

- **`any` stays `Copy`-only:** `any` wraps copyable values ([Language](LANGUAGE.md)), so `char` and `&str` pass directly into `[...]` argument slices, while move-only `String` is passed via `str.as_str(&s)`.
- **Text vs. binary formatting boundary:**
  - `fmt.format(out: &!VecBuffer[u8], pattern: &Slice[u8], args: &Slice[any])` remains the byte-oriented formatter. Since Stage 1A it writes a `char` as UTF-8.
  - `fmt.format_str(out: &!String<s>, pattern: &str, args: &Slice[any]) -> void ! FormatErr` and `fmt.format_string(pattern: &str, args: &Slice[any]) -> String<out> ! FormatErr` format **validated text**: they accept `char`, `&str`, integers, and `bool`, and **reject** raw `&Slice[u8]` (`FormatErr.UnsupportedType`) so invalid bytes cannot silently corrupt a `String` (callers must validate with `str.from_utf8` or convert with `str.from_utf8_lossy`). On error, `out` remains valid UTF-8 containing the prefix written before the error.
- **`std/io` (Stage 2B):** `io.print`, `io.println`, `io.eprint`, `io.eprintln`, `io.printf`, `io.printlnf`, `io.eprintf`, `io.eprintlnf` take `&str` (using `fmt.format_str`); `io.write_stdout` / `io.write_stderr` remain `&Slice[u8]` for binary I/O.
- **`std/fs` (Stage 2B):**
  ```tinfold
  pub type FsTextErr error {
      IoFailure;    // mapped from `IoErr` during open/stat/read
      InvalidUtf8;  // mapped from `Utf8Err` during `str.from_utf8_owned`
      OutOfMemory;  // mapped from `AllocErr` when sizing the buffer
  }

  pub fun read_to_string(path: &str) -> String<out> ! FsTextErr
  pub fun write_string(path: &str, text: &str) -> void ! IoErr
  ```
  Added alongside byte-oriented `fs.read_file` / `fs.write_file`.

---

## 6. Compiler, Borrow Checking, Comptime, and Tooling

### 6.1 Compiler Internals (Data Tables First)

Per [Decisions](DECISIONS.md) §6, all new names live in `compiler/src/tables.tin` and `bootstrap/src/tables.c`:
- `TypeKind.Char`, `TypeKind.Str`, `TypeKind.MutStr`.
- Minimal `@internal` intrinsics (usable only inside `lib/std` with `enable @internals`):
  - `@str_from_bytes_unchecked<owner>(bytes: &<owner>Slice[u8]) -> &<owner>str`
  - `@str_from_bytes_mut_unchecked<owner>(bytes: &!<owner>Slice[u8]) -> &!<owner>str` *(Stage 3)*
  - `@str_as_bytes<owner>(s: &<owner>str) -> &<owner>Slice[u8]`
  - `@str_as_bytes_mut_unchecked<owner>(s: &!<owner>str) -> &!<owner>Slice[u8]` *(Stage 3, trusted `std/str` only for in-place UTF-8 transforms)*
  - `@arena_alloc_bytes_mut(count: usize)<out> -> &!<out>Slice[u8] ! AllocErr` *(trusted `std/str` construction only for `concat_view` / `join_view`: allocation is writable only while initializing valid UTF-8, retains no escaping mutable alias, and freezes via `@str_from_bytes_unchecked(buf[..])` as the final expression; see [STRING-ERGONOMICS.md](STRING-ERGONOMICS.md#34-storage-proof--text-immutability-soundness))*
  - `@char_from_u32_unchecked(n: u32) -> char`
- Everything else in `std/str` and `std/char` is ordinary Tinfold code.

### 6.2 Borrow Checking and Text-Borrow Invalidation (Extension to `DECISIONS.md` §9)

[Memory](MEMORY.md) normally permits in-place element writes (like `buf[0] = 0xff`) while a shared `&Slice[u8]` view into `buf` is live, because storage validity is preserved. That rule is **unsound for `&str`**:
1. Overwriting `buf[0] = 0xff` while `text := str.from_utf8(&buf)!` is live destroys the UTF-8 invariant.
2. Even a UTF-8-preserving mutation like `str.reverse_in_place(mutable_text)` can shift character boundaries under a live substring `prefix := text[0..2]`.
3. Mutating a `String` or `&!str` whose `&str` view is retained as a `Map[&str, V]` key alters its hash and breaks map lookup.

**Required borrow-checker rule (explicit extension to [Decisions](DECISIONS.md) §9):**
The checker rejects a helper write through a local mutable alias while a
subslice of the same owner's text remains live (`E0484`, covered by
`diag_names_string_slice_alias_helper`). A separate allocation in the same
arena stays writable (`str_concat_view`). The arena tag establishes storage
lifetime. It does not establish that every writable alias has disappeared.
`join_view` keeps the mutable bytes local and returns immediately after freezing
them. The unchecked append helpers are private to `std/str/build`, where
`append` and `join` check capacity before the first write.

- **Text-borrow invalidation (shared `&str` and mutable `&!str`):**
  - A live `&str` (or iterator/struct/map retaining a `&str`) creates a **content-frozen view** over its backing storage root. Any mutable write to the backing storage (direct element write `buf[i] = ...`, mutable slice write, `String` mutation, `&!str` mutation, or helper call with write effects on that root) **invalidates** all live `&str` views and iterators derived from that root (`E04xx: TextBorrowInvalidated`), propagated through function effect summaries, aliases, and aggregate fields.
  - A live `&!str` *(Stage 3)* likewise freezes its backing storage root against all writes through **any other alias** (direct element write `buf[i] = ...`, pre-existing `&!Slice[u8]`, `String` mutation, or helper call with write effects on that root): non-`Copy` alone does not imply exclusivity under Tinfold's aliasing model. Only authorized UTF-8-preserving operations invoked through that `&!str` view itself may modify its contents while keeping that view valid (and those operations still invalidate any live shared `&str` subviews derived from that root).
  - Both rules reuse Tinfold's existing invalidation architecture (the effect-summary and root-tracking machinery that already catches vector growth invalidation `E0419`), extended from "reallocating writes" to **all writes** whenever a live text view is active on that root.
- **Loan parameters on structs & compound returns:**
  - Stage 1B supports `<owner>` loan parameters in `?&<owner>str` and `?(&<owner>str, &<owner>str)`. Single-loan iterator structs need no loan parameter: the checker already follows the `&str` stored in them.
  - Stage 3 adds two-view iterator structs (`SplitIter`) and mutable view returns (`&!<owner>str`). A mutable parameter can carry a named tag only in a function that returns text from it, so `E0481` still rejects the tag elsewhere.

### 6.3 Comptime, Publication, and Reflection

Following [Comptime](COMPTIME.md) §1B:
- `char`, `&str`, and `String` (using comptime scratch arenas) work in `comptime` evaluation.
- `meta.publish_str(s: &str) -> &<static>str`:
  - Copies `s`'s UTF-8 bytes into immutable static `.rodata` storage.
  - Rejects runtime calls (`E0710`), mutable `&!str` views, and owning `String` values (pass `str.as_str(&s)`).
  - Preserves typed relocations when `&<static>str` is stored inside published structs/arrays.
  - Charges comptime scratch-memory and instruction budgets; comptime `PanicStrBoundary` fails compilation with a comptime trap diagnostic.
- Public `std/meta.TypeKind` adds `Char` and `Str` (and `MutStr` in Stage 3) alongside compiler-internal `TypeKind`.
- Layout tests use `meta.size_of` / `meta.align_of` (from `lib/std/meta.tin`), not the unimplemented `std/inspect`.

### 6.4 Diagnostics

Exact diagnostic codes are assigned at implementation time and verified by `scripts/diagnostics-coverage.sh`:
- **Lexer (`E01xx`):** `LexEmptyChar`, `LexCharTooLong` and `LexCharEscape` (`E0115`), `LexUnterminatedChar` (`E0116`), `LexInvalidUnicodeEscape` (`E0117`), `LexInvalidHexEscape` (`E0118`), `LexByteStringNonAscii` (`E0119`), and the existing `E0106` for an unsupported escape in a string or byte string.
- **Borrow Checker (`E04xx`):** `TextBorrowInvalidated` (`E0484`: writing to backing bytes or mutating a `String` while a `&str` view or iterator into it is live).
- **Type Checker (`E05xx`):** `CastToChar` (`E0592`), `StrIndexDisallowed` (`E0593`), and `StrUnsized` (`E0594`).
- **Runtime Traps (`E06xx`):** `PanicStrBoundary` (`E0613`: string slice/truncate/remove index out of range or not on a UTF-8 character boundary).

### 6.5 Rust Seed Policy (`bootstrap/`) and Tooling

Per [Decisions](DECISIONS.md) §1:
- **Seed (`bootstrap/`):** Gains accepting paths as soon as the transitive source closure needed for self-hosting (including imported `lib/std/` modules) uses `char`, `b"..."`, `'...'`, `&str`, or the `@str_*` / `@char_*` intrinsics. All validation, rejection diagnostics, text-borrow invalidation, and boundary traps live exclusively in the Tinfold compiler. Stage 1A needs no `char` in the seed: it skips the `impl ... for char` blocks in `std/cmp` and `std/hash`, whose type it does not know, and nothing in the compiler's own closure uses them. The seed does support `u32`, and from Stage 1B it reads `&str` as `&Slice[u8]` with `@str_as_bytes` and `@str_from_bytes_unchecked` as copies.
- **Tooling (shipped with each syntax stage):** `tinfold fmt`, `tinfold lint`, `tinfold-lsp`, Tree-sitter, Zed, and `tinstudy` are updated in the same stage as any new syntax (`'...'`, `b"..."`, `\u{...}`, `\xHH`).

---

## 7. Phased Rollout Plan

| Stage | Scope |
| :--- | :--- |
| **1A** | `char` primitive, `'...'` literals (with `'label` disambiguation), `\u{...}` and `\xHH` escapes, `b"..."` byte string literals, unchanged DSL-neutral `@[...]` lexeme capture, `char` niche (`?char` / `??char` / aggregates), `meta.TypeKind.Char`, `std/char` (with byte-writing `encode_utf8 -> ?usize`), and `std/cmp` / `std/hash` impls for `char`. |
| **1B** | Immutable `&str` (16-byte slice layout + optional niches), text-borrow invalidation rule (`TextBorrowInvalidated`), `meta.TypeKind.Str`, `meta.publish_str`, `str.copy`, validated construction (`from_utf8`, `is_utf8`, `first_invalid_utf8`), `as_bytes`, checked slicing & `PanicStrBoundary`, `==`/`<`/`Hash`, and single-loan iterators (`chars`, `rev_chars`, `char_indices`, `lines`, `split_char`, `split_whitespace`, `split_once`, `rsplit_once`). `"..."` stays `&<static>Slice[u8]`. |
| **2A** | Backing-preserving ownership transfers on `<s>` parameters, `String<s>` with `priv buf`, explicit `str.as_str`, `from_utf8_owned` / `from_utf8_owned_pending` / `from_utf8_lossy`, fallible mutation (`push`, `push_char`, `pop_char`, `truncate`, `insert_str`, `remove_char`), allocating transforms (`reversed`, `to_ascii_*`, `repeat`, `join`, `replace`, `replace_n`), `parse_*`, and `fmt.format_str` / `fmt.format_string`. |
| **2B** | Flip `"..."` default type to `&<static>str` and enable `&str` string-literal `match` patterns; add seed accepting paths; migrate `std/io`, `std/fs`, `std/env`, `std/process`, `meta.Lexeme.text`, and `compiler/src/` (using `b"..."` where raw bytes are intended); keep `StrBuf` as an explicit byte builder until callers are audited. |
| **3** | Mutable `&!str` views (`from_utf8_mut`, `as_mut_str`, `slice_mut`, `reverse_in_place`, `make_ascii_*`), multi-loan iterators (`split`, `rsplit`, `split_n`), SWAR/Two-Way search optimization, optional Unicode tables, and raw string literals (`r"..."`, `r#"..."#`). |

### 7.1 Progress

As of 2026-12-21:

| Stage | State |
| :--- | :--- |
| **1A** | Implemented. The seed also gained `u32`, the representation of `char`. |
| **1B** | Implemented. The seed reads `&str` as the bytes it borrows. |
| **2A** | Implemented. `<s>` on a `VecBuffer` or `String` parameter names its storage, and a function can return an owner in it. `parse_f64` rounds correctly. `format` and `format_str` share one pattern parser, so width and base specs work in both. |
| **2B** | Implemented. The compiler and the library write their byte strings as `b"..."`. Functions that take paths, program arguments or `meta.error` messages still take bytes. The seed reads both literals as bytes and has no string patterns, because `compiler/src` uses none. |
| **3** | Implemented without the optional Unicode tables: `&!str` and its in-place functions, `split`, `rsplit` and `split_n`, raw string literals, and Two-Way substring search, which takes linear time on any input. |

Known limits of owned strings:

- The string that `from_utf8_owned_pending` returns can't outlive `pending`, because a storage name on a nested type such as `&!?VecBuffer[u8]<s>` isn't supported. To return the string, check the buffer with `first_invalid_utf8` and move it into `from_utf8_owned`.
- The seed represents `char` as `u32`, so a program the seed runs formats a `char` as a number.

Known limits of the text-borrow rule (`borrow/text.tin`):

- Replacing one field of a local struct doesn't end the old field's borrow, as with every other borrow. After `o.v = str.from_utf8(other)!`, a write to the bytes `o.v` viewed before is still rejected while `o` is in use. Build a new struct, or keep the view in its own variable.
- A value that holds a `&str` next to an unrelated shared byte slice holds both buffers still. This rejects some valid programs.
- A write through a pointer to a whole struct counts as a write to every field, including one that a `&str` borrows. A pointer to a single field, such as `&!p.n`, does not.
- An indirect call is assumed to read every argument as text when the program turns any bytes into text.
- A view in an array literal inside a loop, as in `io.printlnf("{}", [t])`, counts as used until the loop ends, so a write to its bytes in the next round is rejected. Slices have the same limit (E0419).
- After a write through a `&!str` kept in a struct field, the struct can't be used again. Bind the field to a variable first.

Known limit of return tags: a function that returns `&<owner>str` can't return a piece from an iterator such as `str.lines(s)` (E0433), because a view read back from a struct loses the name of its source. Slices have the same limit. Leave out the tag, or cut the piece from `s` by offset.

Verification of 1A and 1B:

- The seed builds the compiler, and the debug and release LLVM IR reach their fixed points.
- The bootstrap suite passes with both compilers, and the mainline suite passes with the release compiler.
- With the debug compiler, 15 `llm`, `tensor` and `tooling` mainline cases exceeded the runner's 30-second limit on the development machine, so `scripts/selfhost.sh` failed there. They pass with `--timeout-ms 180000`.

The work also fixed a compile-time evaluation bug: `s[lo..]` kept the original start of the slice (`comptime/comptime_subslice_start.tin`).

---

## 8. Eval Plan

Per [Decisions](DECISIONS.md) §2, each stage ships positive, negative, and exact-message `diag_*` evals in `evals/mainline/strings/` (plus positive `evals/bootstrap/` cases when seed paths are added):

- **Positive & Layout:**
  - `char_literals_and_niche.tin`: `'a'`, `'🌍'`, `'\u{1F30D}'`, `match` ranges, `meta.size_of[char]() == 4`, `meta.size_of[?char]() == 4`, `meta.size_of[??char]() == 4`, and struct/array niche propagation (`str_char_niche_aggregate.tin`).
  - `str_optional_empty.tin`: distinguishes `none`, `Some("")`, and `??&str` (`meta.size_of[&str]() == meta.size_of[&Slice[u8]]() == 24`).
  - `str_literals_and_bytes.tin`: `"..."` as `&str`, `b"..."` with `\xHH` as `&Slice[u8]`, `str.as_bytes`, `str.from_utf8`, `==`/`!=`/`<` (including `"é" != "e\u{301}"`), `match` on `&str`.
  - `str_lossy_invalid_sequences.tin`: malformed lead, overlong, truncated, surrogate, and out-of-range sequences in `from_utf8`, `first_invalid_utf8`, and `from_utf8_lossy`.
  - `str_iterators_and_search.tin`: `chars`, `rev_chars`, `char_indices`, `lines` (empty, trailing `\n`, `\r\n`, consecutive `\n\n`, lone `\r`), `split_char`, `split_once`, `trim`, `find`, `rfind`, `replace`, `replace_n`, `join`, `repeat`, empty-pattern termination (`str_empty_pattern_progress.tin`), and yielded-view lifetime outliving its iterator (`str_iterator_yield_outlives_iter.tin`).
  - `str_owned_and_inplace.tin`: `String<heap>` and `String<arena>`, `push`, `push_char`, `pop_char`, `truncate`, `insert_str`, `remove_char`, `reverse_in_place` on `"café"` and `"猫🌍a"`, `Map[&str, usize]`, `Set[&str]`.
  - `str_comptime_publication.tin`: `comptime` string processing, `meta.publish_str`, static relocations in aggregates, and scratch cleanup.
- **Negative & `diag_*`:**
  - Lexer: `diag_lex_empty_char`, `diag_lex_char_too_long`, `diag_lex_unterminated_char`, `diag_lex_char_escape`, `diag_lex_invalid_unicode_escape` (surrogate & `> 0x10FFFF`), `diag_lex_invalid_hex_escape`, `diag_lex_byte_string_non_ascii`.
  - Types & Formatting: `diag_types_str_index` (`s[0]`), `diag_types_cast_to_char` (`@cast(char, x)`), `diag_types_str_vs_bytes`, `str_format_invalid_bytes` (`fmt.format_str` rejecting raw `&Slice[u8]`).
  - Borrow & Text Invalidation:
    - `diag_str_raw_write_live_view` (`buf[0] = 0xff` while `text := str.from_utf8(&buf)!` is live).
    - `diag_str_mut_raw_alias_write` *(Stage 3)* (`buf[0] = 0xff` while `text := str.from_utf8_mut(&!buf)!` is live, then `str.reverse_in_place(text)`).
    - `diag_str_alias_helper_write` (invalidation through a helper or pre-existing `&!Slice[u8]` alias).
    - `diag_str_reverse_live_subview` (`reverse_in_place` while a substring view is live).
    - `diag_str_map_key_mutation` (mutating backing bytes of a `&str` retained in a `Map`).
    - `diag_str_split_delim_escape` (returning a `SplitIter` holding a local delimiter).
    - `diag_str_iterator_source_drop` (using a `CharIter` after its `String` owner is dropped).
    - `diag_borrow_str_escape` (`E0418` returning `&str` from a local `String`).
  - Runtime Traps: `str_boundary_panic` (`"café"[0..4]`, `truncate` mid-char, `remove_char` at `len`).
