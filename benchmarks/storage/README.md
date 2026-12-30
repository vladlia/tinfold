# Storage and decode measurements

For native Qwen4 with DFlash2 see [the native benchmark](NATIVE-QWEN4.md).
Apple M5, 32 GiB. Run from the worktree root, one decoder at a time.

## Native tinllm

```sh
model=../hf-models/mlx-community/Qwen3.5-27B-4bit
build/tinfold build --release -o build/tinllm tools/tinllm/main.tin
build/tinfold build --release -o build/storage-warm benchmarks/storage/warm.tin
for tier in gpu disk; do
  TINLLM_PLACE=embed=$tier /usr/bin/time -l build/storage-warm "$model" >build/$tier.ids 2>build/$tier.log
done
cmp build/gpu.ids build/disk.ids
```

Each trial starts with fresh KV state and the same 64 input IDs and runs 32
greedy steps. All five sequences matched. Medians exclude the first trial.
The native runner uses BF16 KV. The startup counts cover selected payloads,
excluding headers. RSS is the peak reported by macOS. Metal allocations
are tracked separately and can exceed process RSS.

| Input embedding | Resident payload read (B) | Owned (B) | Peak RSS (B) | Prefill ms | Decode tokens/s |
|---|---:|---:|---:|---:|---:|
| GPU | 15,132,806,656 | 15,138,093,056 | 6,715,588,608 | 361.08 | 7.48 |
| Disk | 14,417,645,056 | 14,422,931,456 | 8,700,854,272 | 343.19 | 7.86 |

The difference in owned bytes was 682.03 MiB. The wall-clock sample is small.
