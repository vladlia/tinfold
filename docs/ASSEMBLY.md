# Assembly in Tinfold functions

A standard-library function can hold its own machine code for a target, written in that target's assembly syntax. The compiler checks every line against a table of the target's instructions, and LLVM receives the whole block as one inline `asm`. Every other engine runs the function's Tinfold body, which stays beside the assembly as its reference.

It exists for the few loops where LLVM can't produce the code that the processor allows, above all the chains of additions with carry in big-number arithmetic. LLVM splits such a chain, saves the carry flag in a register and spills, and a Montgomery product then takes 1.2 to 1.6 times as long as hand-written assembly ([TLS](TLS.md)).

## 1. Example

```tin
// to += b * digit, and returns the carry digit. `to` is at least as long as `b`.
@internal
fun add_product(to: &!Slice[u64], b: &Slice[u64], digit: u64) -> u64 {
    asm macos-arm64 -> carry {
        mov carry, 0;
        cbz b.len, done;
        next:
        ldr x9, [b], 8;
        ldr x10, [to];
        mul x11, x9, digit;
        umulh x12, x9, digit;
        adds x10, x10, x11;
        adc x12, x12, xzr;
        adds x10, x10, carry;
        adc carry, x12, xzr;
        str x10, [to], 8;
        subs b.len, b.len, 1;
        b.ne next;
        done:
    }
    carry: u64 = 0;
    for i in 0..b.len {
        ...
    }
    return carry;
}
```

## 2. Where blocks may be

- **At the start of a function body,** before any statement. A function has at most one block per target.
- **Only in an `@internal` function,** which only a `std/` module with `enable @internals` may declare (`E0440`, `E0441`). The checks below find mistakes but don't make the code safe: a wrong address or loop bound can write anywhere. The safe function that calls it checks the lengths first.
- **Not in a generic function, a method or a closure.** Each block has one machine signature.

## 3. Syntax

```text
asm <target> [-> <out> | -> (<out>, ...)] {
    <label>:
    <mnemonic> <operand>, <operand>, ...;
}
```

- **The target** is a name from the target table: `macos-arm64` or `linux-x64`.
- **The outputs** are new names for the function's result, and they take its type: one name for a scalar result, a tuple of names for a tuple result in the same order, nothing for `void`. In the example, `carry` is a `u64` because `add_product` returns `u64`. When the block ends, the outputs are the function's return value, and the Tinfold body after it doesn't run.
- **An instruction** is its native mnemonic and operands, in the target's own order, and ends with `;`. GNU's assemblers accept `;` between instructions on both targets. Conditional branches keep their dot: `b.ne`.
- **A label** is a name and `:` on a line of its own.
- **Comments** are Tinfold's `//`.
- **x86-64 uses Intel order,** destination first, as AArch64 does.

### Operands

| Operand | AArch64 | x86-64 | Means |
| --- | --- | --- | --- |
| A scalar parameter | `digit` | `digit` | a register that holds it. The block may change it |
| A slice parameter | `b` | `b` | a register that holds the address of its first element. The block may change it |
| A slice's length | `b.len` | `b.len` | a register that holds the number of elements. The block may change it |
| An output | `carry` | `carry` | a register that holds the result when the block ends |
| A fixed register | `x9`, `xzr` | `r8`, `rax` | that register. The compiler marks every one that is written as clobbered |
| A number | `8` | `8` | an immediate, as wide as the instruction allows |
| An address | `[b]`, `[b, 8]`, `[b], 8`, `[b, 8]!` | `[b]`, `[b + 8]`, `[b + rcx*8]`, `[b + rcx*8 + 8]` | memory at a register plus an offset, with AArch64's update forms |
| A condition | `lo`, `hs`, `eq`, `ne`, ... | (in the mnemonic) | for `csel`, `cset` and `cinc` |
| A label | `next` | `next` | for branches |

