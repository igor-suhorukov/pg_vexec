# NYC Taxi on one PostgreSQL server

On the twelve original 2024 yellow taxi Parquet files, `bb814b6` took
**121.559 ms** for the four queries, down from **214.811 ms** on
`b695932` with 15 local workers. With parallel workers disabled the
total fell from **1,778.282 ms** to **836.301 ms**. Both comparisons use
`vexec.mode = auto`. The totals sum the four per-query medians after a
warmup. The queries read 41,169,720 trips directly from the original files.

For reports that share a pickup year, **reuse the year across queries**.
It accounts for the largest saving here. A backend running without parallel
workers also benefits from direct group lookup and dictionary decoding.
All of these paths work without rewriting the SQL or preparing a second
dataset.

## Paired measurements

Times in milliseconds. Each pair ran both builds, alternating their order.
There were 21 timed pairs per query with 15 workers and seven pairs with
`max_parallel_workers_per_gather = 0`. The second setting still allows the
PostgreSQL backend itself to execute a query.

| Query | 15 workers before | After | Change | Serial before | After | Change |
|---|---:|---:|---:|---:|---:|---:|
| Q1 Count by cab type | 9.608 | 7.350 | −23.5% | 47.920 | 5.958 | −87.6% |
| Q2 Average amount by passenger count | 54.792 | 46.672 | −14.8% | 438.270 | 301.049 | −31.3% |
| Q3 Count by passenger count and year | 68.582 | 24.859 | −63.8% | 577.057 | 177.720 | −69.2% |
| Q4 Add rounded distance and sort | 81.829 | 42.678 | −47.8% | 715.035 | 351.574 | −50.8% |
| **Total** | **214.811** | **121.559** | **−43.4%** | **1,778.282** | **836.301** | **−53.0%** |

Each timed execution used a new `psql` connection and the original SQL.
Every result matched the [reference run](../2026-12-18-nyc-taxi/direct-parquet-current.md)
on keys and counts. The tolerance for Q2 was `1e-10` relative or absolute.
The driver also checked the order by year and descending count in Q4,
allowing ties. The data contained 23 Q3 groups and 2,048 Q4 groups.

### First use and reuse

The table above describes repeated reports. The first Q3 still has to
read timestamps in most row groups. In a separate test each pair used a
fresh relation pointing to the same files. The relation identifiers were
new to the projection cache. The operating system could cache the files.
Q4 subsequently ran on each of those relations.

| Nine pairs with 15 workers | Before (ms) | After (ms) | Change |
|---|---:|---:|---:|
| Q3 with an empty year cache | 67.987 | 58.383 | −14.1% |
| Q4 after that Q3 | 82.734 | 43.679 | −47.2% |
| **Sum of medians** | **150.721** | **102.062** | **−32.3%** |

In the serial warm plan, statistics accounted for eight row groups.
The shared cache supplied the other 36 with **56 exceptions**. Each of
Q3 and Q4 skipped 177,357,208 compressed timestamp bytes (169.14 MiB).
These figures describe Parquet column chunks. Actual device I/O depends
on the operating system cache. `EXPLAIN (ANALYZE, VERBOSE)` reports
counters for the process producing the plan. Use a serial plan to see
the complete count.

## What changed

The following are separate comparisons. Their times come from different
runs and their savings cannot be added together.

| Commit | Experiment | Before → after (ms) | Pairs |
|---|---|---:|---:|
| `f6f75c8` | Reuse calendar years, warm Q3 | 64.891 → 28.783 | 9 |
| `f6f75c8` | Reuse calendar years, warm Q4 | 79.303 → 42.049 | 9 |
| `20519c2` | Count small integer groups for a constant year, Q3 | 28.115 → 22.833 | 15 |
| `2db0649` | Look up existing bigint groups before constructing key runs, Q2 | 52.808 → 45.848 | 17 |
| `4e2668a` | Enable the DOUBLE decoder in the same build, serial Q2 | 312.162 → 300.188 | 9 |
| `4e2668a` | Same switch, serial Q4 | 366.956 → 352.636 | 9 |
| `bb814b6` | Reuse the full selection for constant grouping, Q1 | 9.866 → 7.316 | 21 |
| `bb814b6` | Same change, serial Q1 | 46.361 → 5.734 | 15 |

