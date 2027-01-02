# Blocking Web Workers & Background Services (Idiomatic Tinfold Without `async/await`)

**Status:** proposed design (Stage 0 specification).

## 1. Problem Statement

Large production web backends (e.g. an ~88k LOC Tokio service with ~100+ HTTP routes and 11 background workers) execute linear, multi-step blocking I/O inside request handlers: multiple SQL queries, multi-statement transactions, and outbound HTTP/HTTPS calls, alongside long-lived background workers.

Tinfold intentionally omits `async/await`, futures, and stackful fibers ([NET.md](NET.md#2-what-other-languages-do), [HTTP-CLIENT.md](HTTP-CLIENT.md#with-events), [MULTITHREADING.md](MULTITHREADING.md#1-unified-mental-model)):
- **`async/await`** introduces function coloring, compiler state-machine transformations, self-referential borrows, and heap-allocated frames that conflict with lexical `with arena` lifetimes.
- **Stackful fibers / goroutines** require growable stacks, assembly context switching, and a hidden runtime scheduler.

Today, Tinfold's web stack (`std:http` + `libs/web`) has a real gap for DB-bound and multi-step I/O workloads:
1. **Sync routes run on the network thread.** Blocking inside a `web.get`/`web.post` handler stalls the network thread's event loop and every other client assigned to it ([HTTP.md §5.1](HTTP.md#51-one-client)).
2. **Manual `res_later` + `std:net/loop` state machines do not scale.** `std:http`'s `res_later` / `HttpEvent.Later` + `web:later` works for a single outbound `std:http/client.start` call or child process, but hand-rolling multi-step SQL workflows across `Event.Later` / `Event.Own` / `Event.Gone` is unmaintainable.
3. **Thread-per-connection HTTP servers are a regression.** Dedicating an OS thread to every TCP connection breaks under idle keep-alive fan-out and slowloris clients, discarding `std:http`'s bounded phases (`Idle`/`Head`/`Body`/`Replying`), `use_first` pre-body screening, `use_light`, `limit_owner`, and `Crowded` eviction.
4. **Deferred Phase 2 blockers ([WEB.md](WEB.md#gotchas--limits)).** `libs/web` deferred a blocking worker pool pending a concurrency prototype, non-blocking admission at `Event.Later`, legal cross-thread wakeup lifetimes, and explicit `Phase.Waiting` timeout/shutdown semantics.

## 2. Core Architecture: Event-Loop Ingress + Fixed-Slot Blocking Pool + Structured Background Workers

Tinfold's idiomatic solution splits a web service into **three cleanly separated execution tiers**, all using ordinary synchronous Tinfold functions (`?`, `defer`, `with arena`, `with workers`) with **zero compiler changes** and **zero function coloring**:

```text
                                 ┌── Sync routes (health, static, cache, guards)
                                 │   runs zero-alloc directly on network thread
Clients ──► std:http (N loops) ──┤
            (kqueue / epoll)     │   Blocking routes (SQL txns, blocking HTTP, FFI)
                                 └──► Acquire slot_id from bounded FreeList (K slots)
                                      + chan.send(&job_tx, slot_id) [cap = K, never waits for capacity]
                                          │
                                          ▼
                                 W blocking OS workers (with workers pool)
                                  - checkout JobRequest out of slot mutex before worker.run
                                  - lexical `with arena req` per job + `std:worker.run` isolation
                                  - straight-line SQL + blocking `std:http/client`
                                          │
                                          ▼
                                 Per-loop preallocated ReplyInbox[net_idx] (cap = K usize)
                                 + portable nonblocking-pipe net.Notifier (+ recovery timer)
                                  - wakes owning network thread `net_idx`
                                  - shared `std:http` deferred finalizer streams to slow client
                                  - network thread detaches ActiveJob & retires slot_id to FreeList

Main thread (`with workers bg`) ──► K background OS workers (e.g. 11 workers = ~3–5 MiB stack)
                                     - shares immutable `&AppState` (DB pool, CancelToken, channels)
                                     - straight-line blocking loops + `with arena tick`
                                     - explicit channel close + CancelToken before explicit joins
```

### Why Fixed Outstanding Job Slots (`K` slots) Are the Key Invariant

The central design problem is **ownership of outstanding work**. Rather than passing large structs through channels or maintaining separate unbounded reply queues, `BridgeState` preallocates `K = max_outstanding` reusable `JobSlot`s (`0..K-1`) before spawning either thread group:

```text
FreeList ──► Reserved (net thread) ──► Queued (job_chan) ──► Running (worker)
                                                                  │
FreeList ◄── Retired (net thread / shutdown drain) ◄── ReplyInbox[net_idx]
```

**Global Conservation Invariant:** Every `slot_id` in `0..K-1` exists in **exactly one** location at any instant:

```text
|FreeList| + |Reserved| + |Queued| + |Running| + |CompletedUndelivered| == K
```

This single invariant eliminates four hard problems at once:
1. **Zero compiler changes (`std:chan.try_send` not needed):** `job_chan` is a `Channel[usize]` of capacity `K`. Because a network thread must pop a `slot_id` from `FreeList` before sending, `job_chan` holds at most `K - 1` items at send time. `chan.send(&job_tx, slot_id)` is **mathematically guaranteed never to wait for queue capacity** (even with concurrent network-thread producers). If `FreeList` is empty, the network thread immediately sheds load with `503 Service Unavailable`.
2. **Provably bounded, zero-allocation `ReplyInbox`:** Each network thread `i` has a double-buffered `ReplyInbox[i]` with **two** preallocated `VecBuffer[usize]` of capacity `K` (`pending` and `drain_buf`, e.g. `256 × 8 B = 2 KiB` each). Because at most `K` jobs exist globally, `pending` can never exceed `K` entries, `vec.push` never reallocates or panics under the mutex, and swapping `pending` with the empty preallocated `drain_buf` preserves capacity permanently.
3. **ABA-free cancellation with ordinary `Atomic[bool]`:** Each `JobSlot` owns `cancelled: Atomic[bool]` (supported natively by `std:atomic` today). Both worker-side and network-side ABA are prevented by two strict rules:
   - **Worker-side rule:** `Gone` **never directly retires** an outstanding queued or running slot; it only sets `cancelled = true` and detaches `active_job[conn.slot]`. Retirement happens only after the worker relinquishes ownership (via `ReplyInbox` or shutdown drain).
   - **Network-side detachment rule:** **Before a `slot_id` returns to `FreeList`, every connection-to-job lookup (`active_job[conn.slot]`) referencing that slot MUST be detached** — including when completion handling discovers a timeout and retires the slot before a queued `Gone` event is delivered. `ActiveJob { ticket: http.Ticket, slot_id: usize }` matches on the **complete ticket** (`loop_id`, `conn.slot`, `conn.gen`, `request`), so a stale queued `Gone` can never cancel a reused slot.
4. **100% sendable, borrow-checker-legal transport:** `job_chan` and `ReplyInbox` only transport `usize` slot indices. All request/response data lives in owned, sendable `Mutex[JobData]` inside `BridgeState.slots[slot_id]`, which outlives both the network threads and the blocking workers.

*(Alternative worth benchmarking in Phase 0/3: per-network-loop worker groups nested inside each network thread, trading dynamic work distribution for thread-local ownership and potential `std:ring` reuse; see §6.)*

## 3. Required `std` Primitives

No compiler, MIR, LLVM, or `std:chan` changes are required. Focused additions in `std:net/loop` and `std:http` provide the foundation:

### 3.1 Portable Cross-Thread Loop Wakeup: `std:net/loop` `Notifier`

`std:net/loop` already exposes public `net.pipe()` and `net.adopt()`, but `tf_loop_pipe` (`runtime/tinfold-loop.h:615`) does not set `O_NONBLOCK` on both ends, and raw descriptor management is error-prone across threads.

Add a small, linear, portable pipe-backed `Notifier` to `std:net/loop`:

```tin
pub type NotifySender struct { ... }   // Sendable, linear (Drop closes write_fd), shareable via `&NotifySender`
pub type NotifyReceiver struct { ... } // Linear (Drop closes read_fd if never adopted or if adoption fails)
pub type NotifierEnds struct {
    sender: ?NotifySender;
    receiver: ?NotifyReceiver;
}

pub fun open_notifier() -> NotifierEnds ! LoopErr
pub fun take_notify_sender(ends: &!NotifierEnds) -> ?NotifySender
pub fun take_notify_receiver(ends: &!NotifierEnds) -> ?NotifyReceiver
pub fun adopt_notifier(l: &!Loop, rx: NotifyReceiver) -> Conn ! LoopErr
pub fun notify(tx: &NotifySender) -> bool  // coalesced, non-blocking, EINTR-safe; false on write error
pub fun drain_notifier_bytes(l: &!Loop, conn: Conn, r: Received)
pub fun reset_notifier_pending(tx: &NotifySender)
```

**Exact contract, failure recovery, and lifetime soundness:**
- **Portable pipe first:** Backed by `pipe()` with `FD_CLOEXEC | O_NONBLOCK` set on **both** ends (`SIGPIPE` ignored by `std:net/loop`). No Linux `eventfd` special case unless benchmarks justify it.
- **Explicit ownership:** `NotifySender` owns `write_fd` and is held in `BridgeState` (outliving all network and worker threads). `NotifyReceiver` owns `read_fd`; `adopt_notifier` transfers ownership to `net.Loop` on success and **closes `read_fd` via `Drop`** on adoption failure. If a worker notifies after a network thread exits and closes `read_fd`, `write` returns `EPIPE` (harmless; `write_fd` is closed only when `BridgeState` drops after all workers join).
- **Coalesced, `EINTR`-safe SeqCst wakeup protocol + recovery timer:**
  - Worker: (1) push `slot_id` into `inboxes[net_idx]` under mutex, unlock; (2) call `net.notify(&inboxes[net_idx].tx)`:
    - `if !atomic.swap(&tx.pending, true)` → loop calling nonblocking 1-byte `write` retrying on `EINTR`; `EAGAIN` (pipe already readable) returns `true`; any other error returns `false` (leaving `pending = false`).
  - Network thread drain helper (callable from both `Event.Received` and recovery timer expiry): (1) if woken by `Event.Received`, call `drain_notifier_bytes`; (2) call `reset_notifier_pending(&inboxes[net_idx].tx)` (`atomic.store(&tx.pending, false)`, SeqCst) **before** locking `inboxes[net_idx]`; (3) lock, swap `pending` with preallocated empty `drain_buf`, unlock; (4) process `drain_buf` and clear it.
  - **Failure recovery (prevents slot stranding even on unexpected write failure):** Notifications are a low-latency wakeup optimization over a bounded periodic recovery timer (`recovery_poll_ms > 0`, default `50 ms`, reserving timer capacity or explicitly handling `LoopErr.Full`) armed on each network loop whenever `owned_outstanding > 0` (counting all slots admitted by this loop and not yet retired, including detached/cancelled jobs). On recovery timer expiry, the loop unconditionally runs the drain helper on `inboxes[net_idx]` and re-arms the timer if `owned_outstanding > 0`. Thus even if a pipe write fails unexpectedly with `K = 1`, no slot can ever be permanently stranded.

### 3.2 `std:http` `Phase.Waiting` Lifecycle, Shared Finalizer, Dispatch Identity, and Request Snapshot

Five surgical additions in `std:http` close every `Phase.Waiting` gap:

1. **Add `Status.GatewayTimeout = 504`** to `std/http/proto.tin` and `std/http/status.tin`.
2. **Non-zero default `waiting_ms` & non-extending clamped shutdown cutoff (`std/http/types.tin`, `std/http/conns.tin`):**
   - Add `ServerConfig.waiting_ms: usize` (default `30_000` ms in `http.default_config()`; `0` explicitly opts into unlimited for raw `serve_with` callers) and `ServerConfig.shutdown_ms: usize` (default `5_000` ms, matching existing `STOP_MS`).
   - Record `stop_deadline_ms = stop_ms + limits.shutdown_ms` when `stop()` fires.
   - **Non-extending clamping invariant:** `SIGTERM` **never extends** any existing deadline (neither `Waiting` nor `Replying`/`Closing` stall deadlines) and **never grants a second grace period** when transitioning from `Waiting` → `Replying` → `Closing`:
     - During `stop()` re-arming: `new_due = min(existing_due, normal_due, stop_deadline_ms)` (treating absent `none` deadlines as infinity).
     - On genuine subsequent write progress in `Replying`/`Closing`: normal `stall_ms` refreshes, always clamped to `min(normal_due, stop_deadline_ms)`.
   - Re-arm `Phase.Waiting` clients in `conns.stop()` alongside `Replying` and `Closing` so forced closure is guaranteed to initiate at `stop_deadline_ms` (after which `http.is_done(&h)` completes once async `Closed` events decrement `h.open` to `0`).
3. **One shared deferred-finalization path with structured outcome (`std/http/later.tin`, `std/http/engine.tin`):**
   - Unify success, overload (`503`), timeout (`504`), and shutdown (`503`) through one shared finalizer returning a structured `DeferredOutcome`:
     ```tin
     pub type TerminalReason enum[u8] {
         Completed = 0;
         FramingFallback = 1;
         TimedOut = 2;
         Overloaded = 3;
         ShuttingDown = 4;
         ClientGone = 5;
     }

     pub type DeferredOutcome struct {
         consumed: bool;
         final_status: proto.Status;
         intended_body_bytes: usize;
         reason: TerminalReason;
     }
     ```
   - Finalizer steps:
     1. Validate `http.is_waiting(h, ticket)` **and** refresh `h.now_ms = process.clock_ms()` to verify `due_ms > h.now_ms` (deterministically resolving same-turn `Received`-before-`Expired` races: an overdue ticket finalizes as `TimedOut` (`504`) / `ShuttingDown` (`503`) and discards the late worker reply).
     2. Discard any partial bytes in `h.rests[slot]` before constructing a timeout/error reply.
     3. For timeout/shutdown/abort: emit `HttpEvent.Gone(ticket)` **before** `send_reply` increments `served`, and never emit a second `Gone` on socket send failure.
     4. Honor full HTTP response metadata (`close_requested`, `has_connection`, `HEAD`, `204`/`304`, `max_reply_bytes`, owner accounting, `input.drop_first(later_size)`, and pipelined `h.again` advancement).
   - **Reuse `later_reply` + `answer_with` first (no raw-header bypass):** Move the worker's heap-backed `body` into `http.later_reply` via `mem.replace` and pass validated `&Slice[proto.Header]` (≤64) into the shared finalizer (fixing `close_requested` propagation so `Connection: close` from a blocking handler prevents subsequent keep-alive dispatch).
4. **Stub-verified dispatch identity & conditional `use_after` skip (`std/http/router.tin`, `std/http/types.tin`, `std/http/conns.tin`):**
   - Matching a blocking-registered route before `use_before` is **not** sufficient (a `use_before` hook could call `http.res_later(res, 0)` and return `false`, bypassing the stub and its ingress guards).
   - Instead, blocking dispatch identity is established **only by successful execution of the registered blocking stub after its ingress guards pass**, via an internal dispatch marker (`is_blocking = true` + matched `route_id` on `LaterRequest` produced only by `http.route_blocking_boxed`'s stub, never settable via public `http.res_later`):
     - `router.tin` skips `use_after` **only** when `is_blocking == true` — preserving **100% backward compatibility** for existing manual `res_later` applications whose `use_after` hooks may have side effects.
     - `blocking.serve` validates `later.is_blocking`, `later.route_id == expected_route_id`, and `route_idx < pool.routes.len` (rejecting `route_idx >= pool.routes.len`). A `use_before` short-circuit or sync route calling `web.later(res, any_tag)` always has `is_blocking == false` and can never invoke a blocking handler or bypass ingress guards.
5. **Public ticket-validated query & snapshot (`std/http/later.tin`):**
   - Expose `http.is_waiting(h: &Http, t: Ticket) -> bool` and `http.later_snapshot_size(h: &Http, t: Ticket) -> ?usize` so admission reserves bytes via checked `atomic.compare_swap` **before** copying.
   - Expose `http.snapshot_later(h: &Http, t: Ticket, dst: &!VecBuffer[u8]) -> ?LaterSnapshot` copying `data[0..later_size]` (head + already-decoded body for chunked requests) and returning `LaterSnapshot { head_len, body_offset, body_len, keep_alive, head_only, method, version, req_id, req_id_len }`, with `req_id` preserved on `Client` in `wait_for_answer` before `h.out` is reused.

## 4. `libs/web` Blocking Pool API (`web:blocking`)

### 4.1 Handler Signature & Cooperative Cancellation

Add one field to `web.Req[S]` (`libs/web/ctx.tin`):

```tin
pub type Req[S] struct {
    raw: &http.Request;
    state: &S;
    config: &AppConfig;
    cancel: ?&Atomic[bool]; // `none` on sync routes; `&BridgeState.slots[slot_id].cancelled` on blocking routes
}

pub fun is_cancelled[S](req: &Req[S]) -> bool
```

- Sync and blocking routes share the **exact same handler signatures**:
  - `fun(&web.Req[S], web.Res) -> void ! WebErr`
  - `fun(&web.Req[S], web.Res, &Auth) -> void ! WebErr`
- `AuthRoutes[S, Auth].extract` **always runs on the blocking worker** (supporting DB-backed session auth out of the box), while fast rejection guards (`web:ratelimit`, CSRF, header checks) run on ingress.
- **Advisory cancellation contract:** `web.is_cancelled(req)` is **advisory**, not preemptive. A worker may start between a client's TCP FIN and the network loop observing `Gone`. Handlers should check `is_cancelled` at safe points (before starting work, between read-only queries, or inside pagination loops) — **never** hold open DB row locks across external payment/webhook HTTP calls; use idempotency keys or a transactional outbox for externally visible effects.

### 4.2 Middleware & Exactly-Once Logging Contract

| Stage | Thread | What Runs |
| --- | --- | --- |
| **Ingress** | Network thread | `use_first`, `use_owner` / `limit_owner`, `use_before` (e.g. `web_log.install_request_id`), `Routes[S].guards` (CSRF, rate-limit, header checks). `use_after` is skipped **only** for blocking-registered routes. |
| **Admission** | Network thread | Check `http.later_snapshot_size` (also validates `is_waiting`); pop `slot_id` from `FreeList` (if empty → immediate `503` without touching `retire_slot`); CAS-reserve `max_queued_bytes` (rollback on alloc failure/close); `http.snapshot_later`; record `ActiveJob { ticket, slot_id }`; `chan.send(&job_tx, slot_id)`. |
| **Execution** | Blocking worker | Checkout `JobRequest` out of slot mutex (§5.3); `with arena req(chunk, limit)` + `std:worker.run` wrapping: head reparse + `extract_pattern_params`, `AuthRoutes.extract`, handler, `on_error`, `SecurityHeaders`, `CorsConfig`, optional `X-Request-Id` echo; restore request & publish `JobResponse` under slot mutex; push `slot_id` to `inboxes[net_idx]` + `net.notify`. |
| **Completion** | Network thread | On notifier `Received` or recovery timer: run drain helper on `inboxes[net_idx]`; for each `slot_id`: refresh clock; detach `active_job[conn.slot]` if it references `slot_id`; run shared finalizer which invokes the `web:log` terminal observer **before** `input.drop_first` wipes request data (using `&log.Logger`, `&web_log.Config`, `DeferredOutcome`, and owned `JobDiag`); call `retire_slot`. |

- **Exactly-once logging rules:**
  - Normal completion, framing fallback (`500`), overload (`503`), timeout (`504`), and shutdown (`503`) emit **one** access log inside the shared finalizer before `input.drop_first` using `DeferredOutcome.final_status` and `DeferredOutcome.intended_body_bytes` (matching `std:http`'s finish contract), with `duration_us = clock_us() - start_us`.
  - `ActiveJob` retains minimal network-local logging metadata (`ticket`, `slot_id`, `route_idx`, `method`, `start_us`, `req_id`, `client_ip`) so that if `Gone` arrives while the worker owns `JobRequest` (and `std:http` clears `h.input` on close), `Gone` still emits **one** accurate `ClientGone` access log when detaching `ActiveJob`; when the worker's stale completion later arrives, it is silently retired without emitting a second log.
- **Calling `web.later` inside a blocking handler:** Checked inside `worker.run` right after the handler returns; fails closed with `500` and internal cause `"res_later unsupported in blocking handler"`.

### 4.3 Concrete Owned Transport Records (Sendable Today)

All cross-thread data lives inside `BridgeState.slots[slot_id].data: Mutex[JobData]`, containing **zero borrowed slices**:

```tin
pub type OwnedHeader struct {
    name_off: usize;
    name_len: usize;
    val_off: usize;
    val_len: usize;
}

pub type JobRequest struct {
    raw_bytes: VecBuffer[u8];        // <heap>: head + already-decoded body from `snapshot_later`
    head_len: usize;
    body_offset: usize;
    body_len: usize;
    keep_alive: bool;
    head_only: bool;
    method: proto.Method;
    version: proto.Version;
    req_id: [u8; 64];
    req_id_len: usize;
    client_ip: [u8; 48];
    client_ip_len: usize;
}

pub type JobDiag struct {
    kind: http.FinishKind;
    web_err: ?WebErr;
    code: [u8; 32];
    code_len: usize;
    cause: [u8; 160];
    cause_len: usize;
    panic_code: u64;
    panic_line: usize;
    panic_col: usize;
}

pub type JobResponse struct {
    status: proto.Status;
    headers_arena: VecBuffer[u8];    // <heap>: contiguous header name/value bytes (capped by max_header_bytes)
    headers: VecBuffer[OwnedHeader]; // <heap>: <= 64 entries
    body: VecBuffer[u8];             // <heap>: moved to `later_reply` via `mem.replace`
    close_requested: bool;
    diag: JobDiag;
}
```

### 4.4 Configuration, Network Thread Indexing, and Server Lifecycle

```tin
pub type PoolConfig struct {
    workers: usize;             // Blocking OS threads (default 16; must be > 0)
    max_outstanding: usize;     // Total JobSlots K: queued + running + undelivered (default workers * 4; must be > 0)
    max_queued_bytes: usize;    // Atomic byte budget for in-flight request snapshots (default 32 MiB; must be > 0)
    max_reply_bytes: usize;     // Finalized response body cap (default 1 MiB)
    max_reply_header_bytes: usize; // Aggregate response header byte cap (default 4 KiB, within default 8 KiB write_buf_bytes)
    stack_bytes: usize;         // Worker stack size (default 512 KiB; >= 256 KiB)
    req_arena_bytes: usize;     // Per-job initial arena chunk (default 64 KiB)
    req_arena_limit: usize;     // Per-job hard arena cap (default 4 MiB)
    waiting_ms: usize;          // Finite per-request deadline (default 30_000 ms; must be > 0)
    shutdown_ms: usize;         // Absolute shutdown cutoff (default 5_000 ms)
    recovery_poll_ms: usize;    // Periodic inbox recovery timer while jobs are outstanding (default 50 ms)
    overload_retry_sec: u32;    // Retry-After on 503 load shedding (default 1)
}
```

- **Startup validation:** Reject `workers == 0`, `max_outstanding == 0`, `max_queued_bytes == 0`, `waiting_ms == 0`, `recovery_poll_ms == 0`, `max_reply_header_bytes` exceeding `write_buf_bytes - framing_headroom`, or invalid `stack_bytes` before spawning any threads.
- **Network-thread indexing (`net_idx`):** `blocking.serve` normalizes `net_workers = max(srv.config.workers, 1)` (covering both multi-thread and `threads == 1` direct-accept in `std/net/loop.tin:534`) and ensures `srv.config.own_connections >= 1`. `BridgeState` allocates `net_workers` `ReplyInbox`es, `net_workers` `Mutex[?NotifyReceiver]` slots, and `next_net_idx: Atomic[usize]`. Each network thread claims `net_idx := atomic.add(&bridge.next_net_idx, 1)` and takes its `NotifyReceiver` once via `mem.replace`.
- **Per-network-thread connection lookup:** Each network thread allocates `active_job: VecBuffer[?ActiveJob]` sized to `checked_add(cfg.connections, cfg.own_connections)` (matching `std/http/threads.tin:88` so notifier-at-slot-0 + all clients never overflows).
- **Worker startup & linear shutdown (matching `std/net/loop/server.tin:313-378`):**
  1. `BridgeState` is created **before** `with workers pool`.
  2. Each worker takes a `Copy` argument (`&BridgeState`, `&BlockingPool[S]`, `&S`, `&AppConfig`), so `thread.spawn_in_with_stack` compiles cleanly (`A: DropSafe`). Inside the worker, it calls `rx := chan.receiver(&bridge.job_chan); defer chan.release_receiver(rx);`.
  3. Workers are spawned **recursively** (one stack frame per worker, holding its linear `Worker[usize]`), so partial startup failure closes `job_chan` and joins every previously started worker cleanly.
  4. The leaf frame runs `http.serve_with(...)`:
     - **Phase A (Graceful drain, `stop_ms .. stop_deadline_ms`):** On `SIGINT`/`SIGTERM`, `std:http` stops accepting and clamps all `Waiting`/`Replying`/`Closing` deadlines to `min(existing_due, normal_due, stop_deadline_ms)`. In-flight jobs are **not** cancelled during Phase A so they can finish cleanly and reply.
     - **Phase B (Cutoff, `>= stop_deadline_ms`):** Remaining `Waiting` requests hit `stop_deadline_ms`, trip `slots[slot_id].cancelled = true`, send best-effort `503` (or abort), and network loops initiate forced closure and exit once `h.open == 0`. `http.serve_with` joins all `N` network threads and returns.
  5. **Phase C (Worker drainage):** The leaf frame explicitly calls `chan.close(&bridge.job_chan)` (with an inner `defer chan.close(&bridge.job_chan)` guarding unwind) **before** unwinding the recursive stack frames to `thread.join_in` every worker (consuming all join results even if an earlier worker panicked).
  6. **Cleanup:** After `with workers pool` exits, `chan.free_with` drains any unstarted queued `slot_id`s and `retire_all` drains any undelivered `inboxes`, wiping all secrets before `BridgeState` drops.
  - *Honest limitation:* Process exit in Phase C waits for any worker currently inside a blocking OS/DB/HTTP syscall; applications **must** set finite socket/statement timeouts on DB and HTTP clients (e.g. `std:http/client`'s `connect_ms`/`timeout_ms`).

## 5. Key Invariants & Operational Contracts

### 5.1 Centralized Slot Disposal & Secret Wiping (`retire_slot`)
Every path that owns a `slot_id` — normal delivery, stale completion after `Gone`/timeout, snapshot alloc failure after slot acquisition, channel-closed send rollback, shutdown `free_with` drain, or worker panic — passes through **one** `retire_slot(&bridge, slot_id)` function that:
1. Overwrites `raw_bytes` and `req_id` with `mem.wipe` (matching `std/http/input.tin:192` and `std/http/diag.tin:29`).
2. Releases the job's exact reserved bytes from `bridge.queued_bytes: Atomic[usize]`.
3. Clears/drops `headers_arena`, `headers`, and `body`.
4. Resets `slots[slot_id].cancelled = false`.
5. Pushes `slot_id` back onto `bridge.free_slots`.

*(Requests rejected because `FreeList` is empty never acquired a `slot_id` and never call `retire_slot`; they answer `503` directly on the network thread, where `std:http` wipes the request input buffer on `drop_first`.)*

### 5.2 Mutex Contention & Memory Budget
- **Admission contention:** Admission never waits for queue capacity; it only briefly locks `FreeList` and `job_chan` to move an 8-byte `usize`. Contention is measured in Phase 3 benchmarks (and `FreeList` can be sharded per network thread if profiles warrant it).
- **Complete memory exposure (explicitly budgeted):**
  1. HTTP places: `slots × page_rounded(max_header_bytes) + requests × page_rounded(max_header_bytes + max_body_bytes)`.
  2. Worker stacks: `workers × stack_bytes` (e.g. 64 × 512 KiB = 32 MiB virtual).
  3. Worker arenas: `workers × req_arena_limit` upper cap (reclaimed after every job).
  4. In-flight request snapshots: hard-capped by `max_queued_bytes` (CAS-reserved **before** copying in `snapshot_later`).
  5. Response body & headers:
     - `max_reply_bytes` and `max_reply_header_bytes` are enforced in all controlled response-writing helpers (`res_write`, `res_header`, etc.) **and** before publishing `JobResponse` (oversized replies fail closed to `500` and release their buffer before publication).
     - **Retained-capacity enforcement (fixes over-allocated slow-client retention):** Before publishing `JobResponse`, the worker validates **both** logical `len` and retained backing `cap` of `body` and `headers_arena`. If `len` is within limit but `cap` exceeds the retention cap (e.g., after geometric vector growth or a handler calling `vec.ensure_cap(body, 100 MiB)` and writing 512 KiB), the worker compacts into an exact-sized owned `VecBuffer[u8]` (or fails closed and drops the oversized buffer on OOM) so an oversized allocation never enters `ReplyInbox` or slow-client `h.rests`.
     - **Direct-buffer transient caveat (see §8.2):** Because `http.res_body` / `web.html_body` expose `&!VecBuffer[u8]` directly for zero-copy rendering compatibility, a misbehaving handler calling `vec.ensure_cap` directly can still *transiently* allocate beyond `max_reply_bytes` during execution before publication compacts or rejects it.
  6. Slow-client retained responses (`h.rests`): bounded by `requests × max_reply_bytes` per network thread.

### 5.3 Panic Isolation & Infrastructure Mutex Safety
To prevent a handler panic from poisoning `slots[slot_id].data: Mutex[JobData]`, every worker executes a strict **checkout-run-restore** sequence:
1. Lock `slots[slot_id].data`, move `JobRequest` out into a worker-local variable (`mem.replace`), and **unlock**.
2. Run the entire job inside `with arena req` + `std:worker.run` borrowing the worker-local `JobRequest` (covering head reparse, `extract_pattern_params`, `AuthRoutes.extract`, handler, `on_error`, `SecurityHeaders`/`CorsConfig`/`X-Request-Id` echo, and `JobResponse` assembly).
3. Outside `worker.run`: reacquire `slots[slot_id].data`, restore `JobRequest` (so `retire_slot` always wipes it), store `JobResponse` (or a prebuilt fail-closed `500` on `Panic`), and unlock.
4. Push `slot_id` into `inboxes[net_idx]` (preallocated, infallible) and call `net.notify`.

This guarantees no handler panic can poison any infrastructure mutex or kill a worker thread. If a handler panics while holding a shared application `&Mutex[T]`, that application mutex becomes poisoned (handlers must handle `Poisoned`); double-panic terminates the process per [DECISIONS.md §8](DECISIONS.md#8-panics-and-recovery).

### 5.4 Co-located Background Workers & DB Connection Pools
- **Background workers (e.g. 11 workers):** Run in a sibling lexical `with workers bg { ... }` in `main`, sharing `&AppState` and a `CancelToken` (plus any work channels). Shutdown explicitly closes all work channels **and** trips the `CancelToken` *before* joining workers (using recursive or paired error-safe spawn/join so partial startup failure never abandons a live `Worker[R]`). Each worker runs its iteration inside `with arena tick` and `std:worker.run` panic supervision.
- **DB connection pools & warm outbound HTTP:** A production DB connection pool (checkout timeouts, broken-connection eviction, non-blocking return on panic) is a separate library concern. For warm outbound HTTP/HTTPS inside blocking workers, `std:http/client`'s existing one-shot implementation (`std/http/client.tin:366-399`) can be factored into a reusable blocking `HttpPool` helper in Phase 5.

## 6. Comparison with Alternatives

| Approach | Linear SQL Txns | Slowloris / Keep-Alive Safe | Fits Tinfold Arenas & Borrows | Notes |
| --- | --- | --- | --- | --- |
| **Event-loop + Fixed-Slot `web:blocking` pool (Recommended)** | Yes | Yes (`std:http` edge) | 100% (zero compiler changes) | Dynamic work distribution; proved `K`-slot memory & inbox bounds |
| **Per-network-loop worker groups (Benchmark in Phase 0/3)** | Yes | Yes | Likely (needs `loop_wakeup` borrow prototype) | No global `net_idx` or `Notifier`; uneven utilization across loops |
| Manual `std:net/loop` + `web:later` | No | Yes | Yes | State-machine explosion at 88k LOC |
| Thread-per-connection HTTP | Yes | No | Yes | Discards `std:http` slow-client isolation |
| `async/await` or stackful fibers | Yes | Yes | Breaks lexical arenas / runtime contract | Massive compiler + stdlib rewrite |

## 7. Phased Delivery & Adversarial Verification Plan

Per [DECISIONS.md §13](DECISIONS.md#13-what-every-solution-optimizes-for), ownership soundness is proved first and benchmarks run as soon as plain blocking routes work:

| Phase | Deliverable | Gate |
| --- | --- | --- |
| **0 — Ownership Prototype** | Standalone compiling prototype (`evals/mainline/concurrency/`) with real owned `JobSlot`, `JobRequest`, `JobResponse`, `FreeList`, `Channel[usize]`, `ReplyInbox`, checkout-run-restore panic transfer, and recursive worker startup/shutdown. | Passes native & `--interpret`, including negative ownership/sendability/linearity cases. |
| **1 — `std:http` Waiting Lifecycle** | `Status.GatewayTimeout = 504`, default non-zero `waiting_ms` (`30_000` ms), non-extending `stop_deadline_ms` clamp, shared deferred finalizer returning `DeferredOutcome` (`close_requested` fix), router-verified `is_blocking` + `route_id` dispatch identity (conditional `use_after` skip), `is_waiting`, `later_snapshot_size`, `snapshot_later`, `req_id` preservation. | Exact ticket, timeout, shutdown-cutoff, chunked+pipelined, and framing evals. |
| **2 — `std:net/loop` `Notifier` & Transport** | Portable nonblocking-pipe `Notifier` (`EINTR` retry, `Drop` on failed adopt) + periodic recovery timer + fixed-slot bounded admission/completion transport. | Lost-wakeup stress test, notifier-failure recovery (`K=1`), stalled-consumer inbox bound proof, secret-wiping on all failure paths. |
| **3 — Plain Blocking Routes & Benchmarks** | `web:blocking` (`BlockingPool[S]`, `get`/`post`/..., `web.is_cancelled`, `max_queued_bytes`, `max_reply_header_bytes`, response cap checks). | Benchmark vs. Rust Axum/Tokio (throughput, p99, allocs, RSS, binary size, `--cpu-profile`, `--mem-profile`); compare against per-loop worker prototype if contention appears. |
| **4 — Auth, Errors, Logging Parity** | `blocking.auth_*` (worker-side extraction), `on_error`, `SecurityHeaders`, `CorsConfig`, `X-Request-Id` echo, single-event `web:log` terminal access logging. | Semantic parity evals against synchronous `libs/web` routes. |
| **5 — Warm Worker Resources** | Reusable blocking `std:http/client` keep-alive pool helper + (if decided in §8.1) per-worker mutable state. | Warm HTTPS + DB workload benchmarks vs. Rust/Tokio. |

### Required Adversarial Eval Matrix
- Notifier at slot 0 with all `cfg.connections` client slots occupied (no `active_job` overflow).
- Two network loops with identical `(conn.slot, conn.gen)` routing replies accurately.
- Same-turn `Later` followed by `Gone` (no stale admission, zero leaked slots/bytes).
- Worker completion and `Waiting` deadline expiring in the same loop turn (deterministic outcome).
- Completion discovers timeout, retires slot, and queued `Gone` arrives after slot reuse (new job remains uncancelled).
- Network loop stalled while workers finish jobs (`ReplyInbox` never grows beyond `K`).
- Client disconnect followed by immediate connection-slot reuse (old worker cannot affect new request; stale completion discarded once).
- Last client disconnects while its completed job awaits notification (completion eventually retired).
- Worker spawn failure midway through startup (all prior workers joined, no blocked receiver).
- `workers = 0` or `max_outstanding = 0` (rejected before startup).
- `SIGTERM` 10 ms before an existing `Replying` stall deadline or shorter `waiting_ms` deadline (original deadline preserved; no second grace period after 503).
- Timeout with partial deferred reply bytes already present (zero partial bytes escape).
- Chunked request followed by pipelined `GET` (decoded body intact; next request dispatched cleanly).
- `Connection: close` from blocking handler (no subsequent keep-alive dispatch).
- Manual sync route or `use_before` short-circuit calling `web.later(res, tag)` (including exact valid blocking indices on a matched blocking route) on a `blocking.serve` server (fails closed with 500; cannot invoke blocking handler or bypass ingress guards); `route_idx == routes.len` rejected cleanly.
- Existing manual deferred handler with side-effecting `use_after` (unchanged behavior).
- Handler calling `vec.ensure_cap` on `web.html_body` (retained backing capacity compacted or rejected before publication so slow-client `h.rests` never retains oversized allocations) and oversized response header (aggregate header budget enforced).
- Panic while request is checked out of slot data, or in auth/handler/`on_error`/header assembly (slot mutex remains usable; snapshot wiped; worker survives; 500 emitted; slot retired).
- Snapshot allocation fails after byte reservation (exact byte and slot credit restored).
- `EINTR` during `notify` write and sole completion notification failure with `K = 1` (recovery timer drains and retires slot).
- `FreeList` exhausted and byte-budget full with password-bearing bodies (every rejected request wiped).

## 8. Settled Decisions

- **Default `waiting_ms` in `std:http`:** Non-zero default (`30_000 ms`) in `http.default_config()`; `0` explicitly opts into unlimited for raw `serve_with` callers.
- **Auth extraction placement:** `AuthRoutes[S, Auth].extract` always runs on the blocking worker; fast rejection guards stay on ingress.
- **Existing manual `res_later` middleware compatibility:** Skip `use_after` **only** for blocking-registered routes (preserving existing manual `res_later` behavior).
- **Per-worker mutable state (`WState`):** Keep v1 single-state (`&S` with shared pools — e.g. `Channel`-backed `DbPool` and `HttpPool` — preserving identical sync/blocking handler signatures); defer opt-in `&!WState` (+ panic-reinit hook) to Phase 5.
- **Hard allocation limits vs. direct `res_body`/`html_body` compatibility:** Preserve `&!VecBuffer[u8]` direct rendering in v1, enforcing `max_reply_bytes` and `max_reply_header_bytes` in controlled helpers and at publication with retained-capacity compaction (and documented transient allocation caveat).
