<a id="tags-and-intrinsics"></a>
# Declaration Tags and Intrinsics

<a id="declaration-tags"></a>
## Declaration Tags

Tags immediately precede `pub fun`, `fun`, `pub type`, or `type`:

| Tag | Applies to | Effect |
| --- | --- | --- |
| `@inline` | Functions | Instructs the native backend to inline calls (DWARF 4 preserves inlined frames in panic traces). |
| `@cold` | Functions | Marks slow paths `cold noinline` to keep hot loops compact. |
| `@c_layout` | Structs | Disables descending-alignment field packing; keeps exact C ABI declaration order (`E0208` elsewhere). |
| `@internal` | Functions (`std/` only) | Permits calling restricted `@` intrinsics in a file declaring `enable @internals` (`E0440`, `E0441`). |

<a id="intrinsics"></a>
## User-Facing vs. `@internal` Intrinsics

All intrinsics and their signatures are rows in [`compiler/src/tables.tin`](../../compiler/src/tables.tin#sym:builtin_rows).

- **Available everywhere:** `@cast(T, expr)`, `@panic(msg)`, `@enum_tag(e)`, `@has_feature("name")`, and compile-time reflection forms (`@fields`, `@variants`, `@field`, `@field_mut`, `@variant`).
- **Restricted to `@internal` in `lib/std/` (`E0442`):** Platform and runtime primitives (`@sys_*`, `@mem_*`, `@meta_*`, `@panic_*`, `@buf_*`, `@checked_*`, `@wrapping_*`, `@atomic_*`, `@thread_*`, `@chan_*`, `@mutex_*`, `@simd_*`). User code calls the safe standard library wrappers instead.
