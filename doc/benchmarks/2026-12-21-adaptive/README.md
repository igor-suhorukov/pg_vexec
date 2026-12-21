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

## P0. Deduplicate index batches

Enable `vexec.enable_batch_lookup` alongside the adaptive join when keys
repeat locally. Each batch holds up to 512 int4 keys and at most eight
by-value outputs per row. Cache misses as well as hits, restore input
order, and stop batching after a sample with under 1/16 duplicates.
Other outer columns or by-reference outputs keep the streaming path.

`python3 local.py batch batch21.csv` compares this switch off/on.
In the [first sample](batch4.csv), distinct keys took 28.76 → 34.19 ms.
A [21-pair repeat](batch21.csv) gave 30.77 → 31.14 ms for distinct keys,
31.20 → 9.99 ms for 16 keys per 512 rows and 28.64 → 9.69 ms for those
keys with Memoize disabled. There were 3,760 probes and 116,240 reuses,
avoiding the full build. The distinct control is why this is opt-in.

## P1. Generic prepared plans

The inner filter may use an external int4 parameter with a built-in
integer comparison. Each execution has separate counters and storage.
`python3 local.py prepared prepared.csv` forces generic plans, primes
one statement per arm, then varies the join key and inner bound.
[Seven pairs](prepared.csv) gave 49.61 → 29.68 ms for the common key,
49.99 → 23.09 ms after raising the bound to 100,000, and 49.01 → 12.10 ms
for NULL. The rare key used four probes both before and after the common
executions (0.049 → 0.049 and 0.046 → 0.046 ms).

## P1. Bidirectional predicate transfer

[Robust Predicate Transfer](https://arxiv.org/abs/2502.15181) motivated
the two-way reduction. This implementation recursively builds exact
membership tests in both directions for every edge, retaining all
original joins. It copies subplans, so it has a deliberately small scope.
It does not implement the full paper's join-order algorithm.

An [early trial](tree.csv) for 128 groups helped a forced join order
but cost 0.90 → 31.94 ms with free order. A [repeat](tree2.csv) also
showed an 8.11 → 30.01 ms loss with a faster forced plan. Consequently
`vexec.enable_robust_transfer` defaults off. It requires AUTO, a local
3–5 table tree, two filtered relations, an explicit join with
`join_collapse_limit=1`, at least 1,024 estimated repeats on each
unrestricted side of the fixed pair, and an estimated key footprint
within the hash memory allowance. The threshold is conservative.

`python3 local.py tree tree6.csv` fixes statistics and uses 16 groups
of 2,500 rows. The [final seven pairs](tree6.csv) took 2381.89 → 33.32 ms
for the forced order with 100M first-join combinations. With free order
the guard kept the original plan (1.213 → 1.215 ms). Prefer free order
when possible.

## P1. Replan after an explicit split

[QuerySplit](https://arxiv.org/abs/2202.12535) motivates replanning the
remaining joins after executing a subquery. Here the caller chooses one
boundary. Automatic decomposition and join enumeration are outside this
API. Install or update the extension before use. Run only **trusted SQL**
with stable, read-only inputs. Both arguments execute as the caller.
Use repeatable read or serializable for a consistent base snapshot.

```sql
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT * FROM vexec.query_split(
  'SELECT b.ref FROM dim d JOIN links b ON b.k=d.k WHERE d.needle=1',
  'SELECT sum(f.v) FROM pg_temp.vexec_stage s JOIN facts f ON s.ref=f.id'
) AS result(total bigint);
COMMIT;
```

The transaction must permit temporary tables. An existing
`pg_temp.vexec_stage` blocks the call. The stage is analyzed before
planning the remaining SQL and dropped after collecting its result.
This can write temporary data and buffers the result. On
`python3 local.py split stage.csv`, [seven pairs](stage.csv) including
stage creation, statistics and cleanup took 50.08 → 29.82 ms at 120,000
rows. The three-alias variant took 49.99 → 30.41 ms (PostgreSQL can
eliminate redundant self joins). At four rows it cost 0.112 → 0.468 ms.
Avoid staging small intermediates.

## P2. Batch-size and CPU dispatch for signed int4 comparisons

`vexec.enable_wide_comparison` is on by default. PostgreSQL builds with
runtime AVX-512 support on a CPU advertising AVX-512 BW can compare
an int4 vector against a right-hand int4 constant directly into masks.
Use the new kernel for at least four complete 64-row words. Keep the
original kernel for shorter batches and the original scalar tail.
No global compiler architecture flag is required.

Run `python3 local.py simd postgres.csv` and
`python3 local.py simd arrow.csv`. With 1,048,583 generated rows and
31 alternating pairs, the [PostgreSQL format](postgres.csv) took
0.371 → 0.347 ms for one aggregate filter and 1.937 → 1.409 ms for 16.
[Arrow](arrow.csv) took 0.369 → 0.340 and 1.901 → 1.401 ms. At 193, 257
and 1,024 rows the difference was below timer resolution. The small
controls do not establish an optimal cutoff.

## P2. Find underestimated index probes in captured plans

Upgrade with `ALTER EXTENSION vexec UPDATE TO '1.8'` or create the
extension. Pass a saved EXPLAIN (ANALYZE, FORMAT JSON) document as
`SELECT * FROM vexec.join_advice($1::jsonb)`. No statement in the plan
is executed. Paths are one-based child numbers. Serial inner nested
loops are flagged when the outer side ran once, produced at least 65,536
rows and exceeded its estimate by at least 32×. Abandoned adaptive builds
are reported independently of the cardinality cutoff. A warning is a
screening result. Check uniqueness, key type and filter selectivity
before turning on the suggested path.

[advice.py](advice.py) exercises the 1.6 → 1.8 update and replays 339
archived JOB plans in a disposable database. [All 117 warnings](advice.csv)
in 63 plans (21 queries) matched a separate Python traversal. One warmup
and seven measured executions over all plans took 14.363 ms (warmup),
14.490, 14.109, 14.101, 14.847, 14.288, 14.086 and 14.075 ms.
The median was 14.109 ms for all 339 plans. This tests detection,
not the benefit of every suggestion.
