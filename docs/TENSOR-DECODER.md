# Tensor support for transformer decoders

## Resident gated DeltaNet

The [delta operator](../lib/std/tensor/delta.tin) processes one causal
batch of projected FP32 rows. A four-tap depthwise convolution retains
three inputs per channel. SiLU and L2 normalization produce grouped
query and key heads. Each 128-wide key head serves an integral number
of value heads. Each value head owns a 128 × 128 FP32 matrix. At each
position decay the matrix, predict the value from the key, correct it
by the gated prediction error and read the updated matrix with the
scaled query. Head-wise RMSNorm and the SiLU output gate finish the batch.

One Metal command buffer runs convolution, recurrent scan and output
gating. The scan keeps a row of the state in SIMD registers across
positions. Intermediate matrices stay on the device. Publish the output,
updated state and convolution history together after successful completion.
On failure the caller can retry the same prefix on the host. The resident
[API](../lib/std/tensor/delta_resident.tin) allows successive calls
without reading the state back. The runtime swaps the three completed
buffers into their resident handles. Immutable handles and aliases with
any destination are rejected.

`delta.scan` accepts projected QKV scratch, gates, convolution filters,
normalization weights and a layer index into the caller's state arrays.
A fresh scan starts from zero even when those arrays contain old values.
The host implementation may overwrite QKV. The caller must supply
disjoint writable arrays. Only active rows are consumed and written.

Automatic Metal execution requires at least 32 rows and 2²¹ state
element updates. The planner checks the available resident and staging
budgets before uploads. The runtime checks 32-lane SIMD support,
pipeline limits, FP32 input eligibility and completion status.
GPU masks and the existing batching policy apply. The adapter falls
back to the SIMD recurrence when a batch cannot run on Metal.
The low-level resident operation returns an error instead, leaving
all three destinations unchanged.

### Projected scan

The [resident API](../lib/std/tensor/delta_resident.tin) also accepts
an FP32 input matrix and five BF16 weight snapshots. If the input has
I columns and the result has O, the weights have shapes [I,C], [I,V],
[I,H], [I,H] and [V,O]. H is the value head count, V = 128 × H and
C = V + 256 × key heads. Callers can reuse immutable snapshots across
multiple calls to `projected`. Each call publishes only its output,
state and history. A malformed shape, rejected operand or failed command
leaves all three unchanged.

The [encoder](../lib/runtime/tensor-delta.h) records eight dispatches in
one command buffer. Four ordered FP32 products compute QKV, Z, A and B.
Convolution, scan and gating run as above. Gating reuses the filtered
scratch space after the last scan read. The final product reduces depth
across a SIMD group for narrow outputs and uses the ordered product
otherwise. The SIMD reduction can change FP32 rounding. The planner
counts the padded BF16 rows, projected temporaries and pending outputs
against the existing budgets.

The [per-layer fallback](../lib/std/llm/delta.tin) calls `prefill_projected`
for multiple rows. It uploads the normalized input and weights per
chunk, then reads the projected output and continuation state back for
the next host operations. On rejection it computes separate projections
and calls `delta.scan`, which may itself select Metal or the host.
Single-token continuation skips both GPU plans. The host recurrence
interleaves four independent value rows, loading each key and query
vector once per group and preserving each row's FMA order.

### Hybrid block stack

Keep immutable projections, convolution weights and normalization gains
with the model. Sessions own mutable DeltaNet state, three-sample
histories and attention KV. A prefill chunk submits a sequence of
DeltaNet and gated full-attention blocks in one Metal command. Each
block applies input RMSNorm, the mixer, a residual addition, post-mixer
RMSNorm, SwiGLU projections and a second residual addition. Full
attention normalizes Q and K, rotates a prefix of each head and applies
the sigmoid gate after causal attention. Activations stay in FP32 and
projection weights use BF16 storage.

The stack validates shapes, budgets and aliases before encoding.
Scratch is reused between blocks. All writable destinations have private
candidates until the command completes and the shared error flag is
clear. A rejected batch can retry with separate operations using the
original input and committed state. Dispatch uses the existing GPU mask,
batch policy and recurrent work estimate. Single rows continue on the
host. The adapter must publish the committed caches before switching
back to host execution.

The [hybrid API](../lib/std/tensor/hybrid.tin) takes one shape descriptor,
an ordered slice of layers and an equally long slice of mutable state.
The stack needs both kinds of mixer. All layers use the same residual
width and feed-forward size, both divisible by four. Attention uses
128-wide heads with an integral grouping ratio, 4 to 64 rotary pairs
in multiples of four, and at least eight visible rows including the
committed prefix. The automatic crossover also requires 32 active rows
and at least 2²¹ recurrent element updates per scan. No device names or
checkpoint identifiers participate in the decision.

The [runtime](../lib/runtime/tensor-hybrid.h) checks the shapes and
resolves all handles before encoding. It rejects immutable or aliased
destinations and counts shared weights once. The [encoder](../lib/runtime/tensor-hybrid-encode.h)
uses one scratch region sized to the largest mixer or feed-forward
operation. It combines each feed-forward residual addition with the
next input normalization. The last addition writes the pending result.
The existing online attention kernel shares KV loads within groups of
eight queries. All reductions use FP32 and may round differently from
the host path.

Each mutable handle receives an exact-size candidate allocation.
A GPU blit preserves the untouched KV prefix and suffix. The command
writes every recurrent state and convolution history in full. Success
exchanges allocations under the resident lock. A cache produced by
this stack carries its checked role, allowing finite recurrent values
to continue without a full host scan or the product input magnitude
cutoff. Other consumers recheck normal eligibility. Host writes
invalidate the role. On rejection all candidates are discarded.

