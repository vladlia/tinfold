# Proofs that a check can't fail

A release build leaves out a check when it finds a proof that the check can't fail. `--prove-checks=off` keeps them all ([options](COMPILER.md)). This document has the rules that a proof may use. `mir/prove/rules.tin` applies them to search for a proof and `mir/prove/meaning.tin` to check it. The search for arithmetic bounds in `search.tin` and the checker in `check_arithmetic.tin` are independent.

## What is proved

A **bound** says `a + c <= b`, where `c` is a constant and `a` and `b` are each one of:

- a word of the frame, which is 8 aligned bytes
- a word of the frame shifted right by a constant `k` in `1..=6`
- a word behind a pointer that is in the frame
- zero, or the largest `usize`

Bounds are over whole numbers of any size, so a bound itself can't wrap.

| Check | Bound to prove |
| --- | --- |
| `s[i]`: read, write or address | `i + 1 <= s.len` |
| `s[i..j]` | `i <= j` and `j <= s.len` |
| `a - b` | `b <= a` |
| `a + k`, `k` constant | `a + k <= largest` |
| `a + b` with variable operands, `a * b` | `a <= 2^32 - 1` and `b <= 2^32 - 1` suffice on a 64-bit target |
| `a / b`, `a % b` | `1 <= b` |
| cast of a `usize` to a narrower unsigned type | `a <= largest of that type` |

Arithmetic and casts are proved for `usize` only. Signed, narrow and floating-point numbers keep their checks.

## How a proof works

A proof goes back from the check, one instruction at a time. It rewrites the bound to one that must hold before the instruction. It ends when the bound is true for all numbers, such as `0 <= n`, or when control can't come this way.

Where several ways meet, such as at the top of a loop, the bound becomes a **claim**, which must be proved for every way there. A claim may rely on itself, because each way first goes back over an instruction, so it relies on an earlier moment. Nothing is known at the start of a function, since callers can pass anything.

Up to three **facts** and one **condition** go back along with the bound. A fact is a bound that is known to be true. A condition is a `bool` with a known value.

For a sum or product with a constant upper bound, the search can split a goal into two claims. It gives each operand half the available value for a sum, or half the available bits for a product. The checker reads the proved limits of the two operands and evaluates their sum or product with checked arithmetic. Overflow or a result above the target invalidates the proof. A claim can refer back to its earlier occurrence in a loop. A completed claim with a looser bound does not prevent a second search for a tighter one.

## Rules for each instruction

These hold if the instruction completed. The operands are their values before it, also where it writes one of them. The rows for `Binary` are for `usize` only, and never for arithmetic without overflow checks, which can wrap. "The rest" is all of the frame that it doesn't write.

| Instruction | What a proof may use |
| --- | --- |
| `StoreConst` | An 8-byte result equals the constant, if that is below 2^48. A stored `bool` settles the condition. |
| `Copy` | Each whole word and `bool` of the result equals the one it came from. A copied pointer leads to the same word. |
| `Binary` `Add`, one side constant | The result equals the other side plus the constant. |
| `Binary` `Add` or `Mul` | To show that the result is at most a constant `M`, prove separate claims for both operands immediately before this instruction. If the operands are at most `L` and `R`, require `L + R <= M` or `L * R <= M` respectively. Compare without overflowing. Neither claim inherits facts or conditions from after the instruction. |
| `Binary` `Sub`, right side constant | The result equals the left side minus the constant. |
| `Binary` `Shr`, right side constant `k` in `1..=6` | The result equals the left side shifted right by `k` (on the left of a goal, the looser bound from the row below applies). |
| `Binary` `Shl`, right side constant `k` in `1..=6` | A goal `dst + c <= b` with `b` a frame word and `c <= 2^k` follows from `lhs + 1 <= b >> k` (even if `<<` would wrap, because `lhs + 1 <= b >> k` implies `(lhs + 1) * 2^k <= b < 2^64`). |
| `Binary` `Sub` | It completed, so `b <= a`. The result is at most `a`. |
| `Binary` `Div`, `Shr` | The result is at most the left side. |
| `Binary` `Rem` | The result is below the right side. |
| `Binary` `BitAnd` | The result is at most the left side, or a constant right side. |
| `Cmp` of two `usize` | With the condition known, the comparison or its opposite is a fact. `x != 0` gives `1 <= x`. |
| `Not` | The condition was the opposite. |
| `Cast` to `usize` | From 8 unsigned bytes, the result is equal. From fewer, it is at most the largest value of the type. |
| `SliceLen` | The result equals the length word. |
| `StoreSlice`, `StoreStaticSlice` | The length is the constant. |
| `BufferAsSlice` | The length is the length of the buffer or slice. |
| `SubSlice` | `i <= j` and `j <= s.len`. The new length is at most `j`, and equals `j - i` for a constant `i`. A goal `k <= s.len` with constant `k` follows from `i + k <= j`. |
| `SliceIndex`, `SliceElemAddr` | `i + 1 <= s.len`. |
| `SliceStore` | `i + 1 <= s.len`. It also writes memory, as in the row for `StorePtr`. |
| `WrapSome`, `UnwrapSome` | Each whole word of the payload equals the one it came from. |
| `LoadPtr` | Each whole word equals the word behind the pointer. |
| `AddrOf`, `PtrOffset` | The word behind the result is that word of the place, or behind the old pointer. |
| `CheckedBinary`, `IsSome`, `StoreNone`, `FunAddr`, `StoreFloat`, `StoreRodata`, `StoreStaticPtr` | The rest is unchanged. |
| `BorrowEnd`, `BorrowMove`, `BorrowReturn`, `CheckEmpty` | Nothing changes. |
| `Jump`, `BranchFalse` | Nothing changes. A branch gives its condition. |
| `Call` of a function that never writes memory | The rest is unchanged. |
| Any other instruction, such as `StorePtr`, `Call`, `HeapPush`, `MutexUnlock` or `ThreadJoin` | The rest is unchanged, except places that a pointer may write and, for operations such as `HeapFree`, the operands. Nothing is known about words behind pointers. |
| `PanicEnter`, `PanicLeave`, and the jumps of unwinding | None. A proof can't go back past them. |

