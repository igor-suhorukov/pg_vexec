# Hashed window partitions on PostgreSQL 19

The baseline is pg_vexec `10d0fe0` on `main`. Both builds used the same
PostgreSQL `REL_19_STABLE` checkout (`29552d60514`, release build), GCC
14.2, an AMD Ryzen 9 9955HX3D and `vexec.mode = auto`. The PostgreSQL
planner chose the plans without ORCA. Each pair ran sequentially and
the first build alternated between rounds.

## Window queries

The 256-partition running sum took **70.263 ms before and 43.353 ms after**
with 64 MB of `work_mem`. With 4 MB, hashing the same partitions for
an unordered sum kept all 200,000 rows in memory. In the running sum
the extra ordering column increased the row width enough to cause a spill.

| Window on k | work_mem | Baseline ms | Patched ms |
| --- | --- | ---: | ---: |
| Unordered sum | 64 MB | 34.957 | 34.996 |
| Running sum by i | 64 MB | 70.263 | 43.353 |
| Running sum by n descending, then i | 64 MB | 69.793 | 57.256 |
| Unordered sum | 4 MB | 37.684 | 28.688 |
| Running sum by i | 4 MB | 68.842 | 53.961 |
| Running sum by n descending, then i | 4 MB | 70.771 | 67.351 |

[Window medians](windows.csv) include two other partition counts and
a unique key. In the 50,000 and 200,000 partition cases the planner
kept the sort. Hashing is expensive when each table entry holds just
a few rows. The planner also charges for reading each stored tuple's
order keys before sorting a partition.

To repeat the measurements, use one session per build, warm each query
once, then take the median execution time from nine runs of
`EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON)`. Run the queries from the
CSV against this table at each indicated `work_mem` setting.

```sql
SET vexec.mode = auto;
SET max_parallel_workers_per_gather = 0;
CREATE TABLE hw AS
SELECT i, i%256 AS k, (i*7919)%100003 AS n, i%10 AS t,
       i%50000 AS h, i%4 AS f
FROM generate_series(1,200000) i;
ANALYZE hw;
```

## Checks against main

| Workload | Baseline | Patched | Change |
| --- | ---: | ---: | ---: |
| PostgreSQL, 243 tests | 4.718 s | 4.715 s | -0.06% |
| PostGIS 3.7.0, 139 checks | 7.644 s | 7.621 s | -0.30% |
| ClickBench, 43 queries | 2.039 s | 2.043 s | +0.18% |

The [suite samples](suites.csv) include a warm-up at round zero. The
table uses the median wall time of the next six runs. The
[PostgreSQL driver](../2026-12-13-duckdb-in/postgres.py) ran
`parallel_schedule` with `vexec` preloaded. The
[PostGIS driver](../2026-12-13-duckdb-comparisons/active.py) ran
the 137 core tests and two uninstall checks against tag `3.7.0`
with `vexec_postgis,vexec` preloaded and parallel query disabled.

All captured PostgreSQL and PostGIS outputs matched the baseline byte
for byte. Both builds differed from upstream expectations in 31
PostgreSQL tests and three PostGIS tests. The PostGIS differences were
`Vec Seq Scan` labels in `regress_brin_index`, `regress_brin_index_3d`
and `regress_index`. With `vexec.mode = off`, both builds passed all
243 PostgreSQL and 139 PostGIS checks.

[ClickBench samples](clickbench.csv) are warm client times for the
43 PostgreSQL queries from ClickBench `dfe44c96` on the same
10,000,000-row Parquet file and cloned statistics. The table sums the
per-query medians over 20 rounds. After ten rounds the servers swapped
data directories and startup order. Each set started with an untimed
`EXPLAIN ANALYZE` pass. Each server requested 16 workers and used Arrow
batches, 64 MB of `work_mem` and `vexec.enable_agg_split = off`.

Both builds produced identical plans and matched on all 43 separate
[deterministic answer checks](../2026-12-21-topgroups/bench.py).
The timed SQL was unchanged. The largest increase in any query median
was 4.95 ms on Q06. No query crossed the [ClickBench regression
threshold](../../../test/clickbench/clickbench.py), the larger of 10 ms
and the range of baseline warm times. For this check each pair of
consecutive warm runs contributed its faster time to the median.
