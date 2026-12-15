# Reuse trajectories during exact index ordering rechecks

The algorithm catalog describes MobilityDB's STBox index pruning and Sedona's exact KNN refinement after spatial candidate selection. MobilityDB's GiST and SP-GiST indexes provide ordering bounds and PostgreSQL rechecks the exact geography distances. The executor now shares trajectory projections in those recheck expressions. PostgreSQL keeps control of candidate selection, exact reordering, and the final limit.

| Index and mode | `work_mem` | Before median | With recheck reuse | Median paired change |
|---|---:|---:|---:|---:|
| GiST, `auto` | 4 MB | 2,631.64 ms | 1,804.59 ms | −31.56% |
| SP-GiST quadtree, `auto` | 4 MB | 4,089.63 ms | 2,677.71 ms | −30.92% |
| GiST, `auto` | 32 MB | 4,963.27 ms | 3,388.79 ms | −32.22% |
| GiST, `force` | 4 MB | 3,059.54 ms | 1,993.23 ms | −29.11% |

Each comparison starts with the [TOAST-priority cache](toasted-trajectories.md) and changes only whether the executor can reuse trajectories in index rechecks. Use the [same scalar query](geography-projection.md) with an indexed copy of the trajectory table and with sequential and bitmap scans disabled. The cases ran five alternating timed pairs after two warmup pairs. All 30 nearest-neighbor arrays matched at full precision in every case. The index compatibility check also compared to `off` and observed 46,783 GiST reuses and 46,706 SP-GiST reuses in each enabled mode at 4 MB.

[Raw paired timings](index-recheck-times.csv) · [Index compatibility check](geography-index-edges.sql)
