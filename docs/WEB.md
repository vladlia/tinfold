# Web Framework (`libs/web`)

Concise ergonomic web layer over [`std:http`](HTTP.md), [`std:json/codec`](JSON.md), [`std:str`](STRINGS.md), and [`std:thread`](MULTITHREADING.md).

## Purpose

Eliminate per-route boilerplate (`*_ref` capture sprawl, repeated auth/rate-limit checks, manual JSON error formatting, and ad-hoc header/CORS/CSRF handling) while keeping `std:http`'s zero-extra-boxing fast path, explicit memory bounds, and non-blocking event-loop model.

## How It Works

### 1. Request / Response Pipeline

```text
Pre-body hooks (web.use_first, web.use_owner + http.limit_owner)
    ↓
Read-only guards (&web.Req[S], &!web.ErrorMeta)     [up to 4 inline guards]
    ↓
Auth extractor (&web.Req[S], &!web.ErrorMeta)       [web:auth routes only]
    ↓
Handler (&web.Req[S], web.Res[, &Auth])
    ↓
On WebErr: http.res_reset -> on_error(req, res, err, meta)
    ↓
Final headers (cors.install_after, headers.install_after via http.use_after)
    ↓
HTTP serialization
```

- **Shared state without capture sprawl:** `web.routes(&state, &cfg)` binds immutable `&S` and frozen `&AppConfig`. Route handlers, guards, and extractors are non-capturing `fun` pointers boxed once into `std:http.Router`'s single `fun<heap>` slot via `http.route_boxed`.
- **Two route targets (no verb overloading):**
  - `web.Routes[S]` (`web.routes`, `web.group`, `web.get`/`post`/`put`/`patch`/`delete`/`head`/`options`)
  - `auth.AuthRoutes[S, Auth]` (`auth.group`, `auth.get`/`post`/...) — composes inside `web.group`, inheriting prefix and guards.
- **Immutable `&web.Req[S]` + value `web.Res`:** Separates read-only request access (`raw`, `state`, `config`) from response writes (`raw: &!http.Response`, `err: &!ErrorMeta`).
- **UTF-8 `&str` / `String<out>` for text, `&Slice[u8]` for binary:**
  - Zero-copy UTF-8 extractors (`param_raw`, `query_raw`, `header`, `cookie`, `cookie_unique`, `bearer`, `client_ip`) validate UTF-8 once at the HTTP boundary (`400` on invalid UTF-8).
  - Arena-backed decoded text (`param_decoded`, `query_decoded`, `query_req_decoded`, `form_decoded`) returns `String<out>`; `query_decoded_into` and `form_decoded_into` write into caller-owned buffers (avoiding arena retention for secrets).
  - Typed JSON uses `web.body_scratch` + `web.decode_json[T]` (explicit positive `json.Limits`; `AllocFailed` → `500`, `LimitExceeded`/`NestingTooDeep` → `413`, syntax → `400`) and `web.ok_json[T]` streaming directly into `http.res_body` via `codec.to_json[T]`.
- **Inline error metadata (`ErrorMeta`):** `web.fail`, `web.fail_code`, `web.fail_retry`, and `web.reject_meta` store UTF-8 `code` (≤32 B), `msg` (≤96 B), and `retry_after_sec` inline (zero heap allocs, no dangling borrows). `http.res_reset` clears headers, body, and `res_later` before `on_error`.
- **Server lifecycle & event-loop apps:** `web.serve`, `web.serve_bound` (after `http.bind` + `http.local_port`), and `web.serve_with` (for `res_later` / `std:http/client` event-loop apps). Co-located background tasks use lexical `with workers` in `main` with a single `defer { thread.cancel(...); _ := thread.join_in(...); }`.

### 2. Built-In Middleware & Helpers

