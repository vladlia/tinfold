# CPU and GPU execution, packing and fusion

**Status** — The current implementation covers a subset of [all three phases](TENSOR.md). Each phase distinguishes current support from the target design. The [verification plan](analysis/TENSOR-EVALS.md) covers each milestone.

## Current implementation

The compiler recognizes an FP32 product written as `dot(k) { a[i,k], b[k,j] }`, an optional leading `bias[j] +` and an optional outer `max(0.0, ...)`. All four forms use one checked library entry and one kernel family. See the [example](../examples/tensor/matmul.tin). For an existing destination, the normal unhinted path performs one shape and overlap preflight and one native dispatch. There is no per-cell backend lookup, intermediate product matrix or runtime expression interpreter.

On arm64 macOS, reachable products require the Xcode Metal toolchain at build time. The driver compiles [product.metal](../lib/runtime/product.metal) with fast math disabled and embeds the library in the executable’s `__TEXT,__tfmetal` section. No shader source, external shader file or source compiler is needed at execution. A missing build tool fails the build. Programs without a live native product, native pointwise region or resident operation skip the shader and device runtime. Keep precompilation a build invariant.

On x86-64 Linux the same [runtime](../lib/runtime/tensor-runtime.h) builds from [tensor-cpu.cpp](../lib/runtime/tensor-cpu.cpp), without Metal or a shader compiler. Its scalar and vector backends serve every operation that has a CPU path. Forcing `Gpu` or `Sme2`, or calling an operation that only Metal implements, returns `BackendUnavailable`. The [vector kernels](../lib/runtime/tensor-dispatch.h) are compiled for SSE2, AVX2 and AVX-512, and the active [SIMD tier](SIMD.md#instruction-tiers) picks one. A thread pool takes the place of libdispatch.

[The runtime](../lib/runtime/tensor.mm) caches SME2 detection and chooses a backend per product. The scalable matrix kernel reads its streaming vector length. The baseline arm64 SIMD kernel uses a fixed internal microtile. Neither defines the language width. GPU candidates require nonzero depth, at most 2²⁶ elements per matrix and at least 2³¹ scalar multiply-accumulates with SME2 or 2²⁷ without. Smaller work prefers SME2 when all dimensions reach 16, then SIMD for at least four rows and eight columns, then scalar. Explicit tiles and logical lane groups subdivide products before selection. `lanes(1)` forces scalar execution.

[Metal setup](../lib/runtime/tensor-metal.h) is lazy. A metallib contains intermediate code. Device pipeline creation can still specialize it at first use. There is no native pipeline archive yet. GPU work serializes access to cached buffers and waits synchronously. Failure retries on the available CPU paths. Cached scratch buffers retain their high-water capacities.

Once dispatch selects Metal, [cooperative GEMM](../lib/runtime/tensor-gemm.metal)
handles ordinary FP32 products and resident BF16 projections when M and N
are multiples of 32 and K is a multiple of eight. A group of 64 threads
shares 2 KiB of input tiles. Each thread keeps a 4 × 4 output in registers
and issues FP32 FMAs in ascending depth order. The runtime checks pipeline
and threadgroup limits and keeps the existing shaders for unsupported
pipelines and incomplete tiles. The packed panel path retains its own
format checks. See the [kernel benchmark](../benchmarks/tensor/README.md#metal-gemm).

### Automatic shared storage

[Ordinary products](../examples/tensor/automatic.tin) can reuse the same memory on the CPU and a unified-memory GPU. No explicit transfers or preparation are required. In programs linked with the product backend, the allocator tries page-backed storage for heap blocks and arena chunks of at least 64 KiB, including unrelated large allocations. This can cost extra space for page rounding and bookkeeping even on a CPU path. Allocation alone never initializes Metal.

On first GPU use the runtime [wraps the owning mapping](../lib/runtime/tensor-pages.h) in a shared Metal buffer. Later calls reuse that binding with the view's byte offset. The allocator removes the entry on release. The mapping stays live until Metal also releases it. The runtime checks bounds, contiguity and 16-byte alignment per operand. Unsupported devices, foreign storage, unaligned slices, padded rows and failed bindings use scratch for the affected operands. A small bias may still be staged. Preparation may reserve scratch even when the actual product binds directly.

All recoverable shape and alias checks finish before submission. Exclusive access to the destination lasts through completion. The CPU can read or modify the result immediately on return. Each subsequent call checks the current input values again. The runtime caches bindings only, so writes through ordinary views need no invalidation API.

The tested GPU flushes subnormals even with fast math disabled. Staging checks bits while copying. For directly bound matrices the CPU scans the read-only inputs concurrently with GPU execution. It accepts zeros and finite magnitudes from 2⁻⁴⁰ through 2⁴⁵. Each accepted value is a multiple of 2⁻⁶³. Exact products and sums are therefore multiples of 2⁻¹²⁶, the smallest normal FP32 value. The upper bound leaves room for the maximum depth. Values outside the conservative range trigger CPU fallback. If a command has already started, the runtime waits and the CPU overwrites the entire affected output tile before returning. These costs make the current work thresholds sensitive to reuse, matrix aspect ratio and other system load. There is no CPU/GPU split within one product.

### Automatic resident batching

With an explicit `import r "std/tensor/resident"`, two adjacent calls can share a GPU submission. The compiler recognizes this pattern with any named import alias.

```tin
r.matmul(&a, &b, &!tmp)!;
r.matmul(&tmp, &c, &!out)!;
```

The [recognizer](../compiler/src/syntax/tensor_batch.tin) requires simple names, distinct outputs, the first result as the second left operand and the same unconditional error handling shown here. It pairs calls from left to right. It skips complex places, repeated destinations and intervening statements including downloads. An invalid second shape uses ordered calls so the first write still occurs. The intermediate remains a real matrix.

When both products select GPU and qualify for direct binding, the runtime uses two product dispatches with an intermediate range check, one command buffer and one wait. Failed range checks retry through the ordinary path. CPU and mixed choices execute sequentially. Use `cfg.batching(false)` on the current thread to disable automatic co-submission and `cfg.batching(true)` to restore it. `cfg.reset()` also restores the default. The setting leaves explicit `matmul_pair` requests alone. Binding tracing reports `automatic-batch` after successful GPU completion.

### Automatic expression batching

The [sequence recognizer](../compiler/src/syntax/tensor_sequence.tin) combines adjacent ordinary writes to the same rank-one or rank-two FP32 destination. No new syntax, preparation, upload or explicit batch scope is needed.

```tin
tensor y[i] { x[i] * scale }!;
tensor y[i] { y[i] + bias[i] }!;
tensor y[i] { max(0.0, y[i]) }!;
```

Each subsequent expression must consume the preceding value at its own output coordinate. Repeated reads use the same FP32 intermediate. The first expression can include an ordered reduction. The generic implementation makes one CPU pass with a single final store per coordinate. Rank-two dot products keep their existing lowering and backend selection. In a sequence of matrix product, bias and ReLU, the product can run on the GPU or CPU and the two following expressions share a CPU pass. Use a single product expression or explicit `tensor fuse` to request the native epilogue. Automatic pointwise batching adds no shader or Metal dependency.

Statements ending in `!;` and `?;` qualify. Explicit schedules, custom error handlers, changing destinations, fresh allocations, transposed reads of the previous result and intervening statements break a sequence. The compiler retains the original calls for fallback. A failed joint preflight runs those calls in order, preserving earlier writes and the original error at the failing statement. `cfg.batching(false)` disables both automatic expression fusion and resident co-submission on the current thread. Explicit `tensor fuse` remains independent. See the [eval](../evals/mainline/tensor/expression_batch.tin) and [measurements](../benchmarks/tensor/EXPRESSIONS.md).

### Operation-specific binaries

The [native driver](../compiler/src/driver/kernels.tin) scans live MIR operations. A common product kernel remains available for device setup and ordinary products. Packed panel decoding, the pointwise chain and resident intermediate checks are separate optional families. The driver passes the same selection to the offline Metal compiler and the native runtime build. Direct use of the general descriptor intrinsic conservatively retains all families. Programs without native tensor dispatch omit the tensor runtime. Operation selection happens at build time. Within each included family, runtime policy can still select any supported backend.

The compiled host runtime and shader library are kept in `build/cache/` beside the compiler's library, or in `/tmp` when that directory cannot be created. Each name is a hash of the command line and of the preprocessed source with its macro definitions and imported modules, which covers every included file, the SDK, the deployment target and the version of the tool. A change to any of them compiles a new entry. Each build writes its own file and renames it into place, so concurrent builds are safe and a failed compile leaves no entry. The build compiles the same preprocessed text it hashed, so an edit during the build cannot store a wrong result. When the cache is not writable, the build compiles temporary copies. `scripts/tensor-cache.sh <compiler>` checks these rules; run it after changing the cache.

See the [batching and specialization comparison](../benchmarks/tensor/SPECIALIZATION.md).

### Shader cache crashes on macOS

A GPU program can crash with SIGSEGV or SIGBUS while several GPU programs run at the same time. This is a macOS fault, not one in the program. We saw it once, on a very busy machine, on macOS 27.3.

**Cause.** Metal keeps compiled shaders in one file that all of a user's command-line programs share, whatever their names: `com.apple.metal/<id>/functions.data` in the folder that `getconf DARWIN_USER_CACHE_DIR` prints. Each program maps the file into its memory. When one of them resets the file, another one that is using it can touch a page that is gone. Two things went wrong together in the crash we saw: the file was emptied, and it couldn't be reopened because its lock was held for over 200 ms. Emptying the file alone never caused a crash.

**How to recognize it.**

- The program stops in `libCoreFSCache.dylib`, called by Metal's shader compiler, with no Tinfold function on that thread. macOS doesn't always save a crash report.
- The system log has `data file size was unexpectedly changed` and `reset_cache(): fscache_open failed with 206` for the process, just before the crash:

```bash
/usr/bin/log show --last 10m --style compact --predicate 'senderImagePath CONTAINS "libCoreFSCache"'
```

**How to avoid it.** `MTL_SHADER_CACHE_SIZE=0` turns the cache off for one program. Its shaders are then compiled at every start, which took 2.3 s instead of 0.2 s for `tensor/resident_online`. The eval runner sets it for every case, where it doesn't make the `ml` suite slower. Programs outside the evals keep the cache. Apple doesn't document the variable as far as we know, so check it after a macOS update.

### Runtime memory budgets

Import `std/tensor/config` as `cfg`. The three limits are byte counts. A zero limit disables allocations from that pool. Read and save the old limits before temporarily changing them.

```tin
saved := cfg.budget();
cfg.set_budget(cfg.Memory {
    decoded = 393216,
    staging = 4194304,
    resident = 2097152,
})?;
cfg.reset_peaks();
// Execute the workload here.
current := cfg.usage();
high := cfg.peaks();
cfg.trim();
cfg.set_budget(saved)?;
```

- Decoded storage defaults to 128 MiB per calling thread. The runtime counts expanded FP32 data and the exact packed snapshots that validate cache hits. When the full representation exceeds the limit, an ordinary left view and packed right operand with at least 64 rows can use a [column window](../lib/runtime/tensor-window.h) if 48 columns fit. The window reuses storage and decodes fresh values on each call. Smaller budgets use direct kernels where supported. Other shapes can use the checked portable path. Forced native execution can report an unavailable backend.
- Metal staging and live explicit resident matrices each default to the maximum usize for the process, subject to existing device and shape restrictions. The staging limit covers the four reusable scratch buffers, including warmup reservations. A forced GPU product with explicit output tiling also charges a temporary output until all tiles succeed. This prevents a late failure from exposing partial writes. Scratch is evicted when growing a buffer would exceed the limit. If the request itself cannot fit, automatic selection can fall back to CPU. A strict GPU plan fails with BackendUnavailable. A zero staging limit still permits operations that use shared storage exclusively.
- A resident allocation that would exceed its limit returns OutOfMemory. Lowering the limit below live resident bytes fails without changing any of the limits. Dropping an owner releases its charge. Changing a shared budget affects other threads. The three fields of a query are read separately, so concurrent activity can change the totals between reads.

Lowering a limit evicts oversized caches immediately. `trim()` waits for queued preparation and releases this thread’s decoded cache and the shared staging pool. It preserves live matrices, device pipelines and caller-owned storage. `reset_peaks()` starts each high-water mark at its current usage. `reset()` resets backend policy independently of memory budgets. Neither trimming nor eviction guarantees an immediate drop in process RSS.

For adaptive retention, keep `_scratch := cfg.request();` alive across a
complete workload, including prefill and every decode step. Nested or
overlapping guards share one interval ending when the last guard drops.
After two consecutive intervals with at most half of a shared Metal
buffer reserved, the runtime releases that buffer. It drops the spare
recurrent state after two idle intervals. A later reservation allocates
on demand. No payload is copied. This reduces `usage().staging` without
resetting peaks or disturbing live resident matrices. Unscoped operations
do not advance the interval count. Explicit trim and budget eviction
still take effect inside a scope.

These are payload limits. Page rounding, allocator metadata, application allocations, fixed GPU control buffers, pipeline memory and driver allocations are outside them. A unified-memory mapping is not charged a second time when Metal binds it. See [performance and memory measurements](../benchmarks/tensor/MEMORY.md).

### Programmatic backend selection

[Runnable example](../examples/tensor/policy.tin) · [Configuration](../lib/std/tensor/config.tin)

In a production binary, set policy on the calling thread before its first operation. This also works between calls. Use `t.Backend.Auto`, `Scalar`, `Vector`, `Sme2` or `Gpu`. The four arguments are the allowlist, denylist, forced backend and trace level, in that order.

```tin
import t "std/tensor"
import cfg "std/tensor/config"

// Use Metal on the first dispatch. Fail if the operation cannot use it.
cfg.configure([t.Backend.Auto], [], t.Backend.Gpu, cfg.Trace.Off)?;
tensor c[i,j] {dot(k){a[i,k],b[k,j]}}?;
cfg.reset();
```

`Auto` in a list means all, and an empty list means none. Scalar remains available. Deny is applied after allow. Force bypasses cost selection, including the asynchronous CPU start. For example, to imitate hardware without SME2 while allowing GPU, use `cfg.configure([t.Backend.Auto], [t.Backend.Sme2], t.Backend.Auto, cfg.Trace.Backend)?`. Choose `Trace.Bindings` to include binding and specialized path diagnostics. Ordinary builds default to `Trace.Off`.

A conflicting policy returns `TensorErr.BackendUnavailable` and leaves the previous policy intact. The hardware and any test process mask bound the choices. GPU device creation remains lazy until preparation or use. The thread keeps its settings until changed or reset, including through an early return. Newly spawned threads start with process defaults. Runtime controls affect native dispatch points. General tensor loops and explicit scratch-only algorithms do not have interchangeable backends.

### Resident projection precision

The default `cfg.ProductPrecision.Strict` preserves full FP32 input precision
for cooperative dense decoder projections with BF16 weights. Set
`TINFOLD_TENSOR_PRODUCT_PRECISION=relaxed` before process startup to allow
reduced input precision for those products and for the two matrix products
in [cooperative online attention](TENSOR-DECODER.md#cooperative-online-attention).
The runtime reads the setting
once at first policy initialization. An unset value, `strict` or an unknown
value selects strict arithmetic. A thread can override the process default
independently of its backend mask.

```tin
saved := cfg.product_precision();
cfg.set_product_precision(cfg.ProductPrecision.Relaxed);
// Run eligible resident dense prefill operations here.
cfg.set_product_precision(saved);
```

`cfg.reset()` restores the process default along with the other thread
settings. New threads start with the process default. The policy permits
the hardware to reduce product precision and retains FP32 accumulation.
It can change logits and generated tokens. It leaves ordinary matrix
products, ordered projections, compact BF16 activation storage, KV layout
and backend selection unchanged. See [resident projections](TENSOR-DECODER.md)
for eligibility and tracing.

### Per-plan dispatch

For a single fixed-shape FP32 workload, bind just its plan. This keeps unrelated operations automatic and reserves needed GPU scratch synchronously. No configuration reset is necessary.

```tin
plan := t.matmul_plan_on[f32](shape, t.Backend.Gpu)?;
t.execute(plan, a, b, c)?;
```

A pinned plan rechecks the current mask, shape and numerical constraints. A conflicting forced path, missing device or unsafe input produces `BackendUnavailable` instead of silent fallback. `t.matmul_plan[f32](shape)` retains automatic selection. To choose a backend for a workload hint, configure the thread before `prepare_with`. For a strict plan, choose the specific backend at plan creation. Neither option guarantees that the physical GPU is already warm.

For capability experiments build with `--tensor-test`. Set `TINFOLD_TEST_TENSOR_ALLOW` or `TINFOLD_TEST_TENSOR_DENY` to comma-separated names from `scalar,vector,sme2,gpu` or use `all` and `none`. The name `sme` masks the matrix backend too. Scalar remains available. `TINFOLD_TEST_TENSOR_FORCE` selects one available backend, with exit 2 on an unavailable forced path. Test builds report which backend completed. Production ignores these environment variables and accepts the same choices through the typed API. See [verification and measurements](../benchmarks/tensor/README.md).

### Choosing a preparation mode

**Automatic** uses an ordinary comprehension. Use this for sporadic work and CPU-sized products.

```tin
tensor c[i, j] { dot(k) { a[i, k], b[k, j] } }!;
```

**Prepared** takes a rank, a maximum extent along any one axis (including the reduction axis), and a nonempty list of expected operations. This is a hint for a family of shapes. An extent of 2048 means up to 2048 rows, 2048 columns and depth 2048. The bound is in elements. The program can still submit larger shapes or other operations.

```tin
spec := t.workload(2, 2048, [t.Operation.Matmul, t.Operation.MatmulBiasRelu])!;
t.prepare[f32](spec)!;
// Load data here while device preparation runs.
tensor c[i, j] { dot(k) { a[i, k], b[k, j] } }!;
```

Ranks 1 and 2 support `Elementwise` and `Reduction`. Their CPU loops need no setup. Rank 2 also supports `Matmul`, `MatmulBias`, `MatmulRelu` and `MatmulBiasRelu`. A rank mismatch or empty list returns `TensorErr.ShapeMismatch`. Only FP32 is supported. The [runnable example](../examples/tensor/plans.tin) uses `comptime t.workload(...)!` to reject invalid constant rank and operation combinations at build time. With dynamic inputs the same function can return a recoverable error. A release comparison of the literal form with and without `comptime` produced the same constant arguments and executable size. Device detection, allocation and pipeline creation happen at execution.

Preparation checks for byte-size overflow and considers the largest eligible square product, capped at 8192 per side. GPU candidates queue device initialization and shared buffer reservation. Pending requests coalesce. GPU memory capacity for bound B is approximately 12B² bytes for two inputs and an output plus up to 4B bytes for bias. At 2048 this is about 48 MiB plus 8 KiB for bias. Use a realistic bound, especially on rectangular workloads. Buffers are shared across calls and kept at their largest sizes. The worker receives sizes only. Returning from `prepare` means the request was accepted. Hardware or allocation failure still allows CPU execution.

While preparation runs, an eligible product can execute immediately on SME2 below 2³³ terms or on baseline SIMD below 2³⁰ terms. Larger GPU candidates proceed through synchronized device setup. A forced test backend overrides this heuristic. Normal selection always uses actual dimensions. There's no per-shape registry or cache lookup on the automatic CPU path.

**Explicit plans** choose a backend and synchronously reserve any GPU storage for one exact shape. For an A matrix with 2 rows and 3 columns and B with 3 rows and 5 columns, use the following calls.

```tin
shape := t.MatmulShape { rows = 2, cols = 5, depth = 3 };
plan := t.matmul_plan[f32](shape)!;
t.execute(plan, a, b, c)!;
t.execute_relu(plan, a, b, bias, c)!;
```

`execute_relu` performs a column bias addition and ordered ReLU. A reusable plan contains its shape and backend, with no reference to user buffers. Execution skips the shape-based cost decision and retains dimension, span, alias, capability and numerical checks. A mismatch returns `ShapeMismatch` before writes. A plan shares the same GPU resources and fallback policy. It doesn't eliminate submission, first-use page costs, copies or synchronization.

### Lightweight and full warmup

The existing `t.prepare[f32](spec)!` is equivalent to `t.prepare_with[f32](spec, t.Warmup.Light)!`. It queues device, pipeline and staging-buffer setup when the workload can use the GPU. Opt into full warmup when a predictable burst of large products is about to start and setup can overlap useful work.

```tin
spec := t.workload(2, 2048, [t.Operation.Matmul, t.Operation.MatmulBiasRelu])!;
t.prepare_with[f32](spec, t.Warmup.Full)!;
// Load data, build input matrices or do other CPU work here.
t.wait_prepared();
```

Full mode runs three square products of zeros on the actual pipeline, using the shared scratch buffers under the GPU lock. The side is capped at 1536 and at the requested bound. Successfully priming a size covers later requests up to that size in this process. These products consume energy and add to initialization time. Neither level runs synthetic work on the CPU. The optional wait blocks until the shared preparation worker is idle. It does not guarantee GPU availability or a sustained clock rate. Without a wait, automatic selection can use the CPU during initialization.

### Resident FP32 matrices

[The resident example](../examples/tensor/resident.tin) chains a fused bias and ReLU product with another matrix multiplication. Import `std/tensor/resident` as `r` for this API.

```tin
a := r.upload(left, rows, depth)!;
b := r.upload(right, depth, cols)!;
bias := r.upload(offsets, 1, cols)!;
output := r.zeros(rows, cols)!;
r.matmul_relu(&a, &b, &bias, &!output)!;
r.download(&output, destination)!;
```

- Upload takes a contiguous row-major FP32 slice with exactly rows × columns elements. The matrix owns a snapshot. The source may subsequently change or go out of scope. Use `r.rows` and `r.cols` to inspect dimensions.
- `r.matmul` and `r.matmul_relu` write an existing, distinct output of the correct dimensions. A resident output may become an input to the next product. Download copies into an exact-length mutable slice. Shape and alias checks precede writes. The matrix is move-only and its destructor releases its native allocation.
- On a usable GPU, resident storage uses shared Metal buffers, which can also be accessed by the CPU. For matrices smaller than 262,144 elements, upload reserves page-backed storage and defers Metal binding until a GPU dispatch. Automatic selection with matrix instructions available extends deferred binding through 1,048,576 elements. Larger uploads can initialize Metal even when the next product selects the CPU. Masking the GPU, allocation limits or missing Metal support allow host storage. A product requires compatible Metal storage for every operand to execute on the GPU. Otherwise the same policy selects a CPU kernel. Forced test backends still reject unavailable execution.
- Upload checks the numerical range while copying. A written output is checked on its next use as a GPU input. This scan preserves the FP32 fallback contract without copying the intermediate. Individual product calls wait for completion. Resident operations currently serialize on one registry lock. There is no implicit host-data cache, asynchronous graph or copy of user buffers retained by reference.
- [Two dependent products](../examples/tensor/batch.tin) can use `r.matmul_pair(&a, &b, &c, &!tmp, &!out)`. This computes `tmp = a × b` and `out = tmp × c`. All shapes and aliases are checked before writes. When both products select Metal and their inputs qualify, one command buffer contains both dispatches and an intermediate range check. A single wait makes both results visible. The second dispatch checks the validation flag before writing. If the intermediate is rejected, ordinary dispatch retries in order and leaves the second output intact on failure. The CPU path runs the products in order.
- Warmup scratch and resident matrices are separate allocations. For a square fused product at 2048 the staging pool and four resident buffers together can reach about 96 MiB before source and readback storage. For a single small CPU product, ordinary views avoid this cost.

See [the storage comparison](../benchmarks/tensor/RESIDENCY.md) for upload, first dispatch, readback and repeated execution measurements.

## Target design

Keep the typed plan until the compiler has chosen storage and traversal. Logical indices determine which values are read, physical layout determines their addresses, and the schedule determines when to compute them. Changing a schedule must preserve the ordered arithmetic of the logical expression. Represent all reads, writes and lifetimes in checked MIR before borrow checking. Retain the validated operation for device code generation.

## Kernel selection and dispatch

This policy applies from Phase 1 onward. The compiler owns kernel generation and emits the selector. The runtime supplies the capabilities usable by the executing thread. `std` supplies portable algorithms, layouts and explicitly typed primitives. Use the same selection path for library kernels and user comprehensions. No public architecture probe or eager initialization of a global `std` implementation is required. Keep `@has_feature("tensor")` a language capability query.

### Build and deployment

1. Compile against the declared deployment target, ABI and minimum feature set. Default local release builds to one native CPU profile and automatic device selection. Resolve native features at build time. For explicit deployment targets and cross builds use only declared CPU capabilities. An explicit target-specific build may require additional features and fold proven guards. A portable build uses the target baseline. Additional CPU profiles are opt-in. GPU eligibility is a separate runtime decision.
2. Describe variants in compiler data tables by required instructions and OS state, supported operations, storage/compute/accumulator types, vector or matrix shapes, predication, layout constraints and cost parameters. Use independent capability predicates rather than CPU model branches. Keep extension-specific instructions inside guarded functions, including after inlining and link-time optimization.
3. Use an internal runtime query for platform-reported usable features. Cache process-wide facts lazily with thread-safe publication only when guaranteed valid across eligible cores. Use the safe common subset on heterogeneous systems. Recheck thread-local permissions and active lengths at kernel entry where mutable. Unknown capability, unavailable OS support or missing toolchain support excludes the variant. Detection must be allocation-free and infallible.
4. Resolve once per invocation outside the compute loops. Cache a shortlist where useful. Never cache a final choice globally when legality or profitability depends on thread state, shape or layout. Elide dispatch for a single legal choice. The baseline path and selector must execute without optional instructions.

Future processors can reuse compatible variants and dynamically sized loops. A new instruction family requires backend support and regeneration of binaries to exploit it. No source change is required for an existing logical operation. This policy does not add new platform ABIs to the [current compiler](COMPILER.md).

### Eval-only capability controls

Build the dispatch fixture with the proposed `--tensor-test` flag. Use a deployment baseline and retain the scalar reference and optional variants under test. Apply one immutable policy per process to the shared selector used by both `std` and user kernels. Do not change the real feature detector or expose mutable global switches to application code. Ordinary builds omit the controls and trace.

- **Execution** — `TINFOLD_TEST_TENSOR_ALLOW=all` permits all detected capabilities. A comma-separated allowlist starts with scalar and permits only the named optional capabilities. `TINFOLD_TEST_TENSOR_DENY` removes named capabilities last. Defaults are `all` for allow and `none` for deny. The `scalar` allowlist permits no optional capability. Read once before caching dispatch decisions. Resolve names, dependencies and variant requirements from the same target tables as production. Reject unknown names before running the fixture.
- **Eligibility** — Intersect the policy with compiled variants and actual OS, hardware and current thread permissions. Remove dependents of missing prerequisites transitively. For example, masking SME also removes SME2, while masking SME2 alone can leave SME kernels eligible. Masking GPU must prevent device initialization. Re-enabling a capability means restoring permission in a fresh run. It cannot manufacture hardware, change a real vector length or undo instructions required by the build baseline.
- **Branch coverage** — Use normal profitability selection by default. An optional `TINFOLD_TEST_TENSOR_FORCE` variant ID bypasses cost ranking only. Fail an unsupported forced test explicitly before executing the kernel. Preserve all layout, numerical, alias, device and instruction legality checks. Record completed execution separately from attempted selection.
- **Simulation** — For arbitrary on/off combinations, feed synthetic capability records and deterministic cost inputs to the same selector with a metadata-only variant table. Return the chosen ID and rejection reasons without executable function pointers, device calls or instruction execution. Simulation validates policy. Only actual hardware or an emulator can validate emitted instructions.

See the [dispatch fixtures](analysis/TENSOR-EVALS.md#capability-mask-fixtures) for exact expectations.

### Choosing a kernel

First enforce the [numerical and memory contracts](TENSOR.md), schedule constraints, access mappings and available storage. No variant may introduce observable allocation, change error order, widen an active access beyond its view or use an instruction that changes rounding. Preflight and allocate once in source-defined order. Choose among eligible variants before the first write. After submission, retry only when isolated device output can be discarded safely as specified below.

Use calibrated costs for shape, depth, strides, alignment, data reuse, conversion, memory traffic, tails, spills and mode transitions. Prefer simple baseline loops for small workloads when setup dominates. Model register tiles separately from logical tiles and storage blocks. Derive compute lane count from the operation, element type and usable vector length. Widening, grouped dot products and matrix accumulators need their own input-to-output mappings. The widest legal instruction may lose to a narrower one.

Bound generated code size by pruning equivalent or unprofitable specializations. An inspection report should expose selected variants, feature requirements, rejected candidates and cost assumptions. Tune with offline benchmarks, without executing candidate kernels speculatively on caller buffers.

## Phase 1. Automatic CPU and GPU execution

For an unhinted matrix product, generate an optimized native CPU implementation and a reusable GPU kernel family. Include the fused bias and ordered ReLU epilogue in the same dispatch. Implement Metal first behind a device interface for capabilities, buffer binding, pipeline lookup, submission and completion. Keep platform names out of the language. Share device pipelines across call sites by operation, layout, precision and epilogue. Pass dimensions as parameters to limit binary growth.

### Selection and execution

1. Run shared preflight once. Keep small workloads and `lanes(1)` on CPU without initializing a device. For other calls compare estimated time until the caller can use the result. Include queue delay, cold pipeline setup, buffer preparation, copies, computation, completion and publication. Prefer CPU if the predicted benefit is within measurement noise. Cache pipelines and calibrated costs per device and kernel family, never caller pointers.
2. Evaluate a tiled GPU compute kernel and accelerated matrix operations such as Metal TensorOps when available. Require the same FP32 rounding, ordered accumulation, exceptional values and tail behavior as the CPU reference. Disable reassociation and implicit contraction. Exclude primitives with unspecified or incompatible semantics. A device feature bit alone does not prove equivalence.
3. Bind compatible shared buffers directly when the runtime can guarantee their alignment, range, coherence and lifetime. Otherwise use bounded reusable device staging and charge its costs to the GPU plan. Keep all input regions live and stable until completion. Use direct output only after proving exclusive, non-overlapping access and a complete fallback. Otherwise use isolated storage. Do not expose partially written data.
4. Submit the fused product once and wait before publication, owner cleanup or arena exit. Publish only a completed result. If setup fails, choose CPU before submission. After a device failure, first establish that all accesses have stopped and original inputs are intact, discard unpublished output and recompute on CPU. Never race a pending command or retry after visible writes. Exclude a device backend that cannot guarantee safe completion and resource lifetimes.

Device caches and staging are bounded runtime resources, distinct from program heap and arena allocations. Do not allocate an intermediate Tinfold tensor or change hook events, allocation failure order or `TensorErr`. Report device bytes, copies and setup time separately. When a staging budget would be exceeded use CPU. No GPU dependency is required for programs without eligible operations.

One expression is the initial scheduling boundary. The later fusion region can batch dependent kernels under one completion boundary. Preserve ordinary statement visibility in the meantime.

### SME2 backend

Support SME2 as an optional target for streaming vectors and matrix kernels. Check SME, SME2, the precise arithmetic subfeatures of each emitted instruction, OS state support and compiler ABI support. Treat ordinary scalable vector length and streaming vector length as independent. Derive active rows and columns from the actual streaming length and instruction shape, never a reported maximum.

For `dot(k) { A[i, k], B[k, j] }`, consider an FP32 outer product into ZA matrix storage. Use compatible left columns and right rows from existing layouts, legal gathers or explicitly reserved packed panels. Include data preparation costs. Initialize active cells to +0, update each once per logical k in order, then apply the epilogue once. Predicate edge loads and stores independently on both axes or use a separate cleanup kernel. Exclude grouped products with different rounding, implicit precision conversion or incompatible floating-point modes. Zero depth still executes the epilogue.

Keep streaming state inside an ABI-managed kernel with private ZA state. Use [LLVM SME attributes and calling conventions](https://llvm.org/docs/AArch64SME.html) to preserve caller state and restore it on every exit. Keep allocation, error handling and dispatch outside streaming code. Reject a path if state management would violate the allocation or calling contract. Distinguish base SME outer products from SME2-specific operations such as multi-vector transfers. Require SME2 only for variants using its extensions. Retain a legal non-streaming fallback.

## Phase 2. Packed execution

[Runnable example](../examples/tensor/packed.tin) · [Packed types](../lib/std/tensor/packed.tin) · [Blocked kernels](../lib/std/tensor/blocked.tin)

**Implemented subset.** Import `std/tensor/packed` as `p` and `std/tensor` as `t`. Both sides accept ordinary FP32 views, packed owners and shared packed views. The compiler selects the orientation through the `LeftInput` and `RightInput` traits. Use `p.pack_lhs[T]`, `p.pack_rhs[T]`, `p.lhs_view[T]` and `p.rhs_view[T]`. The `borrow_lhs` and `borrow_rhs` constructors take an exact block slice, rows and columns. Project the stored blocks with `lhs_blocks` or `rhs_blocks`. Choose T from the table below. There is no implicit quantization.

Ordinary FP32 products without a depth block retain automatic CPU/GPU dispatch. Ordinary products with explicit depth blocking and scratch requests retain checked CPU loops. For a nonempty packed product the compiler supplies the actual block widths from typed slices. The [runtime](../lib/runtime/tensor-panels.h) checks spans, typed block counts and destination overlap before dispatch. The serialized format does not constrain hardware vector length. `lanes(1)` selects scalar accumulation. Native kernels choose physical output tiles independently of logical schedule hints. They traverse depth in order and apply bias and ReLU once.

- On vector CPU, short products with an ordinary left side can decode RHS groups inline. The single-row FP8 path streams contiguous weights when the result has up to 4,096 columns.
- [SME2](../lib/runtime/tensor-sme-panels.h) uses the current streaming vector length. The direct path widens FP16 and FP8 as it loads them. It expands FP4 through the decoder. For M ≥ 128, N ≥ 64 and K ≥ 64, cacheable products instead reuse the wider native FP32 kernel.
- [Decoded storage](../lib/runtime/tensor-decode.h) holds one entry per side per thread. Both entries together share the thread’s decoded budget, including copies of packed bytes. Equality requires identical dimensions, format and bytes. This costs a scan per hit and avoids retaining a borrowed pointer. Expansion failure or unsupported layouts can return to the checked loops.
- [Metal](../lib/runtime/product.metal) cooperatively decodes panels for a 32 × 32 output tile. All shaders ship in the embedded library. For GPU candidates below 2³⁰ terms with vector CPU available, automatic dispatch starts Metal preparation in the background and uses CPU until ready. Forced GPU tests wait for setup. CPU fallback preserves numerical behavior when Metal rejects values.

See [native performance](../benchmarks/tensor/NATIVE.md) for per-policy startup and steady-state measurements.

Scratch requests require a canonical ordinary product, a depth tile and one common named scope. A fresh product with scratch currently requires the same explicit scope on its output. Source-view overlap checks precede reservation. Packed storage has a separate typed representation and relies on the borrow checker for separation from mutable FP32 storage. The native entry also checks the full packed byte range for overlap with its output.

### 2A. Reusable weights

Pack explicitly so callers control conversion loss, allocation scope and reuse. For example, prepare a right panel once in a model arena and reuse it across batches.

```tin
weights := p.pack_rhs[t.ByteBlock](&w)<model>?;
tensor logits[i, j] {
    bias[j] + dot(k) { x[i, k], weights[k, j] }
} with tile(8, 8, 128)?;
```

Start with an owning linear packed matrix backed by a vector of blocks and a Copy read-only view tied to its owner. Use private fields and constructors. Make orientation and block type part of the type. Store logical rows, columns and the backing block slice. An owner projects to a shared view during evaluation. Moving or dropping it while a view is live follows the same rules as `Mat`. A borrowed constructor validates the storage span before publishing a view.

The four-value groups below define a portable storage format only. Combine or split blocks for physical loads, decoding and accumulation without changing serialized layout. Use the [existing block encodings](SIMD.md) and depth-major order of [tile_packed](../lib/std/tensor.tin).

| Orientation | Shape | Depth | Grouped extent | Block index | Lane |
| --- | --- | --- | --- | --- | --- |
| Left | M × K | k | M | k × ceil(M/4) + floor(i/4) | i % 4 |
| Right | K × N | k | N | k × ceil(N/4) + floor(j/4) | j % 4 |

Compute ceiling division by quotient plus a remainder test. Check block counts and byte products before allocation or slicing. Empty matrices occupy zero bytes. Require an exact block count for borrowed storage. Count full occupied blocks for overlap, including padding. Reject any overlap with a writable output. Initially accept only full packed views in their declared orientation inside `dot`. Reject packed subviews, transposed uses, writes and unsupported operand mappings during checking. A left operand supplies rows at a fixed depth. A right operand supplies contiguous columns. A scalar path extracts the same decoded lane as the vector path.

| Block | Bytes | Conversion from FP32 |
| --- | ---: | --- |
| `Block` | 16 | Preserve bits |
| `HalfBlock` | 8 | IEEE binary16 |
| `ByteBlock` | 4 | E4M3FN, saturate to ±448, encode NaN as 0x7f |
| `NibbleBlock` | 2 | E2M1, saturate to ±6, NaN to +0, low nibble first |

Use the library's round-to-nearest ties-to-even and signed-zero rules. Initialize unused lanes to +0. A schedule cannot silently quantize an input. Reserve scaled formats for a separate design specifying the scale axis, storage, multiplication order and rounding.

### 2B. Decoding and tails

Decode to FP32 before multiplication and accumulate in FP32 in increasing logical depth. Compare against the explicitly decoded inputs. Ignore padding lanes, including arbitrary bits supplied by borrowed storage. Use scalar cleanup for partial groups when necessary. Never add extra depth iterations, even with zero padding. Multiplying a padded zero by infinity can produce a NaN. Evaluate the epilogue exactly once after the final logical depth, including zero depth.

### 2C. Blocking and scratch

Keep `tile(R, C)` in logical output elements. A third positive compile-time argument in `tile(R, C, K_block)` limits the depth traversed per panel for a 2D reduction. It does not change the output register tile. Visit consecutive depth ranges and carry each live accumulator across boundaries. Compute each step as `min(K_block, K - start)` under `start < K`. Never combine independently rounded partial sums. A later `unroll(k, F)` must preserve that same chain, accept only a positive bounded constant and handle a shorter final iteration. Set a measured code expansion limit before enabling unrolling.

For a single use, allow explicit lossless scratch packing of ordinary FP32 operands in canonical matrix products.

```tin
tensor dst[i, j] {
    dot(k) { a[i, k], b[k, j] }
} with tile(4, 8, 128), pack(b)<scratch>?;
```

Require a named scope, a depth block and a matching input name. Reject duplicate requests, packed inputs, noncanonical mappings and ambiguous use of one name in both orientations. Packing preserves the original alias checks. A scratch copy cannot legalize an overlapping reduction.

1. Capture and validate the original plan in Phase 1 order. Include checked workspace sizing in count validation. For each requested panel reserve `min(K, K_block) × ceil(min(extent, tile_extent)/4)` FP32 blocks. Skip workspace for empty outputs or zero depth.
2. Check aliasing against original operands. Reserve a single reusable workspace for both panels before writing. If a fresh output also needs allocation, reserve workspace first, then the output. Return `OutOfMemory` on either failure. Drop prior owners on failure. Arena bytes already reserved remain consumed until scope exit. Use a short-lived arena for repeated calls.
3. Refill panels in place without further allocation. Keep accumulator values live across panel refills, then apply the epilogue and store. Release scratch on exit. A plain write without a packing request retains Phase 1's zero-allocation guarantee.

Benchmark packing cost separately from reuse. The backend limits expansion using its own register and code-size budgets. Inspect actual spills, calls and throughput for each layout and target before selecting defaults.

### Independent extensions

Affine offsets need a boundary policy, checked index arithmetic and a new alias analysis. Integer and FP64 kernels need separate lane widths, accumulator and overflow rules. A parallel or tree reduction needs an explicit operator with a specified tree and tail order. Ordinary `sum` and `dot` stay sequential along the reduction axis. None of these extensions blocks packed FP32 accumulation.

## Phase 3. Explicit fusion

[Runnable example](../examples/tensor/fusion.tin) · [Fusion lowering](../compiler/src/syntax/tensor_fusion.tin)

**Implemented subset.** The region must contain one or more bindings and a fresh yield. Each binding feeds the next node at identical coordinates, with repeated uses at that coordinate served by one local. The chain can contain one ordered reduction. A producer entering a row reduction must use `[i,k]`. An ordered reduction can feed pointwise epilogues. The compiler validates each node in order and emits a single checked helper. Only the final output owns storage. [Recognition](../compiler/src/syntax/tensor_accel.tin) selects native code for two complete three-node regions. The rank-one chain computes `x[i] * scale`, adds `bias[i]` and applies `max(0.0, value)`, with a named FP32 scale and separate rounding. The rank-two chain computes the canonical matrix product, adds `bias[j]` on the left and applies the same ReLU. It uses ordinary FP32 product selection. Other valid regions retain the CPU loop lowering. Separate ordinary statements retain their own effects.

Cycles, unused values, inconsistent coordinates, intermediate scopes, intermediate schedules, multiple consumers across statements and multiple reductions are rejected. Unsupported plans use E0589, and malformed expressions retain ordinary parser or tensor diagnostics. Existing destinations, scalar yields, general dependency graphs and automatic cross-statement batching of fusion regions are outside this subset.

### 3A. One observable operation

Ordinary statements keep their source-order error handling, allocation attempts, hook events, cleanup and visible writes. Removing a fallible temporary can suppress an OOM or change which error wins. Introduce an opt-in region for logical intermediates.

```tin
result := tensor fuse<scratch> {
    scaled := tensor[i] { x[i] * scale };
    shifted := tensor[i] { scaled[i] + bias[i] };
    yield tensor[i] { max(0.0, shifted[i]) };
}?;
```

Recognize contextual `fuse` only with a complete region header and `yield` only in the region. Preserve `tensor fuse[i] { ... }` as an ordinary write. An optional scope selects the fresh output allocator, inheriting the active allocator when omitted. The region returns one ordinary tensor result. As in Phase 1, check output element and byte counts even for logical intermediates. Only its closing brace accepts result handling.

- Bind immutable logical values in source order. Each binding is a fresh-form comprehension without a scope or a scalar reduction. Allow references only to earlier bindings and external inputs. Reject unused bindings, shadowing, cycles, control flow, calls, address taking, nested regions and intermediate error handling. Require exactly one final `yield` of a comprehension. Initially allow only a fresh output. Add scalar and existing destinations when their legality checks are implemented.
- Logical intermediates have shape and FP32 values. They have no owner, address, allocation event or independent OOM. Preserve rounding at every original operation. Substitution cannot turn multiply plus add into FMA. Apply the one-reduction rule per node.
- Snapshot external captures once before execution. Validate nodes in declaration order, then the yield, applying shape, empty reduction and count checks within each node even if its data will never be materialized. An empty consumer cannot suppress a producer error. Check final destination overlap against all external reads through composed index mappings. Reserve storage only after successful validation.
- Initially permit only plans requiring no compiler-created heap or arena temporaries. Allocate the fresh output once, then execute infallibly. A write or scalar result needs no allocation. Reject unsupported plans with a static diagnostic until an explicit workspace contract exists. This keeps allocation hooks and failure injection predictable across schedules.

### 3B. Pointwise chains

Start with a single consumer per binding, identical output coordinates and elementwise operations. Inline each producer at the consuming coordinate. Evaluate a value referenced twice at one coordinate once and reuse it. Schedule only the yield. Reject intermediate hints. For an existing destination, permit overlapping reads only when the composed mapping satisfies the Phase 1 pointwise exception. Loading all operands before the store preserves in-place semantics.

### 3C. Reductions and reuse

Next allow a pointwise producer feeding an ordered reduction and a reduction feeding a pointwise epilogue. Preserve each binder's order, including empty-input identities. To support multiple consumers or passes, count uses and estimate repeated arithmetic, loads, register pressure and bytes saved. Prefer register reuse, then bounded recomputation. Keep a shared expensive producer materialized explicitly outside the region when neither is viable. A future allocating schedule must declare its scratch scope and capacity policy and preflight it before any write. Keep Phase 2 packing outside the initial region grammar.

### 3D. Multi-pass kernels

[std/tensor/normalize](../lib/std/tensor/normalize.tin) provides explicit CPU row kernels, independent of region recognition. `softmax(view)` computes the ordered maximum, writes exponentials into the final output while summing them in order, then divides each by that sum. `layer_norm(view, epsilon)` uses an ordered mean, a second pass summing squared centered values, population variance divided by N, then division by the square root of variance plus epsilon. Epsilon is caller-supplied. There is no affine transform or clamping. Both return a fresh FP32 matrix. A nonempty batch of empty rows returns EmptyReduction. Nonfinite arithmetic follows FP32 rules, including NaN rows for a softmax with positive infinity or all negative infinity.

`exp` uses FP32 range reduction, a degree-seven polynomial and split power-of-two scaling. `exp4` applies the same operations lane by lane. NaNs propagate, values at or below −104 map to +0 and values at or above 89 map to +infinity. [The numerical sweep](../benchmarks/tensor/check_exp.py) enforces a two-ULP tolerance on a 1/1024 grid from −104 to 89. The measured maximum on the M5 Max was one ULP. An all-input error bound remains open.

**Further scheduling work.** A strict row plan finds the maximum, sums exponentials in index order and normalizes. Recompute identical exponentials in the final pass or explicitly store them in scratch. An online recurrence changes rounding and requires separate semantics. Any future schedule must match the specified LayerNorm operation order. [Reference checks](../evals/mainline/tensor/normalize.tin) compare both row kernels with materialized passes.

For each milestone, document rejected forms and diagnostic spans, reserve codes in the [diagnostic index](DIAGNOSTICS.md#planned-diagnostic-ranges) before registration, and update tooling and [evals](analysis/TENSOR-EVALS.md) with the syntax.
