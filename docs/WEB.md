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
  - `web.Routes[S]` (`web.routes`, `web.group`, `web.with_on_error`, `web.get`/`post`/`put`/`patch`/`delete`/`head`/`options`)
  - `auth.AuthRoutes[S, Auth]` (`auth.group`, `auth.get`/`post`/...) — composes inside `web.group`, inheriting prefix, guards, and `on_error`.
  - **`HEAD` fallback:** `std:http` automatically dispatches `HEAD` requests to `GET` routes (both immediate and `res_later` deferred replies) and suppresses the wire body after rendering (an explicit wildcard `HEAD` route still takes precedence over an exact `GET` route). No `get_head` helper is needed.
- **Immutable `&web.Req[S]` + value `web.Res`:** Separates read-only request access (`raw`, `state`, `config`) from response writes (`raw: &!http.Response`, `err: &!ErrorMeta`).
- **UTF-8 `&str` / `String<out>` for text, `&Slice[u8]` for binary & pre-encoded buffers:**
  - Zero-copy UTF-8 extractors (`param_raw`, `query_raw`, `header`, `cookie`, `cookie_unique`, `bearer`, `client_ip`) validate UTF-8 once at the HTTP boundary (`400` on invalid UTF-8).
  - Arena-backed decoded text (`param_decoded`, `query_decoded`, `query_req_decoded`, `form_decoded`) returns `String<out>`; `query_decoded_into` and `form_decoded_into` write into caller-owned buffers (avoiding arena retention for secrets). For query/redirect component percent-encoding, use `std:url.encode` (component encoding only; validate redirect targets independently).
  - Typed JSON uses `web.body_scratch` + `web.decode_json[T]` (explicit positive `json.Limits`; `AllocFailed` → `500`, `LimitExceeded`/`NestingTooDeep` → `413`, syntax → `400`) and `web.ok_json[T]` streaming directly into `http.res_body` via `codec.to_json[T]`.
  - Direct HTML, byte-slice, and static helpers: `web.html`/`ok_html`/`html_bytes`/`html_body` (zero intermediate page buffer), `web.raw_json_bytes`, `web.redirect_bytes` (`301`/`302`/`303`/`307`/`308`), `web.set_header_bytes`, `web.serve_file_under` (synchronous I/O over a trusted symlink-free tree; `false` on miss/unsafe path; `PayloadTooLarge` on size cap), and `web.later`.