The [example adapter](../lib/std/llm/qwen_stack.tin) retains immutable
weights through the model after a generation. Sessions use shared
references but separate caches. Each append returns its active residual
rows for the common logits interface. Host continuation reads only the
committed prefix, state and history once. If an initial short append
used the host, the session stays on that path. A fresh session can
reuse the saved weights. See [timings and memory](../examples/llm/PERFORMANCE.md#resident-hybrid-blocks).

### Hybrid greedy continuation

After resident prefill, a bounded window consumes the last selected ID
and predicts up to eight successors in a single Metal submission.
The model caches BF16 embedding and vocabulary tables with an FP32 final
normalization gain. The ordered output projection breaks ties
by lowest ID. The GPU reads the committed KV prefix and a separate
pending suffix. Only the new rows and the final recurrent matrices and
histories are published. A rejected window leaves the input position,
output IDs and state unchanged so the existing host path can continue.
If either EOS appears before the end of the window, retry just the
consumed prefix before committing.

The automatic planner requires a resident prefix, eligible GPU policy,
supported shapes, resident and staging capacity, and at least 2¹⁸
elements across recurrent matrices and the output projection. A cold
vocabulary needs four or more steps. Warm snapshots permit singleton
tails. The example uses host recovery for full logits and sampling.

Single-row kernels combine DeltaNet projections. Full attention reads
the committed and pending KV segments with causal visibility, sharing
KV across pairs of query heads when possible. Narrow feed-forward
layers can use a single threadgroup when the pipeline supports it.
The host stages the seed and rotations, checks completion and token
IDs, copies the new KV rows between shared buffers and exchanges the
recurrent allocations. No full vocabulary vector crosses the boundary.
See [measurements](../examples/llm/PERFORMANCE.md#gpu-resident-qwen-continuation).

## Resident stream prefill

[stream_stack](../lib/std/tensor/stream_stack.tin) runs one FP32 prefix
starting at position zero. It supports four streams, two normalization
iterations for mixing, paired output projections, 96-wide shared KV with
16 rotary pairs, two routed experts and one shared expert. The
[adapter](../lib/std/llm/whale_prefill.tin) supplies weights, embedding
rows and the cosine and sine tables. The model owns the reusable snapshot.
Each session owns its cache.

Automatic selection checks backend policy, shape, estimated work and
memory budgets before creating a snapshot. The planner rounds down to
32-row tiles, capped at 4,096 rows, and selects the largest prefix that
fits the staging budget. Snapshot size is independent of prefix length.
Automatic execution requires at least
128 rows and an estimated 2³⁰ multiply-accumulates across layers.
Pipeline limits are checked at execution. No device names enter the decision.

Automatic stream prefill uses SIMD matrix reductions and online causal
attention. Even with strict product precision, these FP32 operations can
round differently from ordered host attention. Use `cfg.batching(false)`
from `std/tensor/config` before generation to disable automatic stream
submission on the calling thread. Restore batching when done.

One command buffer expands the stream bank in place. Each lane reads
all four old values for its feature before publishing any new value.
Attention and experts share two projection slots. After successful completion and finite-value checks, copy
each layer's prefix into its capacity-strided cache and place one normalized
row after the cache. Unused positions are untouched. On rejection, generation
starts on the host at position zero. On success, the host resumes at the
first unprocessed position. The all-row logits API uses the portable path.

## Shared KV and residual streams

The [NanoWhale adapter](../lib/std/llm/whale.tin) passes the same rotated
cache slice as both keys and values to grouped attention. It supplies the
rotation table to `transform.rotate_suffix` and reverses the rotation on
the head outputs. The prefix outside the rotary coordinates is unchanged.

[streams.reduce](../lib/std/tensor/streams.tin) consumes a linear projection
of contiguous stream rows. For N streams, pass N coefficients for the final
contraction or N × (N + 2) coefficients for input gates, output gates and a
square mixing matrix. The caller supplies scales, offsets, epsilon and
normalization iterations. `streams.expand` writes separate output rows, so
every output sees the same original streams. Both use caller-owned scratch.

[routing.sqrtsoftplus_pair](../lib/std/tensor/routing.tin) ranks by biased
scores, computes weights from unbiased scores and returns the two IDs in
ascending order. [transform.weighted_into](../lib/std/tensor/transform.tin)
writes or adds a scaled contribution. Both routed models reuse it for
single-row experts. The decoder adds NanoWhale's shared expert last.

For batched prefill, `streams.reduce_rows`, `streams.expand_rows` and
`routing.sqrtsoftplus_rows` operate on active rows. `decoder.project_rows`
projects only that prefix of a reusable buffer. The single-row vector
kernel accumulates four FP32 depth steps at a time in increasing order. When automatic
dispatch selects wide SME2 products with a plain left operand, the kernel
reads the packed FP32 right operand directly with its padded row stride.
Wide FP32 projection jobs split independent output rows across the shared
dispatch queue when there is enough work. The projection worker limit
applies to this split. Both paths preserve the existing backend selection
and fallback rules.

Batched stream mixing and wide RMS normalization interleave four
independent sums, preserving FP64 accumulation order for each row.
Four-stream expansion with a multiple of four features keeps the inputs in
SIMD registers through all output rows and adds the gated update before
storing each stripe. Other layouts use the general expansion loop.

## Milestone 1 — packed projections and row operations

For checkpoint weights W[outputs, inputs], compute Y = X × transpose(W).
Use M = 1 for a single token (GEMV) and M > 1 for a batch (GEMM).
Both use the same checked tensor expression. An ordinary rank-one dot
expression still uses the general loop lowering. The accelerated form uses
a one-row matrix view, which borrows the original activation storage.

```tin
import t "std/tensor"
import p "std/tensor/packed"
import d "std/tensor/decoder"

// Once per weight matrix, from an existing FP32 view.
weights := p.projection[t.Block](&checkpoint)!;

// For one token and caller-owned slices.
d.gemv(input, &weights, output)!;

// Equivalently for one or more rows.
x := t.row_major[f32](input, rows, inputs)!;
y := t.row_major_mut[f32](output, rows, outputs)!;
tensor y[i,j] { dot(k) { x[i,k], weights[k,j] } }!;
```

The resulting Right owner uses the existing depth-major layout.
Each storage block encodes four neighboring outputs at one input coordinate.
This is independent of the number of blocks executed together.
Use p.borrow_rhs for already packed data. No transpose buffer, new intrinsic,
runtime shader compilation or separate decoder dispatcher is required.

For SmolLM2, p.projection_bf16(words, outputs, inputs) takes host-order
BF16 words and checks the exact length. Its BFloatWeights owner
retains two bytes per weight plus padding to four outputs. Each kernel
widens the words by placing them in the high half of binary32 at load time.
The owner carries the dimensions and format. It can be shared across calls
without a second packing step. Updating prepared rows requires exclusive
access through the milestone 3 scatter operations. No pointer-keyed lifetime assumptions are
needed. Metal still validates the numerical range for each dispatch.
Budget separately for any tied embedding retained in checkpoint order.
TinyMoE and NanoWhale accept FP32 directly. HalfBlock means IEEE FP16
and is an explicit lossy conversion from FP32.

The vector path streams contiguous RHS stripes and reuses each load for
one to four rows. It divides **outputs** among workers. For single-row
BF16 projections, NEON holds 64, 16 or 4 neighboring outputs in registers
for eight depth terms, or four for unsplit rows at least 2 KiB wide.
The shorter slab reduces simultaneous input streams and increases
partial-result traffic. The first slab starts from zero and later
slabs reload the partial results. This uses the same packed weights as
prefill and requires no second copy. Each result starts
at positive zero and follows increasing k using FP32 FMA, followed by
the original bias and ReLU when requested. Nonmultiples of four, widths
below 16 outputs and small multi-row panels (<1 MiB) retain the prior
kernel. The two thresholds come from the M5 pilot. Recheck on other CPUs.
BF16 uses separate scalar, vector, SME2 and offline Metal load paths.
It bypasses the decoded FP16 cache. The scalar fallback for explicit packing
uses the same exact widening rule.

Use std/tensor/config.projection_workers(limit) on the calling thread.
Zero selects automatically, one stays on the caller, and larger values cap
the number of jobs. The automatic bound is the minimum of online CPUs,
64-column tiles and one job plus one per 2 MiB of weights for single-row
BF16 projections (1 MiB for other short projections). Resetting the
policy clears the cap. This is a scheduling limit, not a thread reservation.
The caller owns weights and output. Runtime cache budgets do not cover
those allocations or system worker stacks.

The following functions in std/tensor/decoder operate on a single FP32 row.
They validate sizes and overlap before writing caller-owned output.

| Function | Contract |
| --- | --- |
| rms_norm_into(x, gain, epsilon, dst) | Nonempty row, per-element gain, ordered sum of squares |
| softmax_into(x, dst) | Nonempty row, subtract maximum and use the existing exp approximation |
| silu_into(x, dst) | Stable negative branch for finite inputs |
| swiglu_into(gate, up, dst) | SiLU(gate) × up without intermediate storage |
| rope_into(x, cos, sin, dst) | Split-half rotation with one precomputed sine and cosine per pair. Pass only the rotated sub-slice |

See the [measurements](../benchmarks/tensor/DECODE.md) and
[projection tests](../evals/mainline/tensor/projection.tin).

## Measured tradeoffs

On the 10-core M5 the native scheduler sweep measured one job versus
automatic execution on the three vocabulary heads. SmolLM2 took 2.53 vs
0.76 ms, TinyMoE 1.11 vs 0.85 ms and NanoWhale 4.28 vs 1.85 ms. Eight jobs
were close to ten for these shapes. The cap is available for applications
sharing cores with other work. The 1 MiB grain is a heuristic. In the
broader comparison some small products still regressed, including a
384 × 768 projection. The isolated scheduler samples exclude loading and
application-level dispatch and differ from the fresh-process runs.

The single-thread FP32 panel experiment reduced each panel to an exact
greedy token without storing all output scores. It saved about 0.18 ms
on SmolLM2 but took longer for TinyMoE and NanoWhale. Keep this in the
benchmark until a decoder workload demonstrates a consistent gain.
The public projection continues to return all logits.

## Capability roadmap

This roadmap covers the shared tensor library. The decoder remains responsible
for model weights, cache lifetime, positions, routing policy and token generation.
Milestone 1 supplies GEMV, packed weights, BF16 and caller-buffer row operations.

| Priority | Capability | Milestone | Status | Decoder use |
| --- | --- | --- | --- | --- |
| P0 | Grouped scaled dot-product attention | 2 | Implemented | MHA, GQA and MQA without replicating KV |
| P0 | Causal masking and bounded attention scratch | 2 | Implemented | Decode and chunked prefill over long prefixes |
| P1 | Indexed gather and scatter | 3 | Implemented | Embedding lookup and expert input/output movement |
| P1 | Grouped matrix multiplication | 3 | Implemented | Batch tokens by expert and shape |
| P1 | Sigmoid, softplus and log1p | 3 | Implemented | Stable reusable activations and routing math |
| P1 | Deterministic top-k and argmax | 3 | Implemented | Expert selection and greedy decoding |
| P2 | Batched normalization, SwiGLU and RoPE | 4 | Implemented | Prompt processing over multiple rows |
| P2 | Resident GPU attention and row kernels | 4 | Implemented | Keep KV and intermediates on device between calls |
| P2 | Broader GPU kernel fusion | 4 | Implemented | Reduce submissions, synchronization and temporary buffers |

## Milestone 2 — causal grouped-query attention

Use `std/tensor/attention` after projection and rotation, before output
projection. A call borrows one layer of queries [rows, heads, width] and
keys and values [positions, kv_heads, width]. Equal KV slices implement
shared representation. Query row r sees positions 0 through start+r.
Query head h uses floor(h / (heads / kv_heads)). Require a nonzero integer
group size. The caller owns one workspace. Its prefix holds the output
in query order. Its suffix holds reusable score rows, bounded independently
of chunk length. A failed shape or backend check leaves output untouched.

The reference computes ordered FP32 FMA scores, multiplies by the reciprocal
square root of head width, subtracts the row maximum, uses the standard
shifted exponential, sums and normalizes in increasing position order,
and accumulates values with ordered FP32 FMA. Parallelize independent
outputs only. The separate resident stack API `blocks_online` permits
reordered reductions. It never changes the semantics of `grouped`.

### Calling the operation

```tin
import a "std/tensor/attention"
import vec "std/vec"

// Allocate once for at most chunk rows and capacity positions.
s := a.Shape { heads = 9, kv_heads = 3, width = 64 };
work := vec.alloc[f32](a.workspace(s, chunk, capacity)!)!;

// Per call, queries contains just the active rows. The KV slices begin at zero.
a.grouped(s, start, queries, keys, values, &!work)!;
```

Use equal head counts for MHA, multiple query heads per KV head for GQA
and one KV head for MQA. NanoWhale passes the same rotated cache slice
twice. Rotation and output projection are separate operations. Allocate
`rows × heads × width + min(rows, 2) × heads × positions` FP32 elements.
The output prefix is exactly as long as the active query slice. Empty rows,
invalid head ratios, short buffers and size overflow return errors before
writing. A caller can pass capacity beyond the active prefix.

For causal MQA prefill use `prefill_workspace` and `grouped_prefill`.
With more than two rows the recommended buffer adds one output-sized
region. Every worker gets two score rows per head and writes disjoint
query results. The runtime limits concurrency by the supplied space,
query pairs and available CPUs. It interleaves pairs to balance short
and long prefixes. The ordinary minimum workspace remains valid and
selects one worker. Ordinary `grouped` keeps its original scratch bound.

CPU work is split across KV heads for sufficiently large caches. The
[tiled CPU kernels](../lib/runtime/tensor-attention-tiles.h) reuse each
key and value tile across query heads and up to two consecutive query rows.
The second row consumes its extra position separately, so the first row
cannot observe a future NaN. Explicit prefixes use one row at a time.
SME2 takes up to 16 query heads across the active rows and predicates
tails using the streaming vector length. NEON takes up to eight when
the head width is divisible by eight. Other shapes retain the existing
score and value kernels. Automatic selection prefers SME2 for at least
64 positions and 16 features when available, then vector or scalar.
Forced Metal runs scores and value accumulation on GPU with host
normalization between submissions. It stages only the visible cache and
publishes output after success. This is a correctness and timing path.
For persistent cache storage and on-device normalization use the
resident interface in milestone 4. See the [benchmark report](../benchmarks/tensor/ATTENTION.md).

### Explicit prefixes and strided storage

Use `grouped_into` for a nonconsecutive prefix schedule, custom FP32 scale
or padded storage. Each matrix row holds the concatenated heads. K and V
have the same logical shape and independent physical strides. One nonzero
prefix length per query selects visible cache rows from zero. Prefixes
need not be monotonic. Only finite scales are valid. The caller supplies
`scratch_size(shape, rows, longest_prefix)` FP32 elements.
This covers `rows × heads × width` staged outputs, `heads × longest_prefix`
reusable scores and two raw words per row for the prefix table.

Validate every prefix and reject overlap between writable spans or with
any FP32 input before running the kernel. The prefix slice borrows
`usize` storage. Forced Metal stages K and V once per call through the
longest prefix and shares loads across tiles of up to eight query heads.
Publish the strided output only after every row succeeds. Scratch contents
are unspecified on failure. Use `grouped` for consecutive, contiguous queries.

## Milestone 3 — sparse execution and selection (P1)

### Activations and selection

`std/tensor/decoder` supplies scalar `sigmoid`, `softplus` and `log1p`
and their caller-buffer `_into` forms. Equal input and output spans are
valid. Partial overlap fails before a write. Sigmoid evaluates the
exponential on the nonpositive side. Softplus adds the positive part to
`log1p(exp(-abs(x)))`. Log1p preserves signed zero, returns negative infinity
at −1 and NaN below −1. SiLU keeps its original FP32 rounding order.

`std/tensor/select.argmax(scores)` returns the lowest index of a maximum.
`top_k_into(scores, ids)` takes k from the output length. Numeric values
rank ahead of NaNs. Equal values and NaNs retain ascending index order.
An empty input returns `EmptyReduction`. On nonempty input, zero k or
k greater than the input length returns `ShapeMismatch` without writing.
The one- and two-index scans use registers. Larger selections use the
output buffer as a heap.

### Indexed movement

`std/tensor/indexed` accepts strided FP32 views. `gather(src, ids, dst)`
reads source rows in caller order, including repeats. `scatter(src, ids,
dst)` assigns one destination per source row and rejects duplicates.
`scatter_add(src, ids, scales, dst)` adds each scaled source to the existing
destination in input order, including repeated IDs. Multiply and add round
separately. Empty selections are valid. Validate extents, indices and
writable overlap before modifying a destination. Duplicate detection in
assignment uses a pairwise scan for small lists without allocating scratch.

The corresponding `gather_projection`, `scatter_projection` and
`scatter_add_projection` functions address logical checkpoint rows, which
are columns of the projection RHS. Gather accepts tensor RHS views and
packed formats. Writes require an exclusive FP32 or BF16 packed owner.
Each BF16 store rounds to nearest even, including intermediate updates.
For tied weights, choose between direct lookup and retaining a row-major
copy according to memory and lookup frequency.

### Grouped products

`std/tensor/grouped.product(src, weights, jobs, dst)` takes borrowed
input and output matrices and a slice of prepared weights of the same type.
Every `Job` selects a weight index, input start row, output start row and
row count. Empty jobs are ignored. Nonempty jobs may share input rows.
Validate all dimensions, indices, row ranges and disjoint output regions
before starting. Invalid metadata leaves the output untouched. Backend
failure can leave earlier jobs complete. One row runs a matrix-vector
product. The runtime schedules one bucket at a time under the existing
projection worker budget. It stores directly into the designated output
rows. Automatic dispatch can select SME2 for short packed FP32 buckets.
Forced backends and capability masks keep precedence.

For generic grouped products the caller owns routing, token order, weighting and any shared expert.
See the [seven-policy comparison](../benchmarks/tensor/SPARSE.md) for
single-token and batched projections and tied embedding lookup.

## Shared resident weights and greedy output

[std/tensor/snapshots](../lib/std/tensor/snapshots.tin) captures projections
and gains from a prepared stack. A loaded model owns the plan. Each new
session retains the same underlying matrices and supplies fresh keys and
values. There is no global lookup by shape, model name or host address.
Reconsider backend policy, input dimensions and budgets on each start.
For a shared stack, subtract only the new cache and activation costs from
the remaining resident allowance. A failed preparation can use the host.

The first successful `resident.share` or `share_bf16` permanently freezes
that allocation. Every owner must release its reference. The resident
lock serializes retain, use and release. The pool charges the storage
once until the last drop. Writes through the original handle and retained
handles fail with an aliasing conflict. Unfinished uploads and compact
KV handles cannot become shared weights. Drop the plan before lowering
the resident limit below live usage.

The caller chooses what needs to survive the submission. Both dense and
routed stacks support these output contracts.

| Operation | KV suffix | Input activation after success | Caller output |
| --- | --- | --- | --- |
| `blocks_cache` | Updated | Unchanged | None |
| `prefill_token`, `blocks_token` | Updated | Unchanged | One token ID |
| `blocks_tokens` | Pending window | Unchanged | Two to eight token IDs |
| `prefill_greedy`, `blocks_greedy` | Updated | Final residual | One token ID |
| `blocks_logits` | Updated | Final residual | Full FP32 scores |

[Greedy generation](../lib/std/llm/generation.tin) uses the first three
contracts. Earlier prompt chunks only populate the cache. The last chunk
projects its final row, then each step selects one token. Dense prefill
consumes the entire activation matrix. Routed prefill accepts an active
prefix. Generation invalidates its host hidden rows after the draw. Call
`greedy_append` to preserve the ability to score those rows. A rejected
head can retry ordinary execution from the last committed position.

The [head planner](../lib/runtime/tensor-block-head.h) checks pipeline
support before reserving scratch. On compatible devices, the
[fused projection](../lib/runtime/tensor-greedy.metal) keeps four adjacent
FP32 accumulators per lane in increasing depth order. Each 32-lane SIMD
group writes a single eight-byte score key and ID pair to the former Q
buffer. Inactive tail lanes lose every tie. A 256-thread merge reads the
pairs and writes one exact FP32 token ID to the former K buffer. The two
dispatches share the stack fence. This removes full-score storage from
the greedy path while retaining every projection weight read.

The comparison orders numbers ahead of NaNs, treats signed zeros as equal
and chooses the lowest index on ties. Vocabularies up to 2²⁴ are supported
subject to the projection alignment rules. If fusion is unavailable the
planner can still use the standalone GPU reduction. The full-logits API
keeps its original projection. Traces report `head_pair_bytes` for one
direction of candidate traffic, `head_bytes` for output and `publish_bytes`
for the residual copy. Only successful submissions publish outputs.

See the [measurements](../examples/llm/PERFORMANCE.md#fused-vocabulary-projection)
and [interleaved sessions test](../examples/llm/test_sessions.tin).

### Pipelined greedy continuation

The [window encoder](../lib/runtime/tensor-continuation.h) accepts a seed
ID from the last draw, an EOS ID, consecutive rotary rows and a bounded
output slice. Each step gathers one embedding on the GPU, runs the stack
at the next absolute position and writes the winning ID into scratch for
the next gather. The tied dense path reads a column of the packed BF16
projection. The routed path reads a row of a separate FP32 embedding
snapshot. Both preserve the existing reduction and tie rules.

One command buffer starts the first step while the CPU encodes the
remaining steps into a second buffer on the same ordered queue. Steps
remain causally dependent. Both buffers share scratch and a sticky error
flag. The runtime reserves scratch for the longest prefix, checks the
attention policy at crossover positions and holds bindings until submitted
work drains. Traces count both submissions, all steps, aggregate KV writes
and ID output bytes. GPU time sums command durations.

Only a successful window publishes IDs. The caller commits through the
first EOS and ignores later IDs and KV rows. Up to seven extra draws can
execute. The eight-step limit bounds this work and the delay before IDs
become visible. A rejected window leaves the previous position and seed
valid for ordinary single-step recovery. Sampling, scoring, callers needing
hidden rows and a final singleton retain their individual operations.
See [measurements](../examples/llm/PERFORMANCE.md#pipelined-greedy-continuation).

## Resident top-two MoE

[std/tensor/moe](../lib/std/tensor/moe.tin) implements a top-two
stack with RMSNorm, rotary grouped-query attention, full router softmax,
two renormalized SwiGLU experts and residuals. Ties favor smaller expert
indices. Combine the selected outputs in expert order. Different scoring
rules, shared experts and other top-k values need separate handling.

* [Planning](../lib/runtime/tensor-moe-plan.h) uses active weight bytes
  per layer and across the stack, batching policy, GPU availability and
  resident and staging budgets. The current kernels accept 4–32 experts
  in multiples of four, hidden widths divisible by 16 and head dimensions
  32, 48, 64 or 128. The application supplies shapes and honors a zero
  recommendation. No chip or checkpoint names enter dispatch.
* [Resident uploads](../lib/std/tensor/resident.tin) copy packed FP32
  projections in depth-major order. Each expert stack has layout
  [expert, input, output]. An unfinished stack can only accept the next
  contiguous slice or be dropped. The last validated write enables reads.
* For reduced storage use `moe.prefill_rows_as_bf16` to budget two
  bytes per expert coefficient. `resident.upload_stack_as_bf16` narrows
  packed FP32 panels directly into immutable expert stacks. Aligned
  stacks use [output panel, expert, input, 16] so the gate, up and down
  kernels read neighboring depth rows from the same panel. Vector and
  tiled products share the allocation. Gate, up and down must agree on
  storage precision across layers and layout within each layer.
* For BF16 attention weights use `moe.prefill_rows_with_attention_bf16`.
  Its final `experts_bf16` argument selects the expert storage budget.
  Upload Q, K, V and output with `resident.upload_projection_as_bf16`.
  All four projections across every layer must agree on precision.
  The vocabulary head can independently use the same upload function.
  The router, gains, activations and KV remain FP32. Keep the same
  rounded weights in the host fallback.
* The [projection kernels](../lib/runtime/tensor-moe-projection.metal)
  widen BF16 coefficients to FP32 on load. For fewer than eight rows a
  SIMD group computes eight outputs. Larger batches use 16 × 16 tiles.
  Attention and expert products share the 8 × 16 weight loader. It
  stages BF16 values in the unused half of the output scratch tile,
  leaving room for partial input rows. The trace reports `bf_attention`,
  `bf_experts` and `bf_head` separately.
* [Routing](../lib/runtime/tensor-moe.metal) keeps one ordered FP32 dot
  per expert. Each lane fetches four input values at once. A 32-lane
  SIMD group handles independent rows in power-of-two subgroups large
  enough for all experts. Padded columns cannot win and tail rows never
  read inputs or publish results. Each subgroup sums masses in expert
  order and selects the smaller ID on ties.
* [A serial Metal encoder](../lib/runtime/tensor-moe-encode.h) runs the
  stack in each command buffer. Small batches address both selected experts
  directly. Each SIMD group projects eight adjacent columns in two groups
  of four. It loads each input once per depth index and reuses it for both
  groups. Eight lanes evaluate the independent SwiGLU outputs. The
  down projection checks both expert outputs and their weighted sum before
  adding it to the pending residual. This saves one dispatch and a
  temporary FP32 write and read per output. At 32 or
  more rows and at least four rows per expert on average before routing,
  [bucket indices](../lib/runtime/tensor-moe-batch.metal) select active
  8 × 16 tiles. Empty tiles exit before reading weights. Q/K/V storage
  becomes expert scratch. One-row attention uses a SIMD reduction. Longer
  prompts use online attention when eligible.
* For a single row, the [split selector](../lib/runtime/tensor-block-split.h)
  can pair adjacent 48-wide query heads sharing a KV head. It requires
  an even query-to-KV ratio and at least 16 positions per stripe (512
  visible tokens). Both heads consume each KV load, keeping separate
  dot products, maxima and online softmax sums. The scan masks the final
  16 features of the second 32-wide tile. The merge preserves the original
  32-stripe reduction order. The partials use the V slot after RoPE and
  before routing, costing `heads × 32 × 50 × 4` bytes across all layers.
  Traces show `kv_group=2 stripes=32`. A missing pipeline, unsuitable
  SIMD width, insufficient threads or tight staging budget retains
  [ordinary vector attention](../evals/mainline/tensor/resident_moe_gqa.tin).
* The optional head returns FP32 logits for one row or the greedy ID for
  the last row of a chunk. Publish results only after command completion
  and numerical checks. Only the
  prefix preceding the attempted append is committed on failure. Retry
  over the pending suffix or copy the prefix once for host continuation.
  The [regression test](../evals/mainline/tensor/resident_moe.tin) exercises
  recovery, alias rejection, routing and resource limits.

## Milestone 4 — batched rows and GPU execution (P2)

### Strided prompt batches

Import `std/tensor/batch` for `rms_norm_into`, `softmax_into`,
`swiglu_into` and `rope_into`. Inputs are borrowed FP32 views and the
last argument is a mutable view of the same shape. Gain is a slice of
one row. SwiGLU takes a second view matching the gate. Partial overlap
is rejected before writing. Exact in-place operation is valid for a
data operand with matching stride. Keep gain and rotation tables disjoint
from the output. Empty batches are valid. RMSNorm and softmax require
nonempty rows when the batch contains any rows.

```tin
import b "std/tensor/batch"

// One token per row. Rotate the last 32 of 96 features.
// cos and sin each have 16 columns and include absolute position start.
b.rope_into(x, cos, sin, start, 64, dst)!;
```

RoPE rotates two halves of length `cols(cos)` at the supplied feature
offset, copies all other features and reads table row `start + i`.
Both tables may have their own strides. Use the row offset of each chunk
in the original sequence. The CPU path partitions independent rows and
keeps each reduction in feature order. Small batches stay on the caller.

### Resident layers and pending cache rows

Use `std/tensor/resident` for the same four operations over contiguous
resident matrices. RMSNorm takes a one-row resident gain. Each operation
requires a distinct destination. Allocate the matrices once. `write_rows`
replaces whole rows at the given offset after checking capacity.
`attention` accepts one layer of query, key and value matrices. K and V
have matching capacity and may share a single matrix. The scratch matrix
needs at least `min(2, query_rows) × heads × (start + query_rows)`
FP32 elements. Its contents are unspecified after use.

```tin
import r "std/tensor/resident"

// start is the committed token count. q holds only this chunk.
r.write_rows(&!keys, start, pending_keys)!;
r.write_rows(&!values, start, pending_values)!;
r.attention(shape, start, &q, &keys, &values, &!scores, &!out)!;
```

Query i sees positions through `start + i` inclusive. Later cache rows
are ignored, including stale data after a failed attempt. The decoder
advances the position only after all layers succeed. On failure reuse
the same start and overwrite the pending rows. No runtime operation
maintains a second position counter. Calls are synchronous. The resident
lock protects handles through completion. Use `download` at a host
observation point. A later CPU operation can read the same matrices.

### Resident BF16 feed-forward blocks

`std/tensor/resident` can keep three packed projections and both FP32
endpoints alive across calls. Upload snapshots the original depth-major
BF16 groups, including lane padding. The source can be modified or released
after upload. Each handle releases its resident allocation on drop.

```tin
import r "std/tensor/resident"

// x and out are resident FP32 matrices. Layer weights are packed.BFloatWeights.
gate := r.upload_bf16(&layer.gate)!;
up := r.upload_bf16(&layer.up)!;
down := r.upload_bf16(&layer.down)!;
r.swiglu_bf16(&x, &gate, &up, &down, &!out)!;
```

For X[M,K], gate and up [K,H] and down [H,N], the result is
`(silu(X × gate) .* (X × up)) × down` with shape [M,N]. All dimensions
must be positive. Products widen BF16 and accumulate FP32 in increasing
depth order. X and out must be distinct. Output is published only after
the final operation succeeds.

Use `r.plan_swiglu_bf16(M, K, H, N)` to decide whether to prepare optional
resident copies. The standard selector applies its existing GPU work
threshold to the full chain of M × H × (2K + N) MACs, with individual
span checks. This estimate does not reserve memory. Execution checks the
current thread policy, shapes, bindings, staging budget and numerical
eligibility again. `std/tensor/config.batching(false)` disables automatic
grouping. Individual products still use ordinary dispatch.

Metal encodes gate, up, SwiGLU and down in one command buffer. No host
readback occurs between operations. The staging pool provides three
M × H FP32 buffers and a pending M × N result plus a status word.
The host checks completion and range rejection before copying the
result to the resident output. An automatic rejection retries separate
operations using two M × H FP32 temporaries charged to the resident
budget. Insufficient scratch returns `OutOfMemory`. Strict GPU rejection
returns `BackendUnavailable` and leaves the previous output intact.

[SmolLM2 measurements and reproduction](../examples/llm/PERFORMANCE.md#resident-bf16)
include the unmasked selector and a comparison with SME2 masked.

### Resident decoder stacks

Use `std/tensor/resident.plan_blocks(rows, width, hidden, heads, kv, capacity)`
before preparing a dense, pre-norm stack. For planning, pass the known
prompt length as the reuse horizon. Each block has seven packed BF16
projections, two FP32 gains and two mutable cache matrices (FP32 by default). The
per-head width must be even and query heads must divide into equal KV
groups. All layers share the same dimensions. See the [example owner and
migration logic](../lib/std/llm/blocks.tin).

For a new fast stack, call
`prefill_rows(prompt, width, hidden, heads, kv, capacity, layers)` in
`std/tensor/resident`. Supply the actual prompt length and the full KV
capacity, including space for generation. Zero declines resident prefill.
The estimate includes padded BF16 snapshots, gains, KV caches, activation
and angle buffers, existing resident usage and the staging budget. A
32 MiB staging target bounds growth when the configured budget is larger.
The target is a planning heuristic and does not change allocation limits.
The estimate assumes online attention for supported widths. Execution
rechecks the actual pipelines and storage, including ordered score scratch
if online attention is unavailable.

The planner rounds the maximum chunk down to a power of two, then balances
complete 32-row projection tiles across chunks. Prompts up to 256 rows
stay whole if they fit. For example, a 1537-token prompt with room for
1024 rows uses two 768-row chunks and one ordinary step. The example
prepares the resident stack before expanding its host scratch. If planning
or preparation fails it retains the bounded host batch size.

The single-block planner counts all seven projections in one layer.
It checks the vector CPU crossover per chunk and the available CPU
crossover across complete chunks. A fast stack can also qualify as a
unit when it meets the [resident decode](#single-token-continuation)
shape and weight requirements. A cold plan multiplies the projection MACs
per row by the layer count and reserved rows. Supply the expected request
length as capacity when possible. Over-reserving a cache can overestimate
reuse. A stack with retained weights skips this cold crossover. Short
prompts budget ordered attention scores even when capacity exceeds 32.
Execution rechecks the actual cache capacity, policy,
bindings, staging budget and operand ranges. Disabling batching or masking
the GPU excludes this automatic path. No device names enter the decision.

`blocks(layers, x, cos, sin, start, rows, heads, kv, epsilon)` transforms
the first active rows of x. Angle tables start at row zero. Each layer
encodes RMSNorm, Q/K/V, split-half rotation with KV append, grouped causal
attention, output projection and residual, then RMSNorm, SwiGLU projections
and residual. A single command buffer spans the supplied layers. Three
buffers alternate between attention and FFN intermediates. The fourth
holds the running residual, normalized rows, scores and status. The score
allocation is rows × heads × (start + rows) words, bounded by the staging
budget and reused across layers.

Within a stack, Metal groups query rows by shared KV head. A 32 × 32
score tile skips future key blocks. A 16 × 32 value tile shares the
common causal prefix, then completes each row separately. Both products
preserve FP32 FMA order. Each stage independently checks shape, alignment
and pipeline limits, retaining the general kernel for unsupported cases.
Softmax uses one SIMD group per row when the aligned row fits in a
quarter of device threadgroup memory. Larger rows reuse the global score
workspace. Both paths sum in position order and verify the estimated
normal quotient with an exact integer remainder before rounding. See
[GPU attention measurements](../examples/llm/PERFORMANCE.md#resident-gpu-attention).

### Fused online attention

`blocks_online` has the same arguments and transactional semantics as
`blocks`. It permits different FP32 rounding and approximate exponentials.
Use `blocks` when ordered reductions are required. Both use the same
automatic stack planner, policy, cache ownership and GPU budget.

For head widths 32, 64 and 128, the encoder considers fusion when a KV
head has at least eight queries and the chunk ends at position 32 or
later. It requires a working 32-lane SIMD matrix pipeline with sufficient
threadgroup memory. Other configurations keep the ordered kernels.
Binding traces distinguish `attention=ordered`, `attention=online` and
`attention=cooperative`.

#### Cooperative online attention

For fast dense prefill with compact BF16 storage or relaxed FP32 products, the
[cooperative kernel](../lib/runtime/tensor-block-coop.metal) takes priority
when the Metal 4 pipeline supports a 32-lane SIMD group, the head width is
64 and both the prefix and chunk lengths are multiples of 32. Otherwise
the existing online or ordered path remains available.

One SIMD group owns 16 consecutive queries of one head. It retains Q,
the running maximum, denominator and output in cooperative tensors.
For each 32-key tile it computes QKᵀ, masks future positions before the
row maximum, rescales prior sums and feeds unnormalized probabilities
directly into the accumulating product with V. With FP32 storage,
both products permit reduced input precision and KV stays FP32.

Compact prefill keeps Q, K and V in BF16. QKᵀ accumulates into FP32.
The BF16 product and the mixed FP32 × BF16 product can assign different
rows to the same lane. With strict products, each SIMD group stores its
16 × 32 scores in 2 KiB of private threadgroup memory and reloads them
in the layout used for softmax and PV. The probabilities, denominator
and output accumulation stay FP32. The final normalized result is
checked and rounded to BF16 once.

With [relaxed products](TENSOR-EXECUTION.md#resident-projection-precision),
compact attention can instead use the BF16 QK layout for row reductions
and pass probabilities directly to PV. Softmax and accumulation stay
in FP32. Only the probability input to PV may lose precision.
This eliminates both score barriers and the local score tile.
Dispatch checks the same Metal capabilities and alignment in both modes.
If neither relaxed pipeline is available, the encoder tries strict products.

The final tile can include masked rows within the current chunk. Alignment
keeps all loads within the active cache. An incompatible cooperative
layout rejects the submission before publication.

When multiple query heads share a KV head, the encoder considers staging
once the committed prefix plus half the incoming rows spans eight 32-key
tiles. It chooses the largest divisor of the query-to-KV head ratio that
fits the pipeline's thread and local storage limits at 64 threads per
head. Sharing requires at least two heads. The shared KV tile takes
16 KiB in FP32 or 8 KiB in BF16. Strict compact execution also reserves 4 KiB
per head for two score tiles. If no divisor fits, the encoder tries
the direct kernel. Short prefixes and single-head groups use it too.

Two SIMD groups per head handle adjacent 16-row halves of the same
32-row block. All groups in a threadgroup load one K tile and one V tile
together. They synchronize after loading and again before overwriting
the tiles. Both halves visit the same number of tiles. Each row still
applies its own causal mask. Q, scores, probabilities, running sums and
output accumulators stay private to each SIMD group.

For `attention=cooperative`, `kv_group` counts query heads per threadgroup
and `query_tile` counts rows per head (32 shared, 16 direct).
`online_kv_bytes` counts complete device-buffer loads once per threadgroup,
including masked tile elements. It excludes threadgroup reads, cache
effects and KV writes. For compact cooperative attention, `score_remap_bytes`
counts both the write and read of each FP32 tile in threadgroup memory.
Zero means a register handoff on this path. Projection counters, including
`relaxed_products`, exclude attention.
See [register handoff measurements](../examples/llm/PERFORMANCE.md#cooperative-fragment-reuse).
Earlier [compact measurements](../examples/llm/PERFORMANCE.md#cooperative-bf16-attention)
and [FP32 measurements](../examples/llm/PERFORMANCE.md#cooperative-kv-reuse)
cover the original layouts.

#### Shared online attention

One SIMD group visits 32 positions at a time for eight queries sharing a
KV head. Four lanes per query reduce the maximum and sum. When the maximum
increases, both the running denominator and weighted value sum are scaled
by exp(old maximum − new maximum). Division happens once at the end.
Masked positions and duplicates in a shifted final load contribute zero.
This replaces three dispatches with one and removes the global score
matrix from the staging request. See [timings and memory traffic](../examples/llm/PERFORMANCE.md#fused-online-attention).

### Shared KV tiles and matrix projections

When cooperative attention is inactive, both online stack APIs with
64-wide heads share a 32-position KV tile
once the average visible prefix reaches eight key tiles. Estimate visibility
from the committed prefix plus half the incoming chunk. For each KV head,
count the incoming rows times the number of query heads sharing that head.
Choose the largest supported tile that divides this count.

| Queries | SIMD groups | Threads | Threadgroup storage |
| ---: | ---: | ---: | ---: |
| 64 | 8 | 256 | 24 KiB |
| 32 | 4 | 128 | 20 KiB |

Shorter prefixes and incomplete tiles retain the eight-query kernel.
All variants preserve the same causal masks and online reductions.
`online_kv_bytes` counts complete 32-position K and V loads, including
masked elements, for the selected prefill grid. It excludes cache writes
and does not account for hardware cache hits.

`blocks_fast` takes the same arguments as `blocks_online` and also permits
SIMD matrix reductions for the seven projections. The portable 32 × 32 tile needs depth divisible by 16.
Two 32-lane SIMD groups share 4 KiB of local storage. BF16 weights widen
to FP32 and activations stay FP32. Other shapes and unavailable pipelines
use the existing BF16 product. `blocks` and `blocks_online` retain ordered
projection arithmetic.

The [projection selector](../lib/runtime/tensor-block-projection.h) and
[snapshot layout](../lib/runtime/tensor-panels.h) share a shape check.
Metal Performance Primitives require a depth divisible by 32 and complete
64-column tiles. With FP32 activations, two SIMD groups share a 32 × 64
tile. Require at least two row tiles and 32 tiles in total. This exposes
more independent work on narrow products and handles an odd number of
32-row tiles. Standalone compact BF16 products keep four SIMD groups per
64 × 64 tile. Fused products with either activation type use the
32-row eligibility check. For compact QKV and residual projections
the runtime prefers a single SIMD group per 32 × 64 tile when the
grid has at least 256 tiles. Smaller grids use two groups per tile to
expose more parallel work. Both variants keep the same operand layout.
Compact rotary updates process four split pairs together, retaining
the two BF16 rounding boundaries and component checks.
Execution checks shader availability, Metal 4 support, SIMD width, thread
count and local storage before selecting the cooperative pipeline.

The default FP32 pipeline disables relaxed products. The
[thread precision setting](TENSOR-EXECUTION.md#resident-projection-precision)
can permit reduced input precision on eligible FP32 cooperative products,
including fused operations. Accumulation and cache storage remain FP32.
Pipeline caches distinguish the arithmetic modes and use the same weight
snapshot. A caller changing modes mid-session retains any previous KV
rounding. Start a fresh session to compare the modes on the same prompt.

Binding traces report `wide_products` for 64-column tiles,
`tensor_products` for cooperative products and `relaxed_products` for
products using the relaxed pipeline. A request for relaxed arithmetic
can still run entirely with ordinary arithmetic.

With 64-wide heads and linear weight snapshots the
[joined QKV kernel](../lib/runtime/tensor-block-qkv.metal) runs a single
grid over independent BF16 weights. Each 32 × 64 tile owns one complete
head. Q and K exchange rotary halves through threadgroup memory. K and V
go directly into pending cache rows, with V unrotated. No extra joined
weight allocation is needed. The cache prefix stays untouched on failure.

The [paired projection](../lib/runtime/tensor-block-ops.metal) computes
gate and up together, validates both and stores only the SwiGLU output.
Strict FP32 uses 32 × 32 tiles. Relaxed FP32 and compact BF16 prefer
64 × 32 tiles when the entire grid has complete 64-row tiles and the
pipeline is available. This halves the number of groups reading each
weight tile. The 32 × 32 variant handles other eligible grids.
For compact grids with at least as many rows as input channels, a
64 × 32 workgroup can split into two independent 32 × 32 products.
Each SIMD group loads a 32-wide input fragment once per depth step and
uses it for both gate and up, keeping two FP32 accumulators live. The
existing depth alignment guarantees complete fragments. Smaller grids
keep the cooperative product across both groups for weight reuse.
The encoder checks both layouts in every layer before reducing the first
two scratch buffers to the attention width. A mixed stack retains full
scratch and separate gate and up projections.

Compact paired projections that reuse the input can also share SiLU
values across rows and layers. Once the stack has at least four
outputs per table entry on average, a GPU dispatch evaluates SiLU
for the BF16 gate domain. A 65,536-entry FP32 table follows the larger
of the V and hidden scratch regions. The lookup uses the rounded gate
bits. The up product, rounding, validation and rejection rules are
unchanged. The table lasts one submission. Missing pipelines and tight
staging budgets retain inline evaluation.

The encoder can add the attention or feed-forward projection directly
to the FP32 residual. With compact intermediates, the kernel rounds the
projected update to BF16 and widens it before addition. Similarly, the
paired kernel rounds both projections before SwiGLU and rounds its
output. Q and K round before and after rotation, V only once. The fused
kernels check the same intermediate values as separate dispatches.
Only FP32 activations support fusing the up projection with a previously
materialized gate. Missing pipelines, panel weights and unsupported
shapes retain separate operations.

Binding traces report `single_projections` for QKV and residual dispatches
using one SIMD group per output tile. `silu_read_bytes` counts a four-byte
read per table lookup. A nonzero count implies one extra dispatch and a
256 KiB table write. These are logical accesses, excluding cache effects.
See [projection throughput](../examples/llm/PERFORMANCE.md#compact-projection-throughput).

Binding traces count fused dispatches in `qkv_fusions`, `gate_pairs`
and `epilogues`. The field `pair_rows` reports the paired tile height
or zero for separate projections. `matrix_products` counts the original
products. `avoided_bytes` estimates eliminated intermediate writes and
reads at two bytes per compact element or four bytes per FP32 element.
It excludes weight reuse and hardware cache effects. A separate counter,
`pair_input_saved_bytes`, counts one skipped read of the activation matrix
per paired column tile. The independent groups can reread weights, so
this counter alone cannot predict total traffic or latency.
See [projection benchmarks](../examples/llm/PERFORMANCE.md#projection-fusion-and-bf16-intermediates).

#### Single-token continuation

After a nonempty prefix, `blocks_fast` and `blocks_bf16` can append a
single row using their respective FP32 and BF16 caches. The decision
is independent of the prefill
crossover. Automatic selection requires GPU access, batching enabled,
at least 1 MiB of BF16 projections per layer and 128 MiB across the
stack. These are scheduling heuristics. The hidden width must be a
multiple of 32 and the head width 32, 64 or 128. The selector checks the
actual pipeline SIMD width, thread count and local storage limits.
An unavailable pipeline declines the step before publication.

[Grouped attention](../lib/runtime/tensor-block-split.h) checks each
draw in a continuation window. With FP32 KV, an even query-to-KV ratio
and 256–511 visible positions, two queries can share one KV scan and
merge 32 stripes within one threadgroup. Width 48 uses 12,800 bytes
of local scratch. Width 64 uses 16,896 bytes and requires at least
eight query pairs. The pipeline must support a 32-lane SIMD group,
256 threads and the required local storage. Longer prefixes can still
use split scans. Other shapes keep the existing vector or split path.
The trace counts local draws in `local_group_steps`.

In the [grouped scan](../lib/runtime/tensor-block-shared-vector.metal)
the greater of the running peak and current score receives unit weight.
One exponential of the negative absolute difference supplies the other
weight. The first finite score rescales the empty accumulator by zero.
The split merge retains one, two or four stripe peaks per lane across
the SIMD maximum and reuses them when rescaling partials. The 32, 64 and
128 stripe variants keep the same reduction order and scratch layout.
A request with an unsupported stripe count is rejected before publication.

Use `resident.upload_block_bf16(weights, rows, compact)` for an immutable
decoder body projection. Pass the planned prefill rows and activation
precision as hints. The runtime packs eligible weights into consecutive
16-column panels of depth rows at upload, without a second matrix.
Unaligned or single-panel widths and a zero row hint retain depth-major
order. For eligible FP32 activation grids the snapshot planner chooses
linear storage from 256 rectangular output tiles in strict mode or 32
tiles in relaxed mode. Narrow projections can keep a linear snapshot at
the lower threshold when the grid has at least as many rows as depth
terms and a square query projection of that depth qualifies for strict
linear storage. This lets K and V join Q. The higher strict threshold preserves contiguous
weight reads during subsequent single-token GEMV when the prefill savings
are small. Compact cooperative shapes keep linear storage. Set precision
before uploading to select the intended layout. The shared handle records
the layout for every subsequent session. If a later prompt is larger, a panel snapshot uses
the portable tile or ordered product instead of the cooperative kernel.
Use `resident.upload_bf16` for standalone SwiGLU and tied vocabulary
weights. Those operations reject body panels.

The [GEMV kernel](../lib/runtime/tensor-block-gemv.metal) distributes
depth among 32 lanes for 16 adjacent outputs and reduces in FP32.
Each lane reads two aligned 16-byte vectors per depth index, expanding
eight BF16 weights from each. Two-way loop unrolling exposes independent
loads while keeping the per-lane FMA and SIMD reduction order. The
same weights also serve prefill. With a panel, adjacent lanes read
32 bytes apart regardless of the full output width.
Q/K/V share one dispatch, as do gate and up. Neither needs a joined
weight copy. Independent lanes validate and store the reduced outputs.
The attention output and down projections add directly to the pending
residual. They check the projected value before addition and preserve
intermediate BF16 rounding in compact mode. The down projection checks the SwiGLU input magnitude
against the smallest nonzero BF16 weight exponent recorded during upload.
For unbiased exponents a and b, the smallest product grid is
2^(a+b−30). Requiring a+b ≥ −96 keeps that grid normal in FP32.

[Vector attention](../lib/runtime/tensor-block-vector.metal) assigns
a threadgroup to each query head. Teams of eight lanes process 32
interleaved ranges of positions and merge online softmax partials in
local memory. Query heads share storage but issue independent KV loads.
A single serial encoder covers nine dispatches per layer. Binding
traces identify this path with `rows=1 attention=vector` and
`query_tile=1`. Upload and read only the active row. On rejection, copy
the prefix preceding the failed position for host retry. Compact steps
report `compact=1` and keep KV packed across submissions. Only a host
handoff widens that prefix.

For at least 1,024 visible positions and width 64, the
[split selector](../lib/runtime/tensor-block-split.h) tries groups of four,
three or two queries that divide the query-to-KV ratio. Compact execution
supports all three and FP32 currently enables groups of three. The
[scan](../lib/runtime/tensor-block-shared-vector.metal) loads a key and
value once per group, keeping separate online accumulators per query.
It partitions positions into 128 stripes for compact groups of three or
four and 64 otherwise. The merge rescales partial sums to the common
maximum, then normalizes. This changes reduction order. Scratch in the
former V buffer costs `4 × heads × stripes × (width + 2)` bytes and is
reused by every layer. Unsupported pipelines or insufficient staging space
leave the original vector path available. Traces report `kv_group` and
`stripes`. Split execution adds one dispatch per layer.

`blocks_logits` extends either fast step with FP32 final RMSNorm and an
[ordered vocabulary projection](../lib/runtime/tensor-block-head.metal).
Pass a resident 1 × width gain, a packed BF16 weight and an exact-length
mutable FP32 output. Automatic selection requires at least 4,096 outputs
and all paths require a multiple of four. Each thread computes four
adjacent logits with increasing-depth FP32 FMA. The result reuses Q
storage. Two extra dispatches share the existing completion fence.
Only success publishes the activation and copies `head_bytes` to the
caller. A rejected step can retry from the same committed prefix.
See [session recovery](SMOLLM2.md#execution-and-recovery).

Host attention uses four-lane exponentials with ordered probability
sums on eligible SIMD tiles. SME2 reuses a transposed score vector for
two adjacent value stripes. Host SwiGLU uses the same exponential kernel
with scalar tails. Scalar policy retains scalar arithmetic.

#### Optional BF16 intermediate storage

Use `prefill_rows_bf16` with the same arguments as `prefill_rows`. Allocate
both caches with `zeros_bf16_cache(capacity, kv * head_width)` and call
`blocks_bf16` with the same arguments as `blocks_fast`. Only this entry
point permits rounding intermediate activations and KV to BF16. Inputs,
residuals, gains, angle tables, reductions and published rows remain FP32.
The shaders check each output before rounding to nearest, ties to even.
The resulting logits and sampled tokens can change.

Compact prefill needs complete 32-row tiles. Both prefill and single-row
continuations need hidden width divisible by 32 and online attention
with head width 32, 64 or 128. In decode, the grouped GEMV and vector
attention kernels widen BF16 operands on load, accumulate in FP32 and
round output activations to BF16. Pipeline caches distinguish precision
and head width. The residual and the host input and output remain FP32.

For prefill, cooperative products
can use smaller grids with BF16 inputs. If unavailable, portable SIMD
groups use a 64 × 64 tile for at least 64 complete tiles with 256 available
threads and 16 KiB of local memory, or the 32 × 32 tile otherwise. Missing
required kernels decline the run. Neither precision forces GPU selection.

Cache handles expose logical dimensions. The resident budget charges
two bytes per value. Ordinary matrix operations and mixed cache types
are rejected. `read_rows_into` widens committed BF16 values to FP32.
The compact planner halves the scratch charged for intermediate
activations and retains the full FP32 residual and status word.

The caller publishes the new logical position only on success. Failure
leaves x and cache rows before start unchanged. Pending rows are unspecified.
On a declined plan or failed submission, the example uses ordinary tensor
operations. A session leaving the GPU path copies only committed rows via
`read_rows_into` and releases its stack. Offsets are in destination elements.

[RMSNorm](../lib/runtime/tensor-block-norm.metal) forms a parallel integer
sum of aligned squares for widths up to 65,536. An FP32 quotient proposes
a significand. An integer residual corrects the estimate and checks whether
the whole error interval rounds to that value. At a power of two the lower
neighbor is closer, so the check uses a quarter step. Midpoints, ambiguous
intervals and larger widths retain ordered binary64 significand arithmetic.
Both paths implement the same rounding contract.

For FP32 prefill rows and single rows of either format, at widths of
128–1,024 values, the
[parallel kernel](../lib/runtime/tensor-block-norm-parallel.metal) uses
four 32-lane SIMD groups when the pipeline supports them. Each lane
retains up to eight validated inputs. The groups share the peak exponent
and four 16-bit limb sums. One thread verifies the mean, replays an
ambiguous row in order if needed, and publishes the scale to all groups.
Compact multi-row batches and unsupported shapes keep the single-group kernel.

When an FP32 projection still needs a separate residual addition during
prefill, the encoder keeps its update in scratch until the next RMSNorm.
The fused kernel writes the updated residual and normalizes from the same
validated register values. A device-memory barrier makes every lane’s
updated value visible to the ordered fallback. The final residual is
materialized separately because the vocabulary head consumes just one
row. Each `norm_fusions` event removes one dispatch and one full residual
row set from the logical read count in `avoided_bytes`.

Both activation formats use a hardware estimate for the positive square
root. For scaled integer radicand `m`, the corrected candidate `q` must
satisfy `q² − q < m ≤ q² + q`. Otherwise the kernel computes the integer
root directly. The reciprocal and top-two router divisions use the exact
remainder check already used by SwiGLU. Router masses are bounded below
by exp(−55) and at most 32 contribute to the sum. Both probability
normalizations stay in the normal range. The ordered router sum and tie
policy are unchanged.

Attention scales probabilities by a power of two to keep tiny values normal
on Metal. Unsafe intermediates reject the submission. The existing row
RMSNorm contract is unchanged. See [measurements and verification](../examples/llm/PERFORMANCE.md#resident-decoder-blocks).

### Scheduling and fusion

Automatic row execution uses the host. The standalone resident attention API
uses the existing CPU selector, including SME2 where eligible. These
were faster than forced Metal at the measured full model shapes. The
scalar policy serializes the row loop. The other CPU policies share
the host row kernel. A strict GPU request selects the precompiled
Metal implementation. Use the existing `std/tensor/config` policy and
budgets. No new switches are needed.

Standalone resident GPU attention encodes score, normalization and value passes
for successive pairs of queries in one submission. Each head processes
independent exponentials and divisions in parallel and sums probabilities
in position order. Scaling rounds before subtraction.

Metal SwiGLU rounds the magnitude of the signed SiLU quotient using the
same remainder check as ordered block attention. It preserves signed zero,
restores the sign after rounding and falls back to integer division if necessary.
The fused SwiGLU kernel avoids a separate SiLU matrix. A guarded GPU copy publishes each
resident result only if numerical validation succeeded. The CPU waits
for completion and checks the status word before returning. No host KV
copy or host normalization is needed between passes.

Resident matrices, including reusable scores, count against the resident
budget. Staging holds one complete pending output plus a four-byte status
word. Batched host views on GPU additionally stage their active inputs.
Budget or numerical rejection under forced GPU returns
`BackendUnavailable` without publishing a result. The Metal path uses
the conservative FP32 staging range. RMSNorm also requires positive
in-range epsilon. Softmax rejects shifts below −55 and attention rejects
probabilities below 2⁻⁴⁰. SwiGLU rejects gate inputs below −55. These
checks protect the ordered result on hardware that flushes subnormals.
Retry under a CPU policy if a wider numerical range is required.

See the [row, attention and fusion measurements](../benchmarks/tensor/ROWS.md)
for all seven policies, including setup costs and the release binary sizes.

### Acceptance across milestones

Use the real dimensions of all three models, cover all seven capability
policies and test matching programmatic controls. Report initialization,
first call, repeated latency, peak and retained memory and release binary
size. Separate kernel timings from checkpoint loading and complete inference.
Preserve the ordered FP32 default and retain optimizations only when gains
exceed run-to-run variability.
For full decoder startup, time checkpoint mapping, weight packing and
time to first logits separately. Include any retained tied embedding in
peak and retained memory.

## Request and session workspace lifetimes

Each generation enters a lexical arena for request temporaries. The
caller owns the result tokens. The [session](../lib/std/llm/session.tin)
owns its caches and releases heap-backed buffers on exit, including on
failure. The model keeps immutable weight snapshots and one slot each
for input rows, cosine, sine and logits. KV and history stay private.

[`std/tensor/workspace`](../lib/std/tensor/workspace.tin) checks out
an exact-length FP32 vector by exchanging owners. A hit preserves
contents, so the operation must write the active region before reading
it. A miss allocates a replacement on the heap before releasing the old
slot. On failure the previous slot remains valid. Return the buffer after
the last synchronous use. Session shape limits bound retained bytes.
Changing lengths can cause reallocation. There is no global host pool.

Dense and routed stacks allocate host-only caches and activations on
first CPU use. Hybrid stacks also defer DeltaNet state. A rejected
append recovers the committed prefix before executing the same rows
on the host. Setup returns allocation errors. A later out-of-memory
failure during an infallible step panics. Mixed-stream prefill needs a
host cache for decode, but only the remaining batch determines host
activation capacity. A declined stream prefill reopens the session at
the original batch size. See [measurements](../examples/llm/PERFORMANCE.md#request-scoped-decoder-memory).

## Working sets and transactional reuse

Metal dispatches in a serial encoder can reuse an operand after its final
reader. In-place kernels first load every input for the element they own.
Status, committed inputs and pending outputs have separate lifetimes.

- Paired dense prefill writes attention over expired normalization rows.
  K needs only the KV width. Separate gate and up products keep the
  larger slot. Tiled routed stacks place normalized rows in the unused
  half of the expert pair buffer, then use expired hidden storage for
  the output head. K and V share a slot when both projections fit.
- Hybrid prefill normalizes queries in the interleaved query/gate table.
  Online attention skips the gates and writes over the raw K projection.
  Decode reuses the query plane after partial attention. SwiGLU replaces
  gate values. A projected DeltaNet scan can overwrite raw QKV after
  convolution except the last three rows needed for history. The
  singleton kernel only materializes Z alongside scan input and output.
- Stream prefill shares the input embedding slot with intermediate
  results. The low-rank projection survives in the high slot's tail
  until the second query projection consumes it.

[Hybrid transactions](../lib/runtime/tensor-hybrid-encode.h) exchange
committed and candidate recurrent state and history after successful
completion. The GPU lock serializes access to one spare set keyed by
scan count and key/value head counts. Only fully overwritten exact-size
Metal buffers qualify. Page-backed bindings stay with their page owner.
Checkout removes the idle staging charge before reserving candidate
space. Failure drops the candidates. A successful swap keeps displaced
buffers charged to staging until reuse, budget eviction or trim.
The trace counter `state_reused_bytes` reports avoided allocation volume.

[SME2 grouped attention](../lib/runtime/tensor-attention-tiles.h) uses
one FP32 ZA tile to transpose scores and up to three to accumulate
contiguous value stripes. With streaming width W, use three stripes
only if ceil(head width / 3W) is smaller than ceil(head width / 2W).
Causal masking and position order stay unchanged. See the
[measurements](../examples/llm/PERFORMANCE.md#gpu-scratch-reuse-and-attention-tiling).

## Adaptive staging retention

Use a tensor request scope around prefill and generation. Measure each
shared Metal slot's largest successful reservation across the entire
request. Overlapping or nested scopes count as one workload. Keep a
large slot through a single small request. After two consecutive
requests needing at most half its capacity, release it without copying
or allocating a replacement. Allocate on demand at the next use.
Retire a recurrent spare after two requests without hybrid reuse.

Account only idle scratch under the GPU lock. Preserve resident state,
peak counters, pending output charges and existing budget enforcement.
Explicit preparation counts as demand. Keep explicit trim immediate.
Validate repeated, alternating and sustained smaller requests, including
the first request after eviction.

See the [request API](TENSOR-EXECUTION.md) and
[mixed-length results](../examples/llm/PERFORMANCE.md#adaptive-scratch-retention).
