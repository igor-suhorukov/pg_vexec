# Local adaptive execution on PostgreSQL 19

Baseline `f51cc09`. PostgreSQL REL_19_STABLE at `29552d60514`, PGXS release
build, JIT off. Times are milliseconds. Use a fresh backend or replan
after changing a planner switch. All new join paths are opt-in.

## P0. Switch strategies within one execution

Set `vexec.mode=auto` and `vexec.enable_adaptive_join=on` for serial
aggregates whose driving chain contains a nested loop with a unique,
immediate B-tree int4 lookup on a heap. The original index scan handles
small inputs. After 1/32 of estimated inner rows in actual probes
(clamped to 2,048–131,072), scan the inner heap once under the same
snapshot. Preserve row order, duplicates and the original projection.
Skip an obviously oversized unfiltered build. Discard a partial build
if its allocator exceeds the smaller of `work_mem` and
`vexec.adaptive_join_memory` (default 64 MB). The limit is checked after
insertion, so allow for the final allocation. EXPLAIN ANALYZE reports
the threshold, actual probes, hash matches and abandoned builds.

Five JOB queries on cloned IMDb heaps, one warmup and three timed
pairs in alternating order, EXPLAIN ANALYZE TIMING OFF. Each arm uses
fresh sessions. The first prototype used the integer operator family.
The committed eligibility test further requires the stock operator
class and deterministic text collation. See [raw pairs](job-switch.csv).

| Query | Baseline | Adaptive |
|---|---:|---:|
|6d|2199.46|1218.58|
|16b|6063.53|5844.46|
|17a|4074.86|1601.91|
|17b|3196.94|1481.17|
|17e|3986.95|3677.03|

Use it first for selective dimension filters. On 17b the first
130,212 index searches led to a build and 5,727 later hash matches.
Do not count the smaller unfiltered differences as evidence for
building a hash. The probe threshold is a heuristic.

Run `python3 local.py switch switch.csv` with psql configured for a
disposable database and vexec preloaded. The [seven-pair fixture](switch.csv)
checks equal answers. A 10-row estimate with 120,000 actual rows took
49.27 → 30.78 ms. The rare key took 0.092 → 0.094 ms. Deliberately
abandoning a build at 128 kB cost 49.21 → 50.24 ms.
