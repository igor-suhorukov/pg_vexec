# Keep expensive trajectories within the default memory budget

With `work_mem = '4MB'`, the first geography trajectory cache filled with small inline values before it encountered the largest trajectories. Cached projections of on-disk TOAST values now take precedence. Reusing one of these paths avoids fetching and detoasting the temporal point as well as projecting it. Retained entries are charged against the cache budget based on their allocation sizes.

| Query | `work_mem` | First cache median | TOAST-priority median | Median paired change |
|---|---:|---:|---:|---:|
| Scalar, `auto` | 4 MB | 3,236.11 ms | 2,379.14 ms | −25.64% |
| Scalar, `auto` | 32 MB | 1,992.53 ms | 2,012.64 ms | +0.80% |
| Scalar, `force` | 4 MB | 3,156.20 ms | 2,363.27 ms | −25.22% |
| Reverse-operand lateral join, `auto` | 4 MB | 4,913.87 ms | 3,568.33 ms | −27.38% |

This independent comparison used the same five alternating pairs and two warmup pairs as the [projection experiment](geography-projection.md). Compare each row within its own timing round. All nearest-neighbor distance arrays matched at full precision. In the scalar 4 MB case, the cache reported 58,688 reuses and 4,194,208 charged bytes.

[Raw paired timings](toast-priority-times.csv)
