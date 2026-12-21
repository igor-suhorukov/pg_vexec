# Single-server aggregation in pg_vexec

Compared pg_vexec `17072ca` with `b623d60` on PostgreSQL REL_19_STABLE
`29552d60514`, PGXS release build, JIT off. PostgreSQL workers and the
leader run on one host. No distributed motion is involved.

**Start with exact filtering before VecRepartition.** With `vexec.mode=auto`,
16 requested workers and 64 MB `work_mem`, the sum of 43 ClickBench 10M
query medians fell from 2909.062 to 2600.776 ms (10.60%). FORCE fell from
2919.228 to 2579.264 ms (11.65%). The largest absolute AUTO saving was
83.702 ms on Q35. The best relative gain was Q19.

| ClickBench AUTO | Baseline ms | Final ms | Reduction |
|---|---:|---:|---:|
| Q13 | 57.312 | 45.748 | 20.2% |
| Q15 | 67.178 | 50.034 | 25.5% |
| Q16 | 38.961 | 29.890 | 23.3% |
| Q17 | 97.939 | 63.243 | 35.4% |
| Q19 | 177.154 | 102.803 | 42.0% |
| Q34 | 253.683 | 171.063 | 32.6% |
| Q35 | 256.884 | 173.182 | 32.6% |

## P0. Exact top groups and adaptation