- **Years.** [The source](../../../modules/vexec_parquet/src/year.c)
  learns one January 1 day number and up to 256 exceptions when an
  unfiltered scan uses a timestamp only for its year. A full read and a
  file identity check precede publication. NULLs, nonfinite values and
  too many exceptions disable learning for the chunk. A cross-connection
  check covered a short read, replacement under the same path, mixed years
  and NULLs. With learning and reuse disabled, footer bounds alone took
  Q3 from 62.926 to 60.561 ms and Q4 from 77.644 to 73.547 ms.
- **Grouping.** [VecAgg](../../../modules/vexec/exec/vecagg.c) counts
  integers 0 through 31 and NULL in local bins when the other key is
  a constant double within a batch. The serial plan counted 40,964,671
  rows this way. Every representative must resolve to an existing SQL
  group before any count changes. For a single bigint key and a floating
  aggregate, a dense batch can gather existing groups directly. The
  PostgreSQL transition still receives values in row order. Q2 reported
  37,076,992 direct hits. Q1 has a constant grouping expression and
  10,057 full or partial batches. A fully selected batch needs only
  the first row for group lookup. Empty input still returns no groups.
- **Dictionaries.** [The reader](../../../modules/vexec_parquet/engine/engine.cpp)
  can decode one small dictionary of doubles alongside local Arrow
  batches. It validates each code and restores NULLs in row order.
  Grouping and rounding continue to use the original SQL values.
  Comparing separate installations gave conflicting timings for Q2.
  We therefore measured the switch in the same binary and server.
  With 15 workers the corresponding 31-pair medians were 46.502 → 44.855
  ms for Q2 and 41.630 → 41.284 ms for Q4. Only 20 and 18 pairs
  respectively improved. The serial benefit was more consistent.

