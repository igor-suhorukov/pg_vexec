# Optimizer changes on the PostgreSQL 19 benchmarks

The largest slowdowns seen with concurrent workloads shrank on rerun.
For example, the two-worker Star Schema Benchmark changed by +7.8% during
the shared run and −3.4% across eight dedicated pairs. For SpatialBench
GeoParquet the corresponding changes were +12.7% and +1.0%.
For PostgreSQL, PostGIS, ClickBench, GeoParquet, TPC-DS and TPC-H,
median paired changes ranged from −3.1% to +1.4%. The sample sizes
and timing variation leave small regressions possible.

## Paired results

All times are seconds. A positive change means the candidate took longer.
The table uses the dedicated reruns where available. See the
[paired measurements](benchmark-pairs.csv) for the separate phases.

| Workload (cases) | Pairs | Before | After | Change | 95% interval |
|---|---:|---:|---:|---:|---:|
| PostgreSQL REL_19_STABLE (243) | 8 | 4.336 | 4.392 | +1.4% | -0.1% to +2.1% |
| PostGIS 3.7.0 (137 + 2) | 6 | 8.693 | 8.534 | -1.2% | -10.3% to +2.8% |
| ClickBench 10M (43) | 8 | 2.108 | 2.091 | -0.1% | -4.6% to +0.7% |
| SpatialBench SF1 GeoParquet (12) | 6 | 9.076 | 9.123 | +1.0% | -2.2% to +3.4% |
| TPC-DS SF1 (99) | 4 | 38.261 | 38.576 | +0.8% | — |
| TPC-H SF1 (22) | 4 | 7.784 | 7.577 | -3.1% | — |
| SpatialBench SF1 heap (12) | 2 | 13.741 | 13.696 | -0.2% | — |
| CH-benCHmark 10 warehouses (22) | 6 | 6.161 | 6.173 | +0.8% | -6.9% to +3.1% |
| JOB on IMDb (113) | 2 | 72.225 | 73.830 | +2.3% | — |
| MobilityDB 1.4.0 (190) | 2 | 172.821 | 177.662 | +2.8% | — |
| BerlinMOD/R (17) | 4 | 1.982 | 1.949 | -1.8% | — |
| NYC Taxi direct Parquet (4) | 8 | 0.118 | 0.118 | +0.9% | -9.1% to +4.5% |
| TSBS (45) | 2 | 91.769 | 92.521 | +1.3% | — |
| TSBS DevOps and IoT (29) | 2 | 83.641 | 84.542 | +1.5% | — |
| SSB SF1 serial (13) | 12 | 2.329 | 2.306 | +1.9% | -1.8% to +3.2% |
| SSB SF1 two workers (13) | 8 | 1.006 | 0.977 | -3.4% | -7.6% to +1.1% |
| H2O 10M (24) | 4 | 28.048 | 26.646 | +2.6% | — |
| H2O group by (14) | 4 | 9.329 | 9.800 | +2.9% | — |
| H2O joins (10) | 4 | 18.454 | 16.861 | +1.4% | — |

## What was measured

These runs cover the 19 native x86-64 rows in the [benchmark table](../../../README.md#benchmark-totals).
Each pair compares two builds in `vexec.mode=auto`. The baseline is pg_vexec `33946c9`. The candidate changes only
`modules/vexec/exec/vecagg.c` and `modules/vexec/expr/compile.c`. Both
used the same build of PostgreSQL from `origin/REL_19_STABLE` at
`29552d60514c85a069245110f3754f21ea8be32e` on one x86-64 host. The servers
ran with work profiling disabled and the probe unloaded. The DuckDB adapter change
is exercised by the [optimizer ports](README.md). The workloads here use
heap or Parquet and do not load the DuckDB adapter. QEMU was outside this run.

Each suite total sums its statement times. PostgreSQL, PostGIS and
MobilityDB use wall time for their regression runners. H2O uses EXPLAIN
ANALYZE execution time with node timing disabled. The table gives the
median elapsed seconds for each build and the median within-pair change,
`100 × (candidate / baseline − 1)`. Positive means slower. These
statistics can differ in sign when individual pairs vary widely.
Intervals are descriptive 95% bootstrap intervals of the paired change
from the probe advisor's `engine_compare.interval` with at least five
pairs. A missing interval means too few pairs. The subsets of TSBS and
H2O overlap their respective totals.

Workload settings follow the [benchmark notes](../README.md). TPC-DS
and TPC-H used 64 MB work memory, no parallel workers, JIT off and the
native planner. TPC-DS disabled nested loops. TPC-H used the three
documented indexes. One warm-up per build preceded four measured pairs.
The build running first alternated per query and round. Each of the 121
queries passed the TPC runner's DuckDB answer comparison on both builds.

Nine queries selected for a timing recheck used identical EXPLAIN plans
across builds. In [additional timings](tpc-checks.csv), TPC-H Q12
went from a 5.4% increase in the first four pairs to a 4.7% reduction in
12 more. TPC-DS Q64 changed by −0.3% across ten more pairs after an
initial increase of 7.5%. A single slow sweep is weak evidence of a change
in execution cost.

### Timing conditions

- The first phase ran several suites on separate CPU sets, sharing the
  host's cache and storage. Large fixture loads overlapped the initial
  regression runs. The CSV includes those results under `loading`.
- The table uses the dedicated reruns for PostgreSQL, CH-benCHmark,
  SpatialBench GeoParquet, SSB and H2O. The PostgreSQL rerun and the
  six PostGIS pairs used fresh clusters on a memory filesystem. The
  PostGIS pairs still overlapped other CPU work. PostgreSQL ran alone
  for its final eight pairs. Both suites used the same installation
  path on each side, switching the executor library between restarts.
- ClickBench and Taxi ran separately with one warm-up pair and eight
  alternating measured pairs. ClickBench used 10 million rows, 16
  physical cores, 16 requested workers, the worker pool enabled, Arrow
  batches and aggregate splitting disabled. Taxi used 41,169,720 rows.
- The first JOB baseline ran during TSBS, taking 276 seconds. Its paired
  candidate took 82 seconds after contention eased. The table uses two
  subsequent warm pairs in opposite orders. The CSV keeps the first
  pair under `overlap`.
- The remaining suites shared the host. In particular, both MobilityDB
  pairs overlapped data loads. TSBS uses different parameter sets in
  successive pairs, with identical inputs within a pair. Treat changes
  from two pairs as preliminary. The dataset covers the four measurement
  tables used by the 45 cases.

### Result checks

The PostgreSQL, PostGIS and MobilityDB suites had 30, three and one
differences from upstream expectations respectively. These were present
on the baseline as well. The failing test lists and the added and
removed lines in each suite's diffs matched across builds. These runs
measure the same test workload with known failures.

PostGIS differences involved `regress_brin_index`, `regress_brin_index_3d`
and `regress_index`. MobilityDB's `015_span_aggfuncs` showed a vector
aggregate and scan in EXPLAIN. PostgreSQL covered all 243 tests, including
the 30 with differences.

All 108 GeoParquet query comparisons, including the earlier shared runs,
returned identical output. The heap version matched after allowing
floating-point rounding. ClickBench's varying LIMIT results were checked
against the Parquet file using DuckDB for membership, counts and tied
rankings. Taxi passed its reference checks. JOB, SSB and BerlinMOD/R
matched exactly. CH-benCHmark and TSBS also matched after accounting for
unordered rows and rounding floating-point values to nine significant
digits where needed. H2O times EXPLAIN ANALYZE, so the result check
compared output row counts only.
