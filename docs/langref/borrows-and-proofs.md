<a id="borrows-and-proofs"></a>
# Borrows, Invalidation, and Storage Proofs

<a id="loan-tags"></a>
## Prefix Loan Tags (`&<owner>T`)

When a function returns a borrow derived from an input, a prefix tag immediately after `&` names the loan lifetime (`&<owner>T`, `&!<out>T`). Returning a borrow of a local frame slot is rejected (`E0418`):

```tin compile_error=E0418 name=borrow_escape_error
fun dangling() -> &Slice[u8] {
    arr: [
        u8;
        2
    ] = [1, 2];
    return arr[..];
}

fun main() {
    _s := dangling();
}
```

<a id="borrow-invalidation"></a>
## Borrow Invalidation

Within one thread, shared (`&T`) and mutable (`&!T`) borrows may coexist until an operation can move, reallocate, or destroy the borrowed storage. Using a borrow into a `VecBuffer`, `Map`, or `String` across a mutating operation like `vec.push` or `vec.clear` is rejected (`E0419`):

```tin compile_error=E0419 name=borrow_invalidation_error
import vec "std:vec"

fun main() {
    v := vec.new[usize]();
    vec.push[usize](&!v, 1)!;
    first := &v[0];
    vec.push[usize](&!v, 2)!;
    _x := *first;
}
```

<a id="text-borrows"></a>
## Text Borrows

Text borrows are stricter than raw byte borrows: while a `&str` is live, any write to its underlying bytes is rejected so valid UTF-8 can never be corrupted mid-borrow. See [Text borrows](../MEMORY.md#text-borrows).

<a id="storage-proofs"></a>
## Compiler Proofs (`--prove-checks`)

The compiler's proof pass over MIR eliminates redundant bounds and runtime checks when proven safe; `--prove-checks=audit` keeps proved checks and aborts with a compiler-bug diagnostic if any proved check ever fails. See [Proofs that a check can't fail](../PROOFS.md).