The planner's existing bounded sort supplies K. `vexec.enable_count_pruning`
defaults to on for eligible packed parallel plans with at least 8 MB
`work_mem`, at most 64 requested groups, matching partition keys and a
single unfiltered `count(*)` ordered descending. A HAVING condition or
a computed target expression disables it. The original sort handles
secondary ordering and the LIMIT. This is a single-server application of
[communication-efficient top K](https://arxiv.org/abs/1502.03942).
The implementation uses hash bins instead of the initially proposed
exchange of candidate lists.

Each writer finds K actual partial counts with distinct hash bins. Equal
keys must hash to the same bin. These K groups therefore exist globally
and have counts at least as high as their partial counts. The maximum
across writers of their Kth counts is a valid lower bound. Conversely,
the sum of all partial counts in any bin bounds every key in it from above.
Skip a bin only when its total is strictly below the lower bound. Ties
survive and collisions can only retain extra work. With too few witnesses
or a buffer failure, all groups reach the normal merge.

In the first five-pair experiment (`exact`), Q34 fell from 252.691 to
171.448 ms, but Q19 rose from 180.836 to 219.297 ms. Its 65,536 bins
could exclude no group. The next experiment (`refine`, seven pairs)
recounted into 524,288 bins when the observed number of partial groups
per coarse bin was at least half the cutoff and the finer table had
room to discriminate. Q19 fell from 181.068 to 102.603 ms.
The second P0 commit also gives up staging if a writer's first sample
of at least 8,192 rows has at least 99.9% groups. This decision controls
cost only. The `adapt` run tests the combination.

## P1. Shared integer counts and deferred text keys

[Shared GROUP BY tables](https://arxiv.org/abs/2505.04153) were tested
on an unlogged 3M-row heap with seven requested workers. One eligible
32-bit by-value key and `count(*)` can use a 262,144-slot DSM table.
Each slot compares the full key, with a separate NULL code. Overflow
after eight probes follows the ordinary aggregation path. Finalization
combines the two streams. The bounded top-group path has priority.

| Key distribution | Shared off ms | Shared on ms |
|---|---:|---:|
| 148,501 groups including NULL | 59.638 | 30.804 |
| 3M distinct | 107.667 | 112.679 |

Keep `vexec.enable_shared_count` **off by default**. Test it locally for
recurrent integer keys that overwhelm a worker's partial table. The
9-pair [switch experiment](shared.csv) measured a 48.35% win and a
4.66% loss respectively. `EXPLAIN (ANALYZE, VERBOSE)` shows the local
`Shared Count Rows`. The `t` series in that CSV tests exact pruning
on text instead.

With `vexec.enable_deferred_count_keys` enabled by default, a single
resident text key stays in the partial aggregate's table until the
filter decides which groups need packing. Batch and spill storage
retain their original lifetime. In nine same-build pairs (`defer`),
Q34 went from 176.329 to 168.838 ms, Q35 from 179.944 to 164.131 ms
and Q13 from 51.301 to 46.780 ms. The multi-key prototype gave mixed
results including a 1.4% Q19 slowdown. It was excluded from the final code.

## P2. Interpreting EXPLAIN

```sql
BEGIN;
SET LOCAL vexec.mode = auto;
SET LOCAL work_mem = '64MB';
EXPLAIN (ANALYZE, VERBOSE, TIMING OFF)
SELECT url, count(*) AS n FROM hits GROUP BY url ORDER BY n DESC, url LIMIT 10;
ROLLBACK;
```

The [first measured AUTO plans for the final build](explain.csv) show Q34 examined 4,599,386
partial groups and pruned 4,487,284 at a cutoff of 1,352. The reported
502,733,136 bytes cover packed records discarded before exchange.
Another 832,511 text groups were discarded before packing and are
included in the group count only. Peak staging per writer was 48,896 kB.
Q19 refined to 524,288 bins and pruned 5,145,821 groups.

Staging is capped per writer at the smaller of `work_mem` and the
repartition budget. Allow for the existing aggregate and exchange
allocations as well. The shared histograms reserve about 4.5 MiB per
eligible exchange on this build. The optional shared integer table
uses about 4 MiB instead. If EXPLAIN reports staging memory exhaustion,
compare `SET LOCAL vexec.enable_count_pruning=off` against more memory
within a safe per-query budget. For insufficient repetition or no bin
below the cutoff, compare the ordinary path first.

Seven pairs per run before and after adding counters (`prediag` and
`diag`) gave Q34 168.972 and 166.187 ms, Q19 104.182 and 106.534 ms,
Q13 47.053 and 45.458 ms. Those are separate runs with baseline variation.
The counters measure avoided work. No execution speedup is attributed to
instrumentation.

## P2. Explicit approximate SQL

Install the new library and restart PostgreSQL to reload the preloaded module.
Upgrade existing databases with `ALTER EXTENSION vexec UPDATE TO '1.9';`.
New installations use 1.9 automatically. For queries where missing a key
is acceptable, request the approximation explicitly.

```sql
SELECT vexec.approx_top_k(url, 10) FROM hits;

WITH parts AS (
  SELECT watchid % 8 AS part, vexec.frequent_items(url, 10) AS summary
  FROM hits GROUP BY 1
)
SELECT vexec.frequent_top_k(vexec.merge_frequent_items(summary)) FROM parts;
```

The aggregate uses a weighted Misra-Gries summary, a family discussed in
[frequent items in streams](https://arxiv.org/abs/1705.07001). Input order,
parallelism and merging can change the estimates. A result has at most K
text values, ordered by residual count with bytewise tie breaking. NULL
keys are ignored. Empty input gives NULL and an all-NULL group gives an
empty array. Use deterministic collations and one K between 1 and 1024
per group. Merge only summaries with matching K, version and encoding.
The slot count rounds 256 times K up to a power of two, capped at 8,192.
The key payload limit is 16 MiB per summary, in addition to the index
and counter storage. Treat the binary summary as an opaque value.

Seven alternating pairs against the new exact path, with identical
input filters. Recall measures set overlap with the exact ten keys
using a deterministic secondary order. The merge column was checked
once per dataset by aggregating eight input partitions. Direct recall
was measured separately on each run.

| Input | Exact ms | Approximate ms | Median hits | Merged hits | Merged bytes |
|---|---:|---:|---:|---:|---:|
| 3M synthetic | 48.644 | 30.978 | 10 | 10 | 141794 |
| Nonempty SearchPhrase | 45.769 | 38.768 | 10 | 10 | 75647 |
| URL | 165.009 | 117.655 | 10 | 10 | 256876 |

[128 counters](approx-small.csv) recovered only five URLs and four search
phrases. [2,048 counters](approx-mid.csv) recovered nine and ten.
[4,096 counters](approx.csv) gave ten for both in this sample. This
tradeoff drove the choice for K=10. Neither membership nor rank is
guaranteed on other streams.

## How much memory to use

The [first memory sweep](scale-first.csv) exposed a cost that the
16-worker run hid. With four workers and 64 MB, the Q34 per-writer
log filled and full replay took 366.651 ms against 340.671 ms with
pruning disabled. With sixteen workers and 16 MB, replay took
238.675 ms against 233.222 ms. Each pair used the same binary and
switched `vexec.enable_count_pruning` between off and on.

The final build streams directly when the producer input row estimate
times its projected partial width exceeds twice `work_mem`. This is a
cost heuristic, chosen to avoid requiring over 50% reduction just to fit.
Underestimates can still trigger the runtime fallback. Overestimates can
skip useful work reduction. The [second sweep](scale.csv) repeats the
same five pairs after one warmup in each configuration. Blank pruning
counts indicate that the path was never selected.

| Query | Workers | work_mem MB | Off ms | On ms | Behavior with pruning enabled |
|---|---:|---:|---:|---:|---|
| Q34 | 16 | 16 | 215.437 | 216.493 | Stream |
| Q34 | 16 | 64 | 232.236 | 148.613 | Prune |
| Q34 | 4 | 64 | 348.575 | 345.343 | Stream |
| Q34 | 4 | 256 | 353.404 | 277.569 | Prune |
| Q13 | 1 | 64 | 184.210 | 138.403 | Prune |
| Q13 | 4 | 64 | 85.543 | 67.111 | Prune |
| Q13 | 16 | 64 | 57.250 | 47.220 | Prune |

This is a local parallel optimization. A serial plan without
`VecRepartition` gets no benefit from the pruning switch. Tune memory
within the session and account for all workers and simultaneous queries
before raising the limit.

## Reproduction

Run `python3 summarize.py` from this directory to validate and summarize
the saved pairs. [ClickBench timings](clickbench.csv) include warmup
round -1. [Answer checks](click-answers.csv) use separate sessions,
deterministic tie breakers for bounded queries and sorted CSV rows.
Each recorded digest was identical between both arms. Times are
PostgreSQL `Execution Time` from the unmodified query with `EXPLAIN
(ANALYZE, VERBOSE, TIMING OFF, SUMMARY, FORMAT JSON)`. The plan comparison
checks node types, custom scan providers, strategy, partial mode and
worker count. It does not compare every EXPLAIN property.

The Parquet hits relation contains 10 million rows, using Arrow batches,
2 GB shared buffers and the same PostgreSQL build in both installations.
Two clusters shared the same CPU set of 16 logical CPUs. Clients ran on
separate CPUs. Measurements alternated A/B and B/A. `final-click` and
`more` refer to the first full build `9d99ae9` and its retests.
`budget-click` and `extra` refer to `b623d60` after the memory sweep.
Each full ClickBench comparison uses one warmup pair and five measured
pairs. All cases with baseline median above 1 ms and candidate median
over 5% higher were rechecked for 21 pairs. Retests are kept separate.

To reproduce in scratch databases, preload `vexec` and `vexec_parquet`,
point `BASE_HOST` and `CANDIDATE_HOST` to their respective PostgreSQL
socket directories and set `PGUSER` and `PGDATABASE` for both. Set
`CLICKBENCH_SRC` to the ClickBench checkout accepted by the repository's
[query validation](../../../test/clickbench/clickbench.py). Run the
following from a new output directory with `BENCH` set to this directory's
absolute path. `setup.sql` creates the unlogged `count_input` table.

```sh
python3 "$BENCH/bench.py" auto 5 test-auto --answers
python3 "$BENCH/bench.py" force 5 test-force --answers
psql -X -v ON_ERROR_STOP=1 -h "$CANDIDATE_HOST" -f "$BENCH/setup.sql"
python3 "$BENCH/local.py"
python3 "$BENCH/approx.py"
python3 "$BENCH/scale.py"
psql -X -v ON_ERROR_STOP=1 -h "$CANDIDATE_HOST" -f "$BENCH/oracle.sql"
```

[The extension regression](../../../modules/vexec/sql/vexec_topgroups.sql)
checks both strategy selection and values. The additional [oracle](oracle.sql)
materializes and compares 24 answers with PostgreSQL using `EXCEPT ALL`
in both directions, including multiple keys, OFFSET, HAVING, FILTER,
secondary order, extra transitions and limits on both sides of the cap.

## Regression comparisons

[Saved suite timings](suites.csv) include warmup round 0. Wall time
changes use the median of paired candidate/baseline ratios after warmup.
For the last build the [PostgreSQL driver](../2026-12-13-duckdb-in/postgres.py),
[PostGIS driver](../2026-12-13-duckdb-comparisons/active.py) and extension
regression used separate CPU sets on the same host. In the
[first full build](suites-first.csv), the PostgreSQL and PostGIS suites
ran sequentially. Compare within a pair. Sample sizes are too small to
resolve sub-percent differences reliably.

All 61 pg_vexec tests passed. PostgreSQL's 243 output files were
byte-identical to baseline in every mode and round. PostGIS 3.7.0 ran
139 checks and all 137 captured output files matched for every pair.
The upstream suites have existing expected-output differences when
vector plans are enabled. No additional failure or change in the
failing test set was observed. A separate comparison of the synthetic
shared-counter query against PostgreSQL matched all 148,501 groups.

All 43 ClickBench result comparisons passed in both modes. No change
in plan signatures was observed. Q29 in FORCE was 13.776 ms slower on
the first five pairs. The 21-pair retest measured 194.631 versus
197.470 ms. Across the 14 retested cases, no median increased by more
than 3 ms. The summary script uses the greater of 10 ms and the baseline
timing range as a noise allowance, following the [repository comparison
rule](../../../test/clickbench/clickbench.py) and applying it to the paired
experiment's query medians. It uses the longer sample for rechecked
queries and retains the original five-pair totals above.

| Suite | Mode | Measured pairs | Median wall change | Baseline and final failures |
|---|---|---:|---:|---:|
| PostgreSQL 19 | OFF | 3 | −0.14% | 0 |
| PostgreSQL 19 | AUTO | 7 | +0.10% | 31 |
| PostgreSQL 19 | FORCE | 3 | −0.98% | 86 |
| PostGIS 3.7.0 | OFF | 7 | +0.66% | 0 |
| PostGIS 3.7.0 | AUTO | 3 | −0.81% | 3 |
| PostGIS 3.7.0 | FORCE | 3 | −0.47% | 9 |

Two series had positive median wall deltas after three pairs. PostgreSQL
AUTO gave +0.75% initially and +0.07% on four more pairs. PostGIS OFF
gave +1.36% initially and −0.54% on four more pairs. The table pools
each set of seven pairs. These measurements leave small changes unresolved.
The [earlier build](suites-first.csv) remains available separately.
