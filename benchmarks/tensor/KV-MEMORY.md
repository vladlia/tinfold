# Quantized Qwen KV measurements

## Release comparison

Qwen3.5-0.8B-4bit on a 32 GiB Apple Silicon Mac. The reference checkout
was `80f5b971`. Both builds used the same release compiler and driver.
Each process warmed up with 256 prompt tokens and four decode steps.
The table reports medians of four measurements per row, with the build
order reversed on the second pass. Each measurement used a fresh session,
fixed prompt IDs, 64 teacher-forced decode steps with logits, one checkpoint
save and one restore. Timing excludes model loading and tokenization.
Restore targets the same session to isolate checkpoint work.

| Prompt | KV | Prefill tok/s | Decode tok/s | Save ms | Restore ms | Live MiB | Added by save MiB |
|---:|---|---:|---:|---:|---:|---:|---:|
| 512 | Contiguous BF16 | 5239.84 | 146.45 | 1.696 | 0.587 | 460.08 | 26.44 |
| 512 | Paged BF16 | 5217.91 | 168.65 | 0.775 | 0.377 | 477.34 | 19.69 |
| 512 | Paged Q8 | 5225.26 | 149.34 | 0.826 | 0.442 | 465.71 | 19.69 |
| 4096 | Contiguous BF16 | 3999.97 | 48.71 | 5.234 | 2.575 | 502.08 | 68.44 |
| 4096 | Paged BF16 | 4007.87 | 76.61 | 0.754 | 0.389 | 525.34 | 19.72 |
| 4096 | Paged Q8 | 4056.43 | 53.07 | 0.754 | 0.372 | 490.46 | 19.72 |
| 8192 | Contiguous BF16 | 3099.64 | 27.21 | 13.476 | 3.091 | 550.08 | 116.44 |
| 8192 | Paged BF16 | 3129.65 | 46.18 | 1.034 | 0.636 | 573.34 | 19.75 |
| 8192 | Paged Q8 | 3180.51 | 29.73 | 0.946 | 0.391 | 515.21 | 19.75 |

Live bytes are the runtime resident counter before save, including weights
and scratch. Slab rounding can increase live memory for short sequences or
after crossing a slab boundary. The checkpoint column is the additional
charge while the source session remains open. The prefix budget also
counts blocks retained exclusively by checkpoints after session close.

The scalar kernel groups eight dot products per pair of threadgroup
barriers. Each SIMD group finishes two reductions. Softmax still consumes
scores in token order. Separate Metal function constants specialize the
readers for BF16, F32 and Q8. The BF16 and F32 verification driver matched
the contiguous build on 24 full logit vectors, including checkpoint restores.

## 27B memory and preliminary timing

For Qwen3.5-27B-4bit with BF16 KV, two 262,144-capacity sessions each
prefilled 256 tokens. After weights, the first session added 216.85 MiB
and the first prefill added 102.66 MiB. The second session and prefill
together added 152.85 MiB. These measurements cover admission and scratch
reuse, not generation at 262,144 tokens.

Earlier 27B builds measured the following wall times before the final
eight-score and format specialization changes. The 512 rows are medians
of three runs. The 4096 rows are single observations using the original
contiguous and four-score paged kernels. All used 32 decode steps.
System memory pressure affected the longer measurements. A baseline repeat
stalled and the final 27B rerun was stopped under pressure. These rows
cannot establish a speedup for the final 27B build.

| Prompt | KV | Prefill ms | Decode ms | Save ms | Restore ms | Added by save MiB |
|---:|---|---:|---:|---:|---:|---:|
| 512 | Contiguous BF16 | 2800 | 5078 | 48.90 | 5.86 | 185.50 |
| 512 | Paged BF16 | 2890 | 4931 | 20.79 | 5.20 | 151.50 |
| 4096 | Contiguous BF16 | 25675 | 6376 | 187.18 | 33.21 | 409.50 |
| 4096 | Paged BF16 | 26591 | 6280 | 246.04 | 12.19 | 151.53 |

Q8 remains experimental. These timings and writer tests do not establish
long-context perplexity, retrieval or coding quality. See the
[quality gates](../../docs/KV-CACHE-MEMORY.md).

## Reproduction

Use two compiler binaries located in their respective checkouts so each
build resolves its own standard library and runtime. Set `BASE` to the
reference compiler and `MODEL` to the local 0.8B 4-bit checkpoint.

```sh
scripts/test-kv-memory.sh
python3 benchmarks/tensor/kv_compare.py "$MODEL" "$BASE" --lengths 512 4096 8192 --q8
"$BASE" build --release -o build/old-verify benchmarks/tensor/kv_verify.tin
build/release2/tinfold build --release -o build/new-verify benchmarks/tensor/kv_verify.tin
build/old-verify "$MODEL" > build/reference.bin
MTL_DEBUG_LAYER=1 build/new-verify "$MODEL" > build/paged.bin
cmp build/reference.bin build/paged.bin
build/release2/tinfold build --release -o build/kv-oom benchmarks/tensor/kv_oom.tin
MTL_DEBUG_LAYER=1 build/kv-oom "$MODEL"
```