A **place that a pointer may write** is a slot whose address is taken for a mutable borrow, or a slot of an array, `Atomic` or `Mutex`. A shared borrow can't change anything else.

An instruction **writes memory** unless the table says otherwise. Those that don't are the rows from `StoreConst` to `BranchFalse`, except `SliceStore`, and the ones that end a function: `Return`, `Panic` and `UnwindCheck`. `StorePtr` and `SliceStore` write memory, and so does every instruction that isn't named here.

A function writes memory if one of its instructions does. A call writes memory if the function that it calls does, and a call through a function value always may.

### Why other threads don't matter

Another thread can change a word only through an `Atomic`, a `Mutex` or a mutable borrow that it was given. The first two have their own instructions, about whose results nothing is known. The borrow checker keeps the owner from using a place while another thread has it. To get it back, the owner joins the thread, which counts as a write.

### Why recovery doesn't matter

Work that panicked may have stopped anywhere. Control then goes on at `PanicLeave` in the function that recovers, and no proof goes back over that instruction.

## What tests the rules

| Eval in `evals/mainline/proofs` | What it shows |
| --- | --- |
| `one_instruction` | Runs one instruction in the interpreter on random values, and compares both sets of rules with the result. It covers every row that says something about a result, and calls and writes through pointers. For each of those, both sets must use what the instruction does, and not only find that the rest is unchanged. A larger `TRIALS` in `support/proof_trials.tin` searches longer. |
| `forged` | The checker refuses wrong proofs: for programs where the check can fail, for altered proofs and for altered tables. |
| `kept`, `kept_shared` | Whole programs where every check fails: loops, calls, other references, closures, threads, `Atomic`, `Mutex` and recovered panics. |
| `wrapping` | The same with `--no-overflow-checks`, where sums wrap. |
| `range_chain` | Slice length guards and nested loop indices bound a sequence of sums and a product, including a value selected at a branch. |
| `diag_range_product`, `diag_range_sum` | A single bounded operand or a bound invalidated by reassignment must still report the overflow. |
| `needless` | How many checks are proved, so that a lost rule shows. |
| `needless_release`, `default_use` | A release build leaves out proved checks, and `--prove-checks` overrides that. |

`scripts/random-proofs.py` compares random programs with and without proofs. `scripts/compiler-evals.sh --audit-proofs` runs a suite with the proved checks kept, and a failure of one ends the program.

To add a rule, write it here first. Then add it to both the search and the checker, from its lowering in `llvm/`, and to `support/proof_trials.tin`.

## Record constraints at construction

The front end checks a pair of `usize` fields, two packed fields of the same
unsigned type, or the lengths of two shared slices. Packed fields must fit
their declared widths before storage, so extraction preserves both values.
Raw words cannot be cast into constrained pairs.
The relation is `<=` or `==`. A literal pair can be compared directly. Two reads
of the same local agree. A matching true branch proves the relation for the
same two locals before intervening code or a change of bindings. Check the
projections as well as the operator. Only side-effect-free local reads can
use that evidence. A constrained pair is replaced as a unit. Copies preserve
the relation. The all-zero default satisfies both relations when each field
has a valid zero default. No MIR instruction changes meaning.

Two shared prefixes `a[..n]` and `b[..n]` of ordinary local storage have
the same length if both succeed. The targets and bound must be direct
locals with no intervening effects. The original slicing checks remain.
For two equal-length fields of a local by-value record, an indexed read
can use the first length with the second pointer before evaluating the
index. The ordinary MIR prover still has to prove the index in range.

