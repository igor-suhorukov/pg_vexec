# Reuse repeated MobilityDB within-distance results

The two largest statements in the 190-test MobilityDB profile were the geometry and temporal-point variants of `tDwithin` in `079_tgeo_deprecated_tbl`. They took 95.0 s and 94.8 s in `auto`. PostgreSQL inlined the compatibility overloads into six identical native calls per pair. The original comparisons distinguish unrestricted, true-only and false-only temporal results.

The local algorithm catalog's `questdb.memo` entry describes retaining expression results on demand. For a serial local nested-loop filter, pg_vexec keeps the first result of each identical MobilityDB call for the duration of the current filter evaluation. The native interpreter reaches calls in its original order, and each restriction or comparison still executes. The result lives in the native per-tuple context. The [edge test](join-filter-edges.sql) checks NULL operands, different radii, consecutive pairs, short-circuiting of an invalid radius, and `vexec.enable_shared_exprs`.

The standalone pairs use the upstream fixtures and change the sample in the two original statements from `k % 4 = 0` to `k % 16 = 0` on both inputs. Each comparison alternates order over five timed pairs after two warmups, with `work_mem=4MB`, JIT disabled, and zero workers per Gather. Both versions produced the same answers. For each 60-pair join, `EXPLAIN ANALYZE` counted 300 reused calls.

| Operand order | Baseline median | Candidate median | Median paired change |
|---|---:|---:|---:|
| Geometry first | 15,681.0 ms | 2,496.9 ms | −83.82% |
| Temporal point first | 16,472.4 ms | 2,571.7 ms | −83.52% |

An earlier five-pair screen measured −82.98% and −83.35% in the same order. [Final paired timings](within-distance-times.csv)
