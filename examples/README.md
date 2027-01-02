# Tinfold Examples

Run any example from the repository root with `tinfold run <path>` (or open the folder in [TinCode](../docs/TINCODE.md) with `tools/tincode/run.sh examples/`).

## Getting Started

- [`hello.tin`](hello.tin) — minimal Hello World (`tinfold run examples/hello.tin`)

## Basics (`basics/`)

- [`basics/dyn_stores.tin`](basics/dyn_stores.tin) — hexagonal dependency injection with `&dyn Trait`, `&!dyn Trait`, `with workers`, and `dyn<heap> Trait`
- [`basics/error_payloads.tin`](basics/error_payloads.tin) — payload `error` types across persistence, domain, and HTTP edge boundaries
- [`basics/ini.tin`](basics/ini.tin) — INI parser reading [`basics/server.ini`](basics/server.ini)
- [`basics/kv_store.tin`](basics/kv_store.tin) — in-memory key-value log with arenas and `std:col` traits
- [`basics/panic_recovery.tin`](basics/panic_recovery.tin) — isolated worker panic recovery
- [`basics/wc.tin`](basics/wc.tin) — word/line/byte counter (`tinfold run examples/basics/wc.tin -- README.md`)
- [`basics/word_freq.tin`](basics/word_freq.tin) — arena-allocated word frequency counter (`tinfold run examples/basics/word_freq.tin -- README.md`)

## Concurrency (`concurrency/`)

- [`concurrency/parallel_sum.tin`](concurrency/parallel_sum.tin) — parallel reduction across worker threads
- [`concurrency/work_queue.tin`](concurrency/work_queue.tin) — bounded worker pool and channels

## HTTP & Networking (`http/`)

- [`http/http_server.tin`](http/http_server.tin) — minimal `std/http` server with structured `std:log` request logging
- [`http/http_stats_server.tin`](http/http_stats_server.tin) — event-loop HTTP server with graceful shutdown and stats
- [`http/file_server.tin`](http/file_server.tin) — static file server with TTL + LRU cache

## Web Framework (`web/`)

- [`web/app.tin`](web/app.tin) — canonical `libs/web` server with SSR HTML, typed JSON, security headers, request IDs, and `web:log`
- [`web/blocking_workers.tin`](web/blocking_workers.tin) — hybrid event-loop + fixed-slot `web:blocking` worker pool with worker-side auth and co-located background workers
- [`web/hexagonal_di.tin`](web/hexagonal_di.tin) — hexagonal `libs/web` dependency injection with concrete `AppState` holding `dyn<heap>` stores

## Optionals & Niche Layout (`optional/`)

- [`optional/battery.tin`](optional/battery.tin) — optional values and pattern matching
- [`optional/parents.tin`](optional/parents.tin) — chaining optional lookups
- [`optional/votes.tin`](optional/votes.tin) — compact niche-encoded `?bool` values

## Relational Dataflow (`flow/`)

- [`flow/order_book.tin`](flow/order_book.tin) — incremental order-book range queries
- [`flow/reachability.tin`](flow/reachability.tin) — recursive graph reachability under bridge removal
- [`flow/sales.tin`](flow/sales.tin) — incremental regional sales aggregation
- [`flow/schema.tin`](flow/schema.tin) — shared schema definitions imported by the flow examples

## SIMD (`simd/`)

- [`simd/dot.tin`](simd/dot.tin) — 4-lane vector dot product with scalar tail
- [`simd/matmul.tin`](simd/matmul.tin) — packed 4×4 matrix multiplication
- [`simd/weights.tin`](simd/weights.tin) — FP4 quantized weight dot product

## Tensors (`tensor/`)

- [`tensor/ops.tin`](tensor/ops.tin) — elementwise operations and reductions
- [`tensor/matmul.tin`](tensor/matmul.tin) — fused matrix multiplication
- [`tensor/automatic.tin`](tensor/automatic.tin) — automatic CPU/GPU shared storage
- [`tensor/batch.tin`](tensor/batch.tin) — dependent batched matrix products
- [`tensor/fusion.tin`](tensor/fusion.tin) — explicit fusion regions
- [`tensor/packed.tin`](tensor/packed.tin) — packed weight layouts
- [`tensor/plans.tin`](tensor/plans.tin) — `comptime` workload validation and execution plans
- [`tensor/policy.tin`](tensor/policy.tin) — execution backend policy configuration
- [`tensor/resident.tin`](tensor/resident.tin) — resident GPU/CPU matrix chaining
