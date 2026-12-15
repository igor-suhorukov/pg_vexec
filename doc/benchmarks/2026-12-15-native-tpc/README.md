# Correlated scalar aggregates on one PostgreSQL node

The PostgreSQL planner's original plans repeatedly scanned the inner input for TPC-H Q2 and Q20 and TPC-DS Q6, Q32, and Q92. The new rule groups the inner aggregate by its equality keys and rewrites the strict filter as a semijoin. It checks that the inner filters can safely run for every group and preserves indexed scalar probes. [Planner source](../../../modules/vexec/plan/correlated.c)

## Native TPC measurements

The experiments used one assertion-free PostgreSQL 19 server from `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, the native planner, heap tables, JIT and parallel workers disabled, and DuckDB 1.5.5 inputs at scale factor 1. The baseline was pg_vexec `98de61d`. Both builds used the same loaded and analyzed tables. Each candidate query was timed three times with psql, including planning and connection time.

| Query | Original elapsed time | Grouped median |
| --- | ---: | ---: |
| TPC-H Q2 | 45 s timeout | 1,659 ms |
| TPC-H Q20 | 45 s timeout | 455 ms |
| TPC-DS Q6 | 22,655 ms | 83 ms |
| TPC-DS Q32 | 1,675 ms | 308 ms |
| TPC-DS Q92 | 1,822 ms | 169 ms |

All five queries matched DuckDB. In a full follow-up with a 12-second statement timeout, the clean build matched 119 of 121 reference answers. TPC-DS Q1 and Q81 still timed out. Only the five plans in the table changed. A targeted regression test covers composite keys, duplicate probe rows, missing keys, NULL keys, all-NULL groups, a date range, and the indexed scalar fallback.

## Query-local join tuning

The native planner chose expensive nested loops in five other TPC-DS queries. Three runs with `enable_nestloop=off` produced the following results against the same DuckDB answers.

| TPC-DS query | Native baseline | Median with nested loops discouraged |
| --- | ---: | ---: |
| Q4 | 45 s timeout | 2,607 ms |
| Q11 | 45 s timeout | 1,327 ms |
| Q35 | 45 s timeout | 734 ms |
| Q72 | 23,366 ms | 971 ms |
| Q74 | 36,857 ms | 515 ms |

The full follow-up runs applied this setting only to those five queries in every build. The other statements used the default join settings.

## Regression checks

The 243 PostgreSQL parallel-schedule outputs and 137 PostGIS 3.7.0 core outputs matched byte for byte. The PostGIS driver also ran two uninstall checks. Four measured pairs per mode followed a warmup pair. Median paired wall-time changes for `off`, `auto`, and `force` were −0.34%, +0.80%, and −1.69% for PostgreSQL and +0.24%, +1.12%, and +1.05% for PostGIS. The candidate passed the 52 pg_vexec tests, 12 metamorphic cases, and 16 PostGIS integration tests.

All 43 ClickBench 10M Parquet plan shapes matched with Arrow batches and 16 workers. Over seven paired executions per query, the sum of per-query medians moved from 2,553 to 2,555 ms. Nine outliers were retested with fresh postmasters and 27 pairs in each comparison. Q4's apparent +58.9% change became −1.0% in reverse order. Q8 measured +10.4% in the repeat and +12.3% in the same-binary control.

[Raw timings, plans, and regression manifests](grouped-measurements.zip)
