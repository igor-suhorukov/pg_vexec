# Finding pg_vexec hotspots in the optimizer ports

The largest gain came from a DuckDB test for join cardinality estimates.
A projected `x % 1000` made PostgreSQL feed a vector hash join one row
at a time. Letting the join read ahead cut the median query time from
196 ms to 75 ms. The query still returned the same count.

## Timings with the probe unloaded

Both builds used `vexec.mode=auto`. Each number in the first two columns
is a median of 12 psql timings in milliseconds. Change is the median of
the 12 within-pair percentage changes, so it can differ from the ratio
of the two medians. The last column gives the advisor's descriptive
95% bootstrap interval for that change.

| Port, upstream marker | Before (ms) | After (ms) | Change | Interval |
|---|---:|---:|---:|---:|
| DuckDB grouped join, `aggregate_key_join_ce.test:L54` | 196.45 | 75.00 | −61.6% | −63.1% to −60.3% |
| DuckDB correlated scans, `runtime_key_domain.test:L50` | 251.89 | 171.09 | −32.2% | −33.6% to −30.3% |
| ClickHouse cross join, `04648_pr_plan_based_join_kinds.sql:L128` | 54.74 | 48.62 | −11.5% | −12.7% to −11.0% |
| DuckDB composite join, `fkpk_composite_key_ce.test:L100` | 522.14 | 489.70 | −5.9% | −7.5% to −4.6% |
| ClickHouse inequality join, `04524_inequality_join_read_in_order.sql:L53` | 120.93 | 121.56 | +0.4% | −2.0% to +1.4% |

The first four queries improved in every pair. The inequality join showed
no clear change. These are five selected queries on the ports' data sizes.
They measure all three changes together. The composite join can benefit
from both the storage and aggregate changes. [Raw timings](times.csv)

The [REL_19_STABLE benchmark comparison](benchmark-totals.md) checks how
the executor changes affect the workloads in the project README.

## From a source marker to an executor change

The [capture runner](../../../test/vexec/profile_optimizer.md) assigned each
marker a unique application name. A single pass on the baseline with
`vexec.mode=off` and another with `auto` covered 20,828 markers in each mode.
The DuckDB pack includes setup statements. We ran ClickHouse and DuckDB
together and QuestDB separately. All labels appeared in the traces. The
initial agent used shutdown to flush data, so this discovery pass lacks
drain manifests. The paired verification below used a drain-capable agent.

The advisor's `engine-optimization` profile found 2,531 custom operator groups
and 750 rule hits across the two `auto` reports. Of the labelled statements,
1,157 DuckDB, 160 ClickHouse and 93 QuestDB cases had top-level custom nodes.
The [highest self times by pack](hotspots.tsv) include the PostgreSQL file
and line, upstream source, advisor rule and pg_vexec implementation. A rule
points to a symptom. Inspect the plan and child nodes before picking a fix.

1. **E02, small batches** — `optimizer_06.sql:1245`. EXPLAIN ANALYZE showed
   250,000 outer rows read singly and 142,858 matches in 142,858 batches.
   [Expression analysis](../../../modules/vexec/expr/compile.c) now allows
   read-ahead for PostgreSQL's built-in integer remainder with a nonzero
   constant divisor. It still checks the dividend and retains row order for
   variable divisors and expressions that can raise errors. The same 142,858
   matches now take 62 batches. In the paired traces, median VecHashJoin
   self time fell from 122.99 to 21.43 ms.
2. **E05, E06, E10, repeated scans** — `optimizer_14.sql:1165`. Each of two
   correlated scans ran five times and examined 50,015 rows. File opens
   created a separate DuckDB asynchronous I/O pool despite a one-thread
   execution limit. The [local storage adapter](../../../modules/vexec_duckdb/engine.cpp)
   disables that pool for reads and writes. After a two-file join on this
   32-CPU host, the backend's thread count fell from 129 to 1. The scans
   still run five times. Their self times fell from 131 and 127 ms to
   98 and 98 ms.
