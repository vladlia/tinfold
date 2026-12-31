<a id="specialized-constructs"></a>
# Specialized Language Constructs

<a id="simd"></a>
## SIMD Vectors (`std:simd`)

Tinfold exposes portable SIMD vector operations in [`lib/std/simd.tin`](../../lib/std/simd.tin) over `@simd_*` intrinsics, lowering to NEON on `macos-arm64` and AVX2/SSE on `linux-x64`. See [SIMD and tensor kernels](../SIMD.md).

<a id="tensor-comprehensions"></a>
## Tensor Comprehensions

> **Status:** Partly implemented. See [Tensor comprehensions](../TENSOR.md) and [CPU and GPU execution](../TENSOR-EXECUTION.md).

Fused `tensor` comprehensions express schedule-invariant FP32 matrix and elementwise operations over `View2`, `MutView2`, and `Mat` in `libs/ml/`.

<a id="relational-dataflow"></a>
## Relational Dataflow (`flow`)

> **Status:** Experimental (`libs/data/`, gated by `@has_feature("flow")`). See [Relational dataflow](../FLOW.md).

`type Name flow` declares stratified relational rules, recursive fixpoints, queries, and snapshot deltas directly in the language.
