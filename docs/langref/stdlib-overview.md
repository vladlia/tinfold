<a id="stdlib-overview"></a>
# Standard Library Overview

Standard library modules live under `lib/std/` and are imported with `import name "std/name"`.

<a id="collections-and-algorithms"></a>
## Collections and Algorithms

| Module | Key types & functions | Source |
| --- | --- | --- |
| `std/vec` | `VecBuffer[T]<s>`, `new`, `with_cap`, `alloc`, `push`, `pop`, `push_pending`, `extend`, `clear`, `drop_with` | [`lib/std/vec.tin`](../../lib/std/vec.tin#sym:push) |
| `std/slice` | `from`, `swap` | [`lib/std/slice.tin`](../../lib/std/slice.tin) |
| `std/chunked` | Stable-address `ChunkedBuffer[T]<s>` | [`lib/std/chunked.tin`](../../lib/std/chunked.tin) |
| `std/map` | Flat SwissTable `Map[K: Copy + Hash + Eq, V]<s>`, `insert`, `insert_pending`, `get`, `get_ref`, `get_mut`, `remove` | [`lib/std/map.tin`](../../lib/std/map.tin#sym:insert) |
| `std/set` | Flat SwissTable `Set[K: Copy + Hash + Eq]<s>` | [`lib/std/set.tin`](../../lib/std/set.tin) |
| `std/queue` | Ring-buffer deque (`push_back`, `push_front`, `pop_front`, `pop_back`) | [`lib/std/queue.tin`](../../lib/std/queue.tin) |
| `std/col` | Container traits (`Len`, `Push`, `Insert`, `Contains`, `Index`) and `refs`, `fold`, `each`, `count` | [`lib/std/col.tin`](../../lib/std/col.tin#sym:fold) |
| `std/sort` / `std/search` | `sort`, `sort_by`, `stable_sort`, `binary_search`, `lower_bound` | [`lib/std/sort.tin`](../../lib/std/sort.tin) |
| `std/cmp` / `std/hash` | `Eq`, `Ord`, `Hash`, `fnv1a`, `mix`, `Hashed[T]` | [`lib/std/hash.tin`](../../lib/std/hash.tin) |

### Collection Contracts
- **Recovering insertion:** To retain a move-only item on allocation failure or duplicate key, use `*_pending` entry points (`vec.push_pending`, `map.insert_pending`, `queue.push_back_pending`) with a caller-owned `&!?T` slot.
- **Zero-initialized allocation:** `vec.alloc` initializes optionals to `none` and rejects types with no valid zero value (references, functions, non-null handles, enums without a zero variant; `E0547`).
- **Hash map iteration:** `Map` and `Set` visit live entries in arbitrary table order, not insertion order.

<a id="text-io-and-system"></a>
## Text, I/O, Networking, and System

| Module | Purpose | Source |
| --- | --- | --- |
| `std/str` / `std/char` / `std/utf8` | UTF-8 validation, `String<s>`, `char` conversions | [`lib/std/str.tin`](../../lib/std/str.tin) |
| `std/bytes` / `std/strbuf` / `std/fmt` | Byte helpers, constant-time equality, infallible `StrBuf`, `{}` formatting | [`lib/std/fmt.tin`](../../lib/std/fmt.tin) |
| `std/num` | Checked/wrapping arithmetic, bit ops, float bit casts, integer parsing | [`lib/std/num.tin`](../../lib/std/num.tin) |
| `std/io` / `std/fs` / `std/dir` / `std/file` | Console output, files, directory traversal, temp dirs | [`lib/std/fs.tin`](../../lib/std/fs.tin) |
| `std/env` / `std/process` / `std/time` | CLI args, environment, child processes, clocks & UTC dates | [`lib/std/process.tin`](../../lib/std/process.tin) |
| `std/json` / `std/http` / `std/net` | Streaming JSON, HTTP/1.1 server & client, async event loop | [`lib/std/json.tin`](../../lib/std/json.tin) |
| `std/sha256` / `std/sha512` / `std/random` / `std/mem` | Hashing, OS randomness, `mem.wipe`, allocation hooks | [`lib/std/sha256.tin`](../../lib/std/sha256.tin#sym:hash) |