- **`web:ratelimit`:** Sharded fixed-capacity token bucket (`32 B` buckets, `u64` monotonic ms, `refill_tokens`/`refill_window_ms` for exact sub-1/sec rates, `ratelimit.memory_bytes` startup accounting, expired-only eviction + per-shard overflow bucket, fail-closed on poisoned mutex). Includes `check_pair`/`guard_pair` (per-client + global without holding two locks) and `ratelimit.limit_owner` (`std:http` pre-body per-thread concurrency limit).
- **`web:ip`:** `TrustedProxy` (`None`, `SingleHeader` rejecting duplicates, `RightmostXff`) and `client_ip_key` (leading zero-padded IPv4 + IPv4-mapped IPv6 `::ffff:a.b.c.d`, native IPv6 `/64` prefix).
- **`web:cors`:** Explicit `CorsConfig` (rejects `"*"` with `allow_credentials`), explicit `OPTIONS` `cors.preflight`, `cors.install_after` (skips preflights, preserves headers on formatted errors), and `cors.append_headers` for `http.answer_with`.
- **`web:headers`:** `SecurityHeaders`, `headers.install_after` (uses `http.res_has_header` for set-if-absent `Content-Security-Policy` and `Cache-Control`), and `headers.append_defaults` for `http.answer_with`.
- **Same-origin CSRF:** `web.is_same_origin` / `web.check_same_origin` allow missing `Origin` on `GET`/`HEAD` (rejecting present mismatch) and require exact `Origin == expected_origin` on mutations.

## Key Files

| File | Role |
| --- | --- |
| `libs/web/web.tin` | `Routes[S]`, `routes`, `group`, HTTP verbs, `use_first`/`use_owner`/`not_found`, `serve*`, forwarded helpers |
| `libs/web/auth.tin` | `AuthRoutes[S, Auth]`, `auth.group`, authenticated HTTP verbs |
| `libs/web/ctx.tin` | `AppConfig`, `Req[S]`, `Res`, request extractors, JSON/form/multipart, response writers |
| `libs/web/error.tin` | `WebErr`, `ErrorMeta`, `status_for`, `default_on_error` |
| `libs/web/ip.tin` | `TrustedProxy`, `ProxyConfig`, `client_ip`, `client_ip_key` |
| `libs/web/ratelimit.tin` | Sharded fixed-memory `Limiter`, `check_pair`, `guard`, `memory_bytes`, `limit_owner` |
| `libs/web/cors.tin` | `CorsConfig`, `preflight`, `install_after`, `append_headers` |
| `libs/web/headers.tin` | `SecurityHeaders`, `install_after` (set-if-absent CSP/Cache-Control), `append_defaults` |
| `std/http.tin`, `std/http/types.tin`, `std/http/router.tin` | `res_reset`, `res_has_header`, and `*_boxed` registration hooks |
| `std/json/codec.tin`, `std/json/emit.tin` | `codec.to_json` writing directly to `&!VecBuffer[u8]` (no `StrBuf` shim) |

## Gotchas / Limits

- **Fixed bounds:** `MAX_GUARDS = 4`, `MAX_PREFIX_BYTES = 128`, `MAX_CODE_BYTES = 32`, `MAX_MSG_BYTES = 96`, `ratelimit.MAX_BURST = 4_000_000`.
- **Deferred replies (`http.answer_with`):** `std:http` does not run `http.use_after` on `answer_with`; call `headers.append_defaults` and `cors.append_headers` when building deferred reply headers.
- **`http.limit_owner` is per network thread:** With `workers = N`, one owner may hold up to `N * most` in-flight requests server-wide.
- **`ProxyConfig` trust boundary:** `SingleHeader` and `RightmostXff` require a trusted reverse proxy (since `http.Request` does not carry peer socket IP).
- **Phase 2 (deferred):** A bounded `res_later` blocking worker pool for CPU/FFI workloads is deferred pending a standalone concurrency prototype (admission at `Event.Later`, legal SPSC wakeup lifetimes, and an explicit shutdown timer for `Phase.Waiting`).

## Related Docs

- [HTTP/1.1 (`std:http`)](HTTP.md)
- [JSON, bytes, and SHA-2](JSON.md)
- [Strings and characters](STRINGS.md)
- [Unified multi-threading](MULTITHREADING.md)
- [Coding guidelines](CODING-GUIDELINES.md)
- [Design decisions](DECISIONS.md)