Fixed registers exclude the ones the platform and the compiler keep: the stack and frame pointers, the link register and `x18` on AArch64, and `rsp` and `rbp` on x86-64. On `macos-arm64`, the 128-bit vector registers `v0`–`v31` (with `q0`–`q31` and `d0`–`d31` aliases and `.16b`, `.4s`, `.2d`, `.1q` and `.1d` arrangements) are also available for NEON, PMULL and SHA-2 instructions (`ldp`/`stp`/`ldr`/`str`, `mov`, `orr`, `eor`, `eor3`, `pmull`, `pmull2`, `cmeq`, `umaxp`, `fmov`, `rev32`, `rev64`, `ext`, `add`, `sha256h`/`sha256h2`/`sha256su0`/`sha256su1`, `sha512h`/`sha512h2`/`sha512su0`/`sha512su1`), along with `crc32x` for IEEE CRC-32; each written or read vector register is tracked and emitted as `~{vN}` in LLVM's clobber list. On `linux-x64`, 32-bit GP aliases (`eax`–`r15d`, and `:k` views of parameters/outputs) and the vector registers `xmm0`–`xmm15` (with `ymm0`–`ymm15` aliases) are available for 32-bit arithmetic/shifts/rotates, `bswap`, `crc32` (SSE4.2 CRC-32C), `bsf`, `bsr`, `tzcnt`, `lzcnt`, register-only `bts`, BMI2 (`rorx`, `mulx`), ADX (`adcx`, `adox`, tracking carry and overflow flags separately), SSE2/SSSE3/SHA-NI (`movdqu`, `movdqa`, `movq`, `movd`, `palignr`, `pshufb`, `pshufd`, `paddb`, `paddd`, `paddq`, `psubb`, `pslldq`, `psrldq`, `psllq`, `psrlq`, `pslld`, `psrld`, `punpcklbw`, `punpckhbw`, `punpcklqdq`, `punpckhqdq`, `pcmpeqb`, `pcmpgtb`, `pmovmskb`, `pxor`, `por`, `pand`, `pandn`, `pclmulqdq`, `pblendw`, `sha256rnds2`, `sha256msg1`, `sha256msg2`), and AVX/AVX2 (`vmovdqu`, `vmovdqa`, `vmovq`, `vpinsrq`, `vpextrq`, `vmovd`, `vpshufb`, `vpshufd`, `vpaddd`, `vpaddq`, `vpxor`, `vpor`, `vpand`, `vpandn`, `vpcmpeqb`, `vpcmpgtb`, `vpbroadcastb`, `vpmovmskb`, `vpsrld`, `vpslld`, `vpsrlq`, `vpsllq`, `vpalignr`, `vpermq`, `vperm2i128`, `vinserti128`, `vextracti128`, `vbroadcasti128`, `vpblendd`, `vshufps`, `vzeroupper`), with `dword ptr`, `xmmword ptr`, and `ymmword ptr` memory prefixes; SSE2 packed logical shifts accept `0`–`255` while AVX2 `vpslld`/`vpsrld` accept `0`–`31` and `vpsllq`/`vpsrlq` accept `0`–`63`. VEX-encoded writes initialize the upper 128 bits of `ymmN` while legacy SSE writes leave them unwritten for read-before-write checking across branches; clobbers emit `~{xmmN}` (or `~{ymmN}` when a `ymm` alias is named, and `vzeroupper` initializes the upper 128 bits of and clobbers all 16 `ymm` registers). `bsf` and `bsr` define `ZF` and leave `CF` and `OF` undefined, while `tzcnt` and `lzcnt` define `CF` and `ZF` and leave `OF` undefined. Because `bsf` and `bsr` leave their destination undefined when the source is zero, callers must guard against zero input (or overwrite the destination when `ZF` is set). Parameters and outputs are only 64-bit integers (`u64`, `i64`, `usize`) and slices of `u8`, `i16`, `u16`, `u32` or `u64`.

## 4. What the compiler checks

The instruction table (`compiler/src/tables/assembly.tin`) gives each instruction its operands, whether it sets, reads, keeps or clobbers the flags, which registers it uses without naming them (`mul` on x86-64 reads `rax` and writes `rax` and `rdx`), and whether it reads or writes memory or branches. With it the compiler refuses:

