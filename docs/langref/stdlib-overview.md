<a id="stdlib-overview"></a>
# Standard Library Overview

Standard library modules live under `std/` and are imported with `import name "std:name"`.

<a id="collections-and-algorithms"></a>
## Collections and Algorithms

| Module | Key types & functions | Source |
| --- | --- | --- |
| `std:iter` | Preloaded `Iter`, `Iterable`, `RefIterable`, `refs`, and `Slice[T]` / `VecBuffer[T]` impls | [`std/iter.tin`](../../std/iter.tin) |
| `std:vec` | `VecBuffer[T]<s>`, `new`, `with_cap`, `alloc`, `push`, `pop`, `push_pending`, `extend`, `clear`, `drop_with` | [`std/vec.tin`](../../std/vec.tin#sym:push) |
| `std:slice` | `from`, `swap` | [`std/slice.tin`](../../std/slice.tin) |
| `std:chunked` | Stable-address `ChunkedBuffer[T]<s>` | [`std/chunked.tin`](../../std/chunked.tin) |
| `std:map` | Flat SwissTable `Map[K: Copy + Hash + Eq, V]<s>`, `insert`, `insert_pending`, `get`, `get_ref`, `get_mut`, `remove` | [`std/map.tin`](../../std/map.tin#sym:insert) |
| `std:set` | Flat SwissTable `Set[K: Copy + Hash + Eq]<s>` | [`std/set.tin`](../../std/set.tin) |
| `std:queue` | Ring-buffer deque (`push_back`, `push_front`, `pop_front`, `pop_back`, `Iterable`, `RefIterable`) | [`std/queue.tin`](../../std/queue.tin) |
| `std:ringbuf` | Fixed-capacity stack `RingBuf[T, const CAP: usize]` (`push`, `pop`, `Iterable`, `RefIterable`) | [`std/ringbuf.tin`](../../std/ringbuf.tin) |
| `std:col` | Container traits (`Len`, `Push`, `Insert`, `Contains`, `Index`) and `refs`, `fold`, `each`, `count`, `to_vec` | [`std/col.tin`](../../std/col.tin#sym:fold) |
| `std:sort` / `std:search` | `sort`, `sort_by`, `stable_sort`, `binary_search`, `lower_bound` | [`std/sort.tin`](../../std/sort.tin) |
| `std:cmp` / `std:hash` | `Eq`, `Ord`, `Hash`, `fnv1a`, `mix`, `Hashed[T]` | [`std/hash.tin`](../../std/hash.tin) |

### Collection Contracts
- **Recovering insertion:** To retain a move-only item on allocation failure or duplicate key, use `*_pending` entry points (`vec.push_pending`, `map.insert_pending`, `queue.push_back_pending`) with a caller-owned `&!?T` slot.
- **Zero-initialized allocation:** `vec.alloc` initializes optionals to `none` and rejects types with no valid zero value (references, functions, non-null handles, enums without a zero variant; `E0547`).
- **Hash map iteration:** `Map` and `Set` visit live entries in arbitrary table order, not insertion order.

<a id="text-io-and-system"></a>
## Text, I/O, Networking, and System

| Module | Purpose | Source |
| --- | --- | --- |
| `std:str` / `std:char` / `std:utf8` | UTF-8 validation, `String<s>`, `char` conversions | [`std/str.tin`](../../std/str.tin) |
| `std:bytes` / `std:str` / `std:fmt` | Byte helpers, constant-time equality, UTF-8 `String`, `{}` formatting | [`std/fmt.tin`](../../std/fmt.tin) |
| `std:num` | Checked/wrapping arithmetic, bit ops, float bit casts, integer parsing | [`std/num.tin`](../../std/num.tin) |
| `std:io` / `std:fs` / `std:dir` / `std:file` | Console output, files, iterable `DirEntries`/`PathList` traversal, temp dirs | [`std/fs.tin`](../../std/fs.tin) |
| `std:log` | Structured JSON-lines `Logger`, `Field`, `format_line`, `panic_reporter` | [`std/log.tin`](../../std/log.tin) |
| `std:env` / `std:process` / `std:time` | CLI args, environment, child processes, clocks & UTC dates | [`std/process.tin`](../../std/process.tin) |
| `std:json` / `std:http` / `std:net` | Streaming JSON, HTTP/1.1 server & client, async event loop | [`std/json.tin`](../../std/json.tin) |
| `std:sha256` / `std:sha512` / `std:random` / `std:mem` | Hashing, OS randomness, `mem.wipe`, allocation hooks | [`std/sha256.tin`](../../std/sha256.tin#sym:hash) |