For `proven` on two fields of the same local record, check field visibility
and projection types first. A field agrees with itself. For distinct fields
a declared equality implies equality and either ordering. A declared
ordering implies only that ordering. Other queries yield false. This
decision does not depend on the optional MIR optimization pass.

### Bounded slice clauses

Normalize an element binder to the current index over the entire shared slice.
A half-open range starting at one may also project the preceding element.
Require a matching explicit range loop for each clause immediately before
the local literal or return, in declaration order. Match the slice locals
after substituting field initializers and renaming the index. Each loop
contains just the negated comparison returning from the function. Thus every
iteration reaching the next iteration satisfied the comparison. There is no
intervening write, early loop exit, or implicit traversal. Empty ranges pass.
This construction rule gives no MIR instruction permission to skip a check.

A single loop may discharge consecutive clauses in order. Require one
returning guard per clause and no other statements. On a zero-based loop
the exact prefix `i > 0 &&` restricts that guard to the domain starting
at one. No other filter, break, continue or mutation proves coverage.

### Using constraints at the operation

Lowering can discharge an unsigned subtraction's order requirement from
the declared order of two fields of the same local. For a slice the two
obligations are independent. An ordered pair proves only `lo <= hi`.
An element constraint can prove `hi <= owner.text.len` only for the
declared text field of the same owner. Both together prove the slice.
For an immediately preceding binding `s := owner.spans[i]`, the element
read must have succeeded, both uses must resolve to that binding and
the slice must itself be the next initializer or return. Only direct local
projections qualify. No call, reassignment, shadowing or computed endpoint
can intervene. A one-based clause cannot justify the first element.

The typed front end records these facts on the individual operation.
The search and checker still have to prove each remaining goal. The
removal pass enables omission only after all proof searches. A partial
proof leaves the other trap and its cleanup intact. Audit keeps the
checks and flags fully proved operations. Off keeps all checks.

### Sorted slice abbreviations

`where sorted(xs);` is exactly `where for i in 1..xs.len { xs[i - 1] <= xs[i]; }`.
`where sorted(xs, .key);` projects the named field from both elements.
Normalize both spellings to the same domain and operands before validation
or comparison with evidence. Duplicates satisfy the relation. Do not infer
non-overlap, strict increase, or coverage from sortedness.

### Function result bounds

A present `usize` returned from a half-open range over an unchanged
shared slice parameter is smaller than its length. Returning that length
itself proves only the inclusive bound. Check every return in the function,
including nested branches. Reject owner rebinding and any return without evidence. A missing optional result has no payload.

At a use, match the resolved direct MIR call and the argument's exact
frame offset. For a strict optional bound require the successful unwrap
of that call in a conditional or a propagating local initializer.
For a prefix slice require the call to produce its end directly. A bound
for a sentinel equal to the length never proves an indexed read. Ignore
indirect calls and any case where storage can have changed.

### Parameter and field bounds

A signature can bound a parameter on entry and its result on exit.
Resolve the owner by parameter position and the sequence by its entire
field path. A function value cannot erase an entry obligation. Require a
proof at each direct call. A half-open loop supplies its induction
variable while its limit and the variable are stable. An unchanged
parameter can forward its bound. An immediate comparison on the same
path supplies fresh evidence even after mutation. Never transfer a fact
between sibling fields, shadowed variables or different owners.

A mutable owner can shrink through another call. Use a fresh comparison
against its current length when the old proof cannot be preserved.
A successful return of a present optional payload must establish the
postcondition. An absent result supplies no fact. Reject deferred changes
that might invalidate a proof between evaluation and exit. Only reuse a
strict bound for an indexed read of the actual sequence.


The checker records the declared path, strictness, binding and owner
declaration positions, and instruction boundary of the most recent
successful optional unwrap. The argument slot must match the resolved
call. A mutable result is usable at that boundary. Later uses require
stable bindings and a shared path. The checker keeps no runtime proof
objects. For a mutable loop or incoming index, a restricted body can
preserve a bound by storing an element or writing a disjoint field.
Check the entire loop, including paths that reach the next iteration.
A range proof uses the active loop and a local owner in scope before
the induction variable was bound. A local introduced in the body cannot
supply the same evidence, even if it has the same name. Require a fresh
comparison after an append. On an empty slice, `len - 1` can wrap when
overflow checks are disabled.

The guarded argument cases in [argument paths](../evals/mainline/constraints/argument_paths.tin)
exercise forwarding through a loop, a conditional and a propagating call.
[Field mutation](../evals/mainline/constraints/field_mutation.tin) keeps a
bound across a counter update and establishes a fresh one after replacement.
[Field replacement](../evals/mainline/constraints/field_replaced.tin) and
[buffer shrinkage](../evals/mainline/constraints/mutable_stale.tin) must
still trap when an old index becomes invalid.