- an instruction that the target doesn't have or that isn't in the table, such as calls, returns and system calls;
- the wrong number or kind of operands, or a number the instruction can't encode: out of its range, or not a multiple of its step (AArch64 `ldr` offsets are multiples of 8 up to 32760). Numbers are signed 64-bit values;
- a name that isn't a parameter, an output, a fixed register or a label, and `.len` after a parameter that isn't a slice;
- an output or label whose name is already taken by a parameter, an output, a register, a condition or another label;
- `xzr` where it would be written, in an address, or as the first source of an AArch64 `add`, `sub`, `cmp` or `cmn`, where register 31 means the stack pointer;
- an address whose base or index isn't a register, or whose form the instruction doesn't have: AArch64 takes `[b]`, `[b, 8]` and `[b, 8]!` before the access and `[b], 8` after it, and x86-64 takes one index with a scale of 1, 2, 4 or 8 and one number;
- an output that isn't written on every way through the block;
- reading an output or a fixed register before the block writes it (`xzr` is always readable, and x86-64 `xor r, r` defines `r` without reading it). The check follows branches: at a label, only what every way in has written counts, and a branch back to an earlier label must have written all that the label counted on;
- an access that changes its address register and loads into it or stores from it (`ldr b, [b], 8`, `str b, [b], 8`), and `ldp` into one register twice;
- reading a flag that no earlier instruction set, or that an instruction in between clobbered. The carry is followed apart from the others, so x86-64's `inc` and `dec` keep the carry unknown but set the zero flag. After a label the flags count as unset;
- a label that is defined twice or never, and a branch to a label in another block;
- more registers than the target can give: parameters, outputs and fixed registers together;
- an output list that doesn't match the result type, a parameter type other than those above, and a block outside an `@internal` function, in a method or generic function, or after a statement.

## 5. What the engines do

| Engine | Runs |
| --- | --- |
| Native code for a target with a block | the block |
| Native code for another target | the Tinfold body |
| Interpreter, compile-time evaluation | the Tinfold body |
| Proofs, borrow and ownership checks | the Tinfold body, and the signature for callers |

The emitter writes the function's whole body as one `call ... asm` with:

- **one tied operand for each parameter register** (`=r` with the matching input) when the block writes any parameter register (including a slice's `.len` or a writeback address base), or read-only `"r"` inputs when no parameter is written;
- **an early-clobber output for each output** (`=&r`), so an output never shares a register with an input;
- **clobbers** for every fixed register that is written, for the flags, and `memory` if the block reads or writes memory;
- **`sideeffect`** if the block writes memory, so that LLVM keeps a call whose result is unused. A block that only reads memory has the `memory` clobber, which keeps it in order with stores, but LLVM may drop it when its results are unused;
- **unique labels:** each label gets `${:uid}`, so inlined copies don't collide.

AArch64 uses LLVM's default dialect, and x86-64 uses `inteldialect`. The target row holds which.

## 6. The rule on identical IR

Before this, the emitted IR named no target, and every host produced byte-identical IR. Now:

> The IR depends only on the source and `--target`, never on the host. An `asm` block is the only thing whose IR differs between targets, and only `std/` may contain one. `compiler/src` has none, so the compiler's own IR is still byte-identical on both hosts, and the self-hosting fixed point is unchanged.

A program built for `linux-x64` on macOS gets the same IR as one built on Linux, because the block is chosen by `--target`. The code-generation cache already keys on the target's name.

## 7. Tests

- **Each block is compared with its Tinfold body** in `evals/mainline/platform/<target>/` on random and edge-case values. The same cases run in the interpreter, which runs the body.
- **Each check in section 4** has a negative eval with the exact message (`diag_*`), on every platform, because checking doesn't depend on the build's target.
- **Speed:** RSA's Montgomery product in assembly, measured against `ring` ([TLS](TLS.md)).

## 8. Not yet

- Flags across a label. A loop that keeps the carry from one pass to the next, through `dec` and `jnz` on x86-64, needs the flags followed along each branch, as writes are.
- Parameters of other widths.
- A block for a target that isn't in the target table.