The three-key histogram prototype slowed Q4 from 41.623 to 43.041 ms.
Only the two-key version shipped. A separate integer dictionary prototype
did little for Q3 or Q4. No grouping uses file-local dictionary codes as
global identities. The [Parquet encoding specification](https://parquet.apache.org/docs/file-format/data-pages/encodings/)
describes these dictionaries. Related work includes [Liu et al. on analytical
formats](https://arxiv.org/abs/2411.14331), [Rozenberg on column representations](https://arxiv.org/abs/1904.12217)
and [Tagliabue et al. on caching partial computations](https://arxiv.org/abs/2411.08203).
All timings in this report are local measurements.

The last change reduced Q1 consistently. Q2 in that particular comparison
rose from 41.110 to 43.738 ms on separate installations. The final
baseline comparison above includes this variation. Q2 remained faster
than `b695932` in all measured pairs.

## Regression and performance checks

All 61 `vexec` cases and 12 local Parquet cases passed, including the
external Arrow fixtures. Tests cover constant grouping with empty and
filtered input, small-key counts in both key orders, out-of-range keys,
nullable averages, variance, page boundaries, mixed and missing years,
BC timestamps and raw timestamp consumers.

`667ab03` stabilizes a test fixture. With the original random `ANALYZE`
sample, the `vexec_costs` assertion about partial join filter credit
failed in one of five baseline runs and two of five candidate runs.
Increasing the statistics target for column `e` samples all two million
fixture rows. The same assertion passed three runs per build. The change
affects only the test table.

### PostgreSQL and PostGIS

The [PostgreSQL driver](../2026-12-13-duckdb-in/postgres.py) ran the
243-test parallel schedule. All 243 output files agreed byte for byte
for every pair. The [PostGIS driver](../2026-12-13-duckdb-comparisons/active.py)
ran 137 core tests and two uninstall checks. The digests of all 137
processed outputs agreed in every pair. Relative to upstream expected
files, both builds had 0/31/86 PostgreSQL differences and 0/3/9
PostGIS differences in `off`, `auto` and `force` respectively.

The runs used one warmup and three measured pairs per mode with
alternating order. PostgreSQL ran on CPUs 0–7, PostGIS on CPU 8
with its client on CPU 9. The extension tests ran on CPUs 10–15.
The PostGIS `force` repeats ran separately, with five measured pairs
per assignment of installations to databases.

| Suite and metric | Mode | Before | After | Change |
|---|---|---:|---:|---:|
| PostgreSQL wall seconds | off | 4.965 | 4.904 | −1.23% |
| PostgreSQL wall seconds | auto | 4.857 | 4.865 | +0.16% |
| PostgreSQL wall seconds | force | 5.232 | 5.161 | −1.35% |
| PostGIS active ms | off | 7,163.623 | 7,153.478 | −0.14% |
| PostGIS active ms | auto | 7,189.762 | 7,189.107 | −0.01% |
| PostGIS active ms | force | 6,723.002 | 6,846.577 | +1.84% |
| PostGIS active ms | force, isolated | 6,669.064 | 6,731.590 | +0.94% |
| PostGIS active ms | force, isolated and reversed | 6,673.139 | 6,635.613 | −0.56% |

Across the ten isolated pairs, the medians were 6,671.102 and 6,643.390
ms (−0.42%). The median within-pair change was +0.18%. The direction
changed with placement. The measurements leave some uncertainty about
small performance changes.

### ClickBench 10M

Two copies of the same analyzed PostgreSQL database shared a single
[10M-row Parquet file](../2026-12-14-clickbench-parquet/README.md).
The tests used Arrow batches, 64 MB `work_mem` and 16 requested
workers. The harness timed the original 43 statements with
`EXPLAIN (ANALYZE, TIMING OFF)` and collected server execution time.
Separate answer checks broke ties deterministically at limits and
preserved duplicate rows. All 43 answers agreed in each mode.

We measured three pairs per query and then ran all 43 queries in
sequence. For the full passes we exchanged PostgreSQL installations
between the same two data directories. Each assignment began with
seven measured pairs in each mode. After the first 14 `auto` pairs
showed a 1.22% increase in median time, we added 14 pairs in each
assignment and kept all the observations. Each series had its own
untimed warmup. Positive changes mean more time.

| Metric (ms) | Mode | Before | After | Change |
|---|---|---:|---:|---:|
| Sum of 43 query medians, three pairs | auto | 1,914.420 | 1,972.440 | +3.03% |
| Sum of 43 query medians, three pairs | force | 1,981.031 | 1,986.448 | +0.27% |
| Median whole pass, 42 pairs | auto | 2,033.959 | 2,040.612 | +0.33% |
| Median whole pass, 14 pairs | force | 2,068.601 | 2,078.845 | +0.50% |

The candidate won 27 of 42 whole passes in `auto` and six of 14
in `force`. The 95% paired bootstrap intervals for the change in the
whole-pass median were −1.85% to +1.60% and −1.38% to +2.51%.
The calculation resamples pairs within each assignment 10,000 times.
These intervals include zero, so a small regression remains possible.
Summing the 43 individual medians from the full passes gave −0.87%
in `auto` and +0.93% in `force`.

In `auto` the median fell by 1.34% on the original assignment and
1.83% on the reversed assignment. The median of all observations can
move in a different direction because pooling changes which observations
land in the middle of the distribution.

All paired plan signatures matched on node type, custom provider,
strategy, partial mode and planned workers. The six focused repeats
used 15 pairs per mode on the reversed installation assignment.
In `auto`, Q10 had the largest increase among those six (49.625 →
52.876 ms, +6.55%). Its 95% paired bootstrap interval was −7.75%
to +13.38%. Across the 42 full `auto` passes Q10 went from 49.812 to
48.172 ms. The focused `force` Q10 change was +0.24%. Q10 groups by region
and has multiple transitions. Its saved plans show none of the new
year, histogram or single-key batch counters. The other five `auto`
changes ranged from −2.19% to +0.58%. These samples cannot exclude
a small slowdown on an individual query.

## Reproduction and scope

The [measurement archive](measurements.zip) contains SQL, inputs'
checksums, paired samples, plans, result digests, regression logs and
the scripts. Extract it and follow `reproduce.txt`. To review the numbers
without the datasets, run these commands in the extracted directory.

```sh
python3 summarize.py warmall firstall serialall onekey:61 oneserial:61
python3 summarize.py yearfinal stats hist2:21 direct:31 dictfinal dictserial
python3 check-guards.py
python3 summarize.py all-auto all-force
python3 passes.py
```

The release build used PostgreSQL 19 `REL_19_STABLE` at
`29552d60514c85a069245110f3754f21ea8be32e`, GCC 14.2, no assertions,
Arrow C++ 26 and PostGIS 3.7.0 core. The extensions compiled with
`COPT=-Werror`. The host was an AMD Ryzen 9 9955HX3D. The two Taxi
servers used CPUs 0–15, 2 GB shared buffers, 128 MB `work_mem`,
PostgreSQL batches, JIT off and `vexec.enable_pool_workers = off`.
The test container had 34 GiB of memory. The paired release results
are separate from the earlier assertion-enabled benchmark.

These tests cover one server, local immutable files and one active
benchmark client per workload. They do not cover remote storage,
distributed execution, concurrent reporting clients or ClickBench 100M.
