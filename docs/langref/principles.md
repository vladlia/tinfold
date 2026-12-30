<a id="principles"></a>
# Principles of Tinfold

Tinfold is a statically typed, compiled systems programming language designed for predictable performance, explicit memory lifetimes, and readable source code.

- **Explicit allocation scopes.** Memory comes from a visible scope (`with arena`, `with heap`, or the caller's `<out>`). Allocation failure is a normal error (`AllocErr`), never a hidden abort.
- **Checked safety by default.** Integer overflow, division by zero, slice bounds, and UTF-8 boundaries are checked in both debug and release builds unless explicitly opted out.
- **Linear ownership without hidden copies.** Move-only owners are consumed or dropped deterministically in reverse order. Shared borrows are cheap and checked against invalidation.
- **No hidden control flow.** Free-function calls (`mod.fn(&x)`, `Type.op(&x)`) replace method-lookup magic and operator overloading. Error propagation (`?`) and fallbacks (`or`) are always visible at the call site.
- **One language for runtime and compile time.** Ordinary functions run at `comptime` without a second function color.
- **Self-hosted simplicity.** The Tinfold compiler compiles itself to a byte-identical LLVM IR fixed point on `macos-arm64` and `linux-x64`.

See [Project decisions](../DECISIONS.md) for the standing engineering contracts behind the language and toolchain.