- **Inline error metadata (`ErrorMeta`):** `web.fail`, `web.fail_code`, `web.fail_retry`, and `web.reject_meta` store UTF-8 `code` (≤32 B), `msg` (≤96 B), and `retry_after_sec` inline (zero heap allocs, no dangling borrows). Private internal-only `cause` (≤160 B, set via `web.fail_internal`, `web.fail_cause`, `web.set_cause`, or `web.reject_internal`, and read explicitly via `web.meta_cause`) is never sent to clients by `default_on_error`; all `WebErr` dispatch sites encode `(err, code, cause)` into `http.res_set_app_note` before `http.res_reset` clears headers, body, and `res_later` for `on_error`. Use `web.with_on_error` to attach browser HTML/redirect error formatters to page subtrees while API routes keep JSON errors (`web.not_found` uses the group's `on_error` but remains router-global).
- **Server lifecycle & event-loop apps:** `web.serve`, `web.serve_bound` (after `http.bind` + `http.local_port`), and `web.serve_with` (for `res_later` / `std:http/client` event-loop apps). Co-located background tasks use lexical `with workers` in `main` with a single `defer { thread.cancel(...); _ := thread.join_in(...); }`.

### 2. Built-In Middleware & Helpers

- **`web:log`:** Canonical wide-event JSON access & error logging over `std:log` + `http.use_finish_boxed` ([LOGGING.md](LOGGING.md)): finish-only `web_log.install` (preserves `std:http`'s `answer_directly` fast path, logs `status`, `duration_us`, `response_body_bytes`, `method`, `req_id`, `web_err`/`code`/`cause`, `http_err`, `panic`/`file`/`line`/`col`, `route`, `client_ip`, and bounded `path`/`query` in anti-DoS priority order; skips fast non-error `/healthz` and `skip_paths`, warns on `slow_ms`) plus separate opt-in `web_log.install_request_id` (`use_before_boxed` + optional `echo_header` guarded by `http.res_can_fit_header`; handlers read `web.req_id(res)`).
- **`web:html`:** `html.escape_into` / `html.escape_bytes_into` (wraps `std:html.escape_text` with `AllocErr` rollback; safe for HTML text nodes and quoted attributes only), `html.script_json_into` (bulk-copy `<` → `\u003c`, U+2028/U+2029 escaping for `<script type="application/json">` with `AllocErr` rollback), `html.is_safe_href`, and startup pre-split `html.Template` (`compile` using unique comment markers such as `<!--SSR:TITLE-->`, `part_count`, `part -> ?&Slice[u8]`, `write_part`).
- **`web:later`:** Stack-bounded (64-header, zero-heap-assembly) fail-closed deferred replies: `later.fail` (clears partial `later_reply` body + `500` + `Cache-Control: no-store` + `X-Content-Type-Options: nosniff`), `later.answer_html`, `later.answer_json`, and `later.answer_redirect` (`301`/`302`/`303`/`307`/`308`). Rejects CR/LF/NUL, framing/hop-by-hop/duplicate headers, and blank overrides via `later.fail`; falls back to `Cache-Control: no-store` when neither `extra` nor `sec.cache_control` sets caching. Return `bool` means **ticket consumed** (never retry after `true`). Inspect `http.later_head` and copy request-derived bytes before calling `later_reply` / `answer_*`.
- **`web:ratelimit`:** Sharded fixed-capacity token bucket (`32 B` buckets, `u64` monotonic ms, `refill_tokens`/`refill_window_ms` for exact sub-1/sec rates, `ratelimit.memory_bytes` startup accounting, expired-only eviction + per-shard overflow bucket, fail-closed on poisoned mutex). Includes `check_pair`/`guard_pair` (per-client + global without holding two locks) and `ratelimit.limit_owner` (`std:http` pre-body per-thread concurrency limit).
- **`web:ip`:** `TrustedProxy` (`None`, `SingleHeader` rejecting duplicates, `RightmostXff`) and `client_ip_key` (IPv4 and `::ffff:a.b.c.d` mapped to `[0, 0, 0xff, 0xff, a, b, c, d]`, native IPv6 `/64` prefix).
- **`web:cors`:** Explicit `CorsConfig` (rejects `"*"` with `allow_credentials`), explicit `OPTIONS` `cors.preflight`, `cors.install_after` (skips preflights, preserves headers on formatted errors), and `cors.append_headers` for `http.answer_with`.
- **`web:headers`:** `SecurityHeaders`, `headers.install_after` (set-if-absent for all 6 headers), `headers.append_defaults`, and bounded `headers.push_defaults_into`.
- **Same-origin CSRF & cookie-only guard:** `web.is_same_origin` / `web.check_same_origin` allow missing `Origin` on `GET`/`HEAD` (rejecting present mismatch or duplicates) and require exact `Origin == expected_origin` on mutations. `web.check_no_authorization(req, meta)` rejects any present `Authorization` header with `403` (`web.group(&r, "/app", |v, m| web.check_no_authorization(v.raw, m))`).

## Key Files

| File | Role |
| --- | --- |
| `libs/web/web.tin` | `Routes[S]`, `routes`, `group`, `with_on_error`, HTTP verbs, `use_first`/`use_owner`/`not_found`, `serve*`, forwarded helpers |
| `libs/web/auth.tin` | `AuthRoutes[S, Auth]`, `auth.group`, `auth.with_on_error`, authenticated HTTP verbs |
| `libs/web/ctx.tin` | `AppConfig`, `Req[S]`, `Res`, request extractors, JSON/form/multipart, CSRF & `check_no_authorization` |
| `libs/web/error.tin` | `WebErr` (incl. `Gone`, `UnsupportedMediaType`, `UpgradeRequired`), `ErrorMeta`, `status_for`, `default_on_error` |
| `libs/web/ip.tin` | `TrustedProxy`, `ProxyConfig`, `client_ip`, `client_ip_key` |
| `libs/web/ratelimit.tin` | Sharded fixed-memory `Limiter`, `check_pair`, `guard`, `memory_bytes`, `limit_owner` |
| `libs/web/cors.tin` | `CorsConfig`, `preflight`, `install_after`, `append_headers` |
| `libs/web/headers.tin` | `SecurityHeaders`, `install_after`, `append_defaults`, `push_defaults_into` |
| `libs/web/log.tin` | Canonical wide-event `install`, opt-in `install_request_id`, defensive `app_note` decoding |
| `libs/web/html.tin` | `escape_into`, `escape_bytes_into`, `script_json_into`, `is_safe_href`, startup pre-split `Template` |
| `libs/web/later.tin` | Stack-bounded fail-closed deferred replies (`fail`, `answer_html`, `answer_json`, `answer_redirect`) |
| `libs/web/blocking.tin`, `blocking_net.tin`, `blocking_state.tin` | Fixed-slot blocking worker pool (`BlockingPool[S]`, `ServeOptions`, `serve`), non-generic network bridge, owned transport state |
| `libs/web/res.tin` | Sync HTML/JSON/redirect/static/header response helpers and `later` |
| `std/http.tin`, `std/http/{types,router,proto,status}.tin` | `res_reset`, `res_has_header`, `*_boxed` hooks, `SeeOther = 303`, `UnsupportedMediaType = 415` |
| `std/json/codec.tin`, `std/json/emit.tin` | `codec.to_json` writing directly to `&!VecBuffer[u8]` (no `StrBuf` shim) |

## Gotchas / Limits

- **Fixed bounds:** `MAX_GUARDS = 4`, `MAX_PREFIX_BYTES = 128`, `MAX_CODE_BYTES = 32`, `MAX_MSG_BYTES = 96`, `MAX_CAUSE_BYTES = 160`, `ratelimit.MAX_BURST = 4_000_000`, `ratelimit.MAX_WINDOW_MS = 2_592_000_000` (30 days), `later.MAX_HEADERS = 64`.
- **Deferred replies (`http.answer_with`):** `std:http` does not run `http.use_after` on `answer_with`; use `web:later` (`answer_html`/`answer_json`/`answer_redirect`/`fail`) or call `headers.append_defaults` + `cors.append_headers`. Use per-call client timeouts when enforcing SSR deadlines on quiet event loops.
- **Sync vs deferred `Cache-Control`:** `web:later` falls back to `Cache-Control: no-store` when neither `extra` nor `sec.cache_control` sets caching; synchronous `web.html*` relies on `headers.install_after` or explicit `web.no_store(res)` (`http.res_reset` still clears partial `web.html_body` output on `WebErr`).
- **`http.limit_owner` is per network thread:** With `workers = N`, one owner may hold up to `N * most` in-flight requests server-wide.
- **`ProxyConfig` trust boundary:** `SingleHeader` and `RightmostXff` require a trusted reverse proxy (since `http.Request` does not carry peer socket IP).
- **`web:blocking`:** Fixed-slot (`K = max_outstanding`) bounded blocking worker pool bridging `std:http` event-loop ingress (`std:net/loop` portable `Notifier` + recovery timer) to straight-line blocking OS workers ([BLOCKING-WEB-WORKERS.md](BLOCKING-WEB-WORKERS.md)). Reuses the exact `web.Req[S]` / `web.Res` handler signatures (plus `web.is_cancelled(req)`), runs `AuthRoutes.extract` on the worker, enforces `max_queued_bytes`, `max_reply_bytes`, `max_reply_header_bytes`, retained-capacity compaction, `std:worker.run` panic isolation, and single-event `std:log` terminal logging. See [`examples/web/blocking_workers.tin`](../examples/web/blocking_workers.tin).

## Related Docs

- [HTTP/1.1 (`std:http`)](HTTP.md)
- [Structured logging (`std:log` & `web:log`)](LOGGING.md)
- [JSON, bytes, and SHA-2](JSON.md)
- [Strings and characters](STRINGS.md)
- [Unified multi-threading](MULTITHREADING.md)
- [Coding guidelines](CODING-GUIDELINES.md)
- [Design decisions](DECISIONS.md)