3. **E07, row input to aggregation** — `joins_04.sql:663` and `:157`,
   `optimizer_07.sql:580`. A row plan below `count(*)` supplied slots with
   no attributes. [VecAgg](../../../modules/vexec/exec/vecagg.c) now counts
   those slots without copying values, preserving child calls, batch limits
   and spill handling. The cross join supplied four million slots. Its
   improvement was clear only with instrumentation disabled.

### Paired probe verification

Five alternating before/after pairs ran the five complete source groups in
`auto`. All ten exports drained without reported loss, counter resets or
setting drift and used identical source maps. The advisor matched 43 calls
per run and measured a median 9.95% drop in their summed elapsed time.
This is a subset of the traced workload and overlapped other test activity.
Use the isolated timings above to evaluate speed. [Paired statement and
node measurements](paired.tsv) use the same application names as the
discovery table.

## Where to look next

- **Spills** — `optimizer_10.sql:1217`, DuckDB
  `partial_aggregate_uncertain_domain.test:L126`. E01 flagged 434,475
  spilled rows, 1,715 temporary blocks each way and 93.6 ms of VecAgg
  self time. Vary group cardinality and memory separately to measure the
  cost of partitioning and rereading.
- **Fallback** — `joins_03.sql:830`, ClickHouse
  `04241_join_runtime_filter_shared_fixed_hash_table.sql:L23`. E03
  counted 347,404 fallback evaluations for two sums over 173,702 rows.
  Test a vector path for the cast of `IS NULL` to integer.
- **Fixture writes** — `optimizer_25.sql:546` and `:577`. E08 flagged two
  300,000-row inserts taking 406 and 346 ms of VecInsert self time. Track
  these separately when optimizing ingestion. The most expensive labelled
  QuestDB node took 0.77 ms, so scale those fixtures before prioritizing it.

## Reproduction and correctness

The baseline was pg_accel `c5896df`, with tests exported from
`pg_vexec_tests` at `d13d32a`. The candidate adds the three changes above.
The environment used PostgreSQL 19.0, DuckDB 2.0.1, pg_opentelemetry_probe
`8a818d0`, the drain-capable agent from `af7c17f` for the paired run and
the probe's `advisor` branch at `a6c8f10`. The captures used the development
profile, local Parquet export and no OTLP.

For the timing run, start two fresh local PostgreSQL instances on separate
socket directories with `vexec,vexec_duckdb` preloaded and both extensions
created in `postgres`. Leave the probe unloaded. We used C locale, UTF8,
4 MB work_mem, 4,096-row PostgreSQL batches, fsync and autovacuum off on
disposable clusters. ClickHouse and QuestDB use heap. DuckDB uses
`vexec_duckdb` on both builds. JIT and parallel query are disabled.

```bash
work=$(mktemp -d)
git archive d13d32a test/clickhouse_optimizer test/duckdb_optimizer | tar -xf - -C "$work"
PGUSER=postgres PGDATABASE=postgres python3 doc/benchmarks/2027-01-02-optimizer/measure.py \
    "$work/test" /path/to/baseline/sock /path/to/candidate/sock > "$work/times.csv"
```

[measure.py](measure.py) runs one warm-up pair, alternates build order,
uses a new connection per build per pair and checks each result against
the first run, preserving duplicates. Only the selected SELECTs are timed,
including planning and transfer of their small results. The intervals use
`advisor/engine_compare.py`'s `interval` on the paired percentage changes.

The differential runners compared against stock PostgreSQL with heap
tables. DuckDB's 9,414 statements include 5,982 result queries. All 17,396
result queries across the three packs matched in off, auto, forced
PostgreSQL and forced Arrow modes. A subsequent change on the tests
branch updated `optimizer_12.sql`. Its 232 statements also matched on
`c7dab3b` with the candidate rebased in a temporary build on `33946c9`.

The normal pg_vexec suite passed 64 regression tests, 12 metamorphic
cases, client results and foreign scan checks. The DuckDB extension passed
17 regression and 8 isolation tests. In an extra configuration that preloaded
`vexec_testpack,vexec,vexec_test,vexec_duckdb`, both builds failed
`vexec_window_aggregate` and `vexec_partial_udf` in three targeted reruns
each. The failures concern a moving aggregate transition and a missing
Motion batch schema. Both tests pass with the standard preload list.
