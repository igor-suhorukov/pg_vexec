# Comparison kernels and heap scans on REL_19_STABLE

The largest gain was on a heap scan that reads a single integer column.
On 300,000 rows, `SELECT count(*) FROM probes WHERE b<0` with a bigint
column fell from 3.529 to 1.045 ms in auto mode and from 3.635 to
1.074 ms in Arrow force. These are [combined](quiet.csv) [results](quietrev.csv)
against pg_vexec `140bda3`. No query rewrite or configuration change is
needed. Check for a Vec Seq Scan in EXPLAIN. When a query also reads a
large payload, keep the scalar prefilter enabled. Disabling it globally
cost the [payload control](heapoff.csv) 11.1%.

## Measurements against each parent

All entries are median server execution milliseconds for 300,000 rows,
parent first. The second column of timings reverses the socket order
and changes both the layout and mode. It checks the result on another
execution path. It cannot isolate the cost of Arrow conversion.

| Commit | Case | PostgreSQL auto | Arrow force |
|---|---|---:|---:|
| `71c4c22` | real equality | 1.191 → 1.038 | 1.237 → 1.060 |
| | double precision equality | 1.196 → 1.029 | 1.243 → 1.063 |
| | real < double precision column | 1.646 → 1.564 | 1.714 → 1.609 |
| | equality with NaN | 1.308 → 1.224 | 1.350 → 1.251 |
| `275bf9a` | bigint < integer constant, aggregate FILTER | 1.089 → 0.990 | 1.149 → 1.044 |
| | timestamp < constant, aggregate FILTER | 1.090 → 0.979 | 1.559 → 1.448 |
| | bigint generate_series filter | 0.277 → 0.170 | 0.289 → 0.176 |
| `6d07cde` | int4 < 0, WHERE | 3.141 → 1.038 | 3.285 → 1.091 |
| | int4 < 0 on a narrower table | 3.038 → 0.866 | 3.179 → 0.892 |
| | smallint equality | 1.351 → 1.047 | 1.468 → 1.141 |
| | timestamp < constant, WHERE | 3.103 → 1.041 | 3.479 → 3.503 |
| | text payload control | 4.801 → 4.739 | 5.322 → 5.296 |

### Floating-point ordering

DuckDB's `src/include/duckdb/common/operator/comparison_operators.hpp`
derives the comparison family from equality and greater-than and treats
NaNs as equal and above other values. In pg_vexec, combine the ordered
comparison and the NaN cases with bitwise operations on booleans.
This lets the compiler process complete words in parallel. The last
partial word still uses PostgreSQL's helpers. The [first prototype](float1.csv)
specialized just right-hand constants. It was faster on some constants
but left the reversed predicate essentially unchanged. The [retained
loop](float2.csv) also helped reversed and column-to-column predicates.
Its cost was an increase in k_compare.o text from 96,136 to 125,367
bytes on this compiler. The runs used 25 pairs and [41 reversed pairs](float2rev.csv).

### Signed 64-bit constants

DuckDB's `ScalarExecutor::SelectFlatLoop` in
`src/include/duckdb/common/vector_operations/scalar_executor.hpp` uses
constant input positions and handles complete validity words in batches.
pg_vexec already does this. Compiling its comparison loop once for AVX2
lets GCC use signed 64-bit lane comparisons for bigint and timestamps.
PostgreSQL's CPU feature check selects the loop. Other targets use the
original code. [Explicit intrinsics](int3.csv) and [the existing C
loop](int4.csv) gave similar gains in 31 pairs. The C version avoids
duplicating six comparisons. Builds s4 and s5 have identical comparator
machine code. The [41-pair repeat](int5.csv) overlapped a second table
benchmark and was noisier. See also [41 reversed pairs](int5rev.csv).

### Early heap checks

DuckDB's `src/storage/table/row_group.cpp` separates filtering before
fetching other columns from filtering materialized values. pg_vexec's
scalar prefilter disables its narrow page loop and the executor still
evaluates the vector predicate. For one cached column, the scalar check
saves little when the only value to fetch is the input to that comparison.
This extends the existing short int4 IN optimization to one compiled
integer or temporal comparison with a constant on either side. Extra
columns, requested TIDs, multiple quals, uncached offsets and shortened
initial batches retain their previous behavior. PostgreSQL rewrote
`count(ctid)` in the tid benchmark to `count(*)`. A separate EXPLAIN
of `SELECT ctid FROM filt WHERE h<0` retained the early check.

The [initial version](heap6.csv) removed the check for both epochs.
In [Arrow force](heap6rev.csv) timestamp equality slowed from 1.412
to 1.529 ms. The [final version](heap7.csv) consults the node's actual
temporal layout. It preserves early checks for Arrow temporal values,
including explicit overrides. In [the reversed run](heap7rev.csv)
timestamp equality took 1.398 → 1.440 ms. Two [101-pair](times4.csv)
[repeats](times7.csv) against the original build gave 2.121 → 2.064 and
1.746 → 1.764 ms. The initial trials used 31 pairs and the final
comparisons 41 pairs. Eligible scans no longer print the Prefilter
line in EXPLAIN VERBOSE.

### Rejected heap reader experiments

DuckDB dispatches on physical width in
`src/storage/compression/fixed_size_uncompressed.cpp`. Three trials
against s7 used the existing general benchmark, 71 pairs at 150,000
rows in each layout. None shipped.

* Specializing packed 2, 4 and 8 byte copies once per page saved
  [7–8% on one column](width8.csv) but increased the three-column
  time by 10.0% and [8.0% in Arrow](width8rev.csv).
* Sharing the rare tuple walk outside the loop reduced code size
  from 36,655 to 25,007 bytes of heap.o text. The [two-column missing-value case](width9.csv) took
  1.103 → 1.288 ms and [1.126 → 1.307 ms](width9rev.csv).
* [Caching destination pointers and strides](width10.csv) helped
  three-column scans by 3.5% but added 4.3% to i2_filter8. The
  [reverse run](width10rev.csv) confirmed the tradeoff on i2_random.

## Combined controls and correctness

Each ratio is the median of the candidate/base ratios per query. The
driver checks result sets and plan node names, warms up three pairs,
alternates execution order on one CPU and uses EXPLAIN ANALYZE with
node timing, JIT and parallel query disabled. The CSV columns follow
socket order, including reversed runs. The [same-build control](base.csv)
uses two connections to s0. Most data comes from temporary tables.

| Workload | Rows | Pairs | Original first | Final first |
|---|---:|---:|---:|---:|
| 77 comparisons | 300,000 | 41 | [0.9408](combined.csv) | [0.9617](combinedrev.csv) |
| Same, repeat | 300,000 | 51 | [0.9259](quiet.csv) | [0.9449](quietrev.csv) |
| 382 general controls | 150,000 | 23 | [1.0050](general.csv) | [1.0000](generalrev.csv) |
| 9 PostGIS controls | 150,000 | 61 | [0.9982](spatial.csv) | [0.9896](spatialrev.csv) |
| Same, repeat | 150,000 | 51 | [1.0005](geo.csv) | [1.0018](georev.csv) |

General controls used auto both ways. Other reverse runs used Arrow
force. The first sweep shared the machine with release and correctness
tests. Some clients also shared a CPU during the initial reverse runs.
The repeats reduced contention. Of the 382 controls, 19 took over 1.5%
longer in both initial orders. [121 pairs](repeat4.csv) in [both
orders](repeat7.csv) and [101 further pairs](recheck.csv) in [both
orders](recheckrev.csv) found no case over that threshold in both of the
last two runs. The latter 19-query median ratios were 1.0043 and 1.0120.
Small changes in unrelated controls remain possible.

[The test log](tests.txt) covers 50 pg_vexec tests, 12 metamorphic cases,
14 PostGIS pack tests, and 243 PostgreSQL tests in each of installed,
off and explain. All passed. The pack ran with both libraries preloaded
and the two empty version update scripts for versions.sql described in
[pack.sh](../../../modules/vexec_postgis/test/pack.sh).
The clean PGXS build and timed build had
identical vexec.so text sections. [check.py](check.py) compared 360
ordered outputs to native PostgreSQL at three batch sizes across both
formats, including signed zeros, subnormals, infinities, NaNs, integer
endpoints and NULLs. All passed on the final build and again with
`USE_AVX2_WITH_RUNTIME_CHECK` undefined after postgres.h in k_compare.c.
The latter build also passed vexec_scan.

## Release suites

PostgreSQL's parallel schedule and PostGIS's configured core suite ran
from unmodified SQL and expected files. The first pass used
[PostgreSQL](pg7.csv) and PostGIS [auto](auto7.csv), [force](force7.csv)
and [off](off7.csv). The repeat ran the enabled modes in reverse build
order for [PostgreSQL](morepg.csv) and PostGIS [auto](moreauto.csv) and
[force](moreforce.csv). Each pair includes the entire suite on each
build. Round zero warms up each run. PostgreSQL and PostGIS ran on
disjoint cores but shared the machine. During parts of the first pass,
other validation jobs ran too.

Median wall seconds by build and median change within pairs are
different statistics. The middle half is the inclusive interquartile
range of paired changes. Positive means slower.

| Suite | Mode | Pairs | Baseline, s | Final, s | Within pairs | Middle half |
|---|---|---:|---:|---:|---:|---:|
| PostgreSQL | auto | 13 | 5.177 | 5.209 | +0.30% | −0.59% to +0.73% |
| PostgreSQL | force | 13 | 5.455 | 5.469 | −0.06% | −0.55% to +1.07% |
| PostgreSQL | off | 6 | 5.332 | 5.366 | +0.90% | +0.24% to +1.75% |
| PostGIS | auto | 12 | 8.285 | 8.270 | +1.10% | +0.04% to +2.53% |
| PostGIS | force | 12 | 8.448 | 8.281 | −0.22% | −1.26% to +0.74% |
| PostGIS | off | 1 | 8.049 | 7.992 | −0.70% | — |

The PostGIS auto median within pairs was positive in both passes
(+1.90% and +0.78%). The runs include database creation, psql, diff,
uninstall and cleanup. A [separate auto run](active.csv) on two other CPUs
with no other benchmark running recorded the test database's active
time. Median wall time excluding the final drop was 6.976 → 7.003 s
(+0.30% within pairs). Database active time was 6.024 → 6.049 s
(+0.38% within pairs). This includes DDL, query planning and execution.
The [full core repeat](activerev.csv) used fresh instances with the
starting order reversed on another CPU after the tickets follow-up.
It gave +0.06% wall and −0.06% active time over nine pairs. Across
all 15 isolated pairs the median changes were **+0.12% wall** (middle
half −0.05% to +0.43%) and **+0.05% active** (−0.08% to +0.38%).
These results leave a small auto-mode regression possible.

The PostGIS [runner timings](bodies.csv) are in milliseconds for
six individual files. In the first isolated run the largest median increase
was 19.5 ms in tickets. That shrank to 5 ms on the full core repeat.
This file includes a million-row table load,
a geometry query and a loop creating 1,500 tables. Repeating just
tickets and the uninstall checks on fresh clusters with reversed build
order gave [1.459 → 1.461 s](ticketsauto.csv) of database active time
in auto, a paired median of +0.15% across nine pairs. The corresponding
changes were −0.20% in [off](ticketsoff.csv) and +0.21% in
[force](ticketsforce.csv). All three interquartile ranges included zero.

The [first comparison](verified7.csv) and [reverse comparison](verifiedmore.csv)
include SHA256 digests of all 243 PostgreSQL and 137 PostGIS files in
each pair, including warmup. In PostgreSQL off, every byte matched.
In auto the only changes were seven fewer Prefilter lines across
select_parallel and union, plus the corresponding psql line counts.
In force there were 23 fewer such lines across join, select_parallel,
subselect and union. [verify.py](verify.py) checks the actual changes
line by line. Both revisions differed from the native expected output
in the same 31 PostgreSQL tests in auto and 86 in force.

PostGIS ran 137 configured core files plus two uninstall checks.
It excludes raster, topology, loader/dumper, SFCGAL, protobuf,
interrupt, upgrade and slow tests. All captured outputs matched
byte for byte between builds. Both had 3 differences from the release
expected files in auto and 9 in force. Replacing only Vec Seq Scan and
Vec Bitmap Heap Scan with their native names yielded the off outputs.
Neither release suite reported failures in off mode.

The repository's separate differential check exited nonzero on both
revisions at seed 191213. In each of PostgreSQL, Arrow and randomized
layouts, 228 PostgreSQL tests matched off, 7 had accepted differences
and 8 differed. They were collate.icu.utf8, explain, incremental_sort,
memoize, partition_prune, select_parallel, stats and subselect. Comparing
the two builds in the same layout again found only those 23 removed
Prefilter lines and adjusted psql counts. The two pg_vexec differential
tests matched off in all layouts.

## Reproduction

The local DuckDB source reference was `bdceff3c1f15dae2dff269d4fb7fcc41e09ab206`.
All timed queries ran on pg_vexec. The host was an AMD Ryzen 9 9955HX3D
with GCC 14.2. Build PostgreSQL 19.0 from the local `origin/REL_19_STABLE`
at `29552d60514c85a069245110f3754f21ea8be32e` with ICU 76.1,
libxml2, LZ4 and Zstd, without readline or assertions. Build the regression
directory and contrib/dblink. Install PostGIS 3.7.0 using the
[core build options](../2026-12-12-osm-refinement/README.md#reproduction).
The local archive had SHA256
`c22525edf5d3c838469430f7b74afcbca94c881472915692f127e8491365facd`.
GEOS was 3.13.1 and PROJ was 9.6.0.

Use separate PostgreSQL prefixes p0, p2, p5 and p7 with the same
postgres executable and pg_vexec at `140bda3`, `71c4c22`, `275bf9a`
and `6d07cde`. Build via [build.sh](../../../test/vexec/build.sh)
with the matching PG_CONFIG and VEXEC_SRC, skipping vexec_parquet
and vexec_flight. Use private socket directories s0, s2, s5 and s7,
C locale, UTF8, 256 MB shared_buffers, 384 MB temp_buffers, autovacuum
and fsync off on disposable instances, max_parallel_workers_per_gather
zero, checkpoint_timeout 1h and max_wal_size 4GB. Preload
`vexec_postgis,vexec` and create vexec, postgis and vexec_postgis.
For PostGIS release tests use separate instances r0 and r7.
Run the following commands from this directory.

```sh
export PGUSER=postgres PGDATABASE=postgres
g=../2026-12-12-aggregate-kernels/bench.py
prev=../2026-12-13-duckdb-in
gis=../2026-12-12-osm-refinement/postgis.py
python3 bench.py /tmp/s0 /tmp/s2 --rows 300000 --cpu 4 --pairs 25 --modes auto
python3 bench.py /tmp/s2 /tmp/s0 --rows 300000 --cpu 7 --pairs 41 --modes force --layout arrow
python3 bench.py /tmp/s2 /tmp/s5 --rows 300000 --cpu 4 --pairs 31 --modes auto
python3 bench.py /tmp/s5 /tmp/s2 --rows 300000 --cpu 7 --pairs 41 --modes force --layout arrow
python3 heap.py /tmp/s5 /tmp/s7 --rows 300000 --cpu 4 --pairs 41 --modes auto
python3 heap.py /tmp/s7 /tmp/s5 --rows 300000 --cpu 7 --pairs 41 --modes force --layout arrow
python3 check.py /tmp/s7
python3 "$g" /tmp/s0 /tmp/s7 --cpu 4 --pairs 23 --modes auto
python3 "$g" /tmp/s7 /tmp/s0 --cpu 6 --pairs 23 --modes auto
python3 bench.py /tmp/s0 /tmp/s7 --rows 300000 --cpu 4 --pairs 51 --modes auto
python3 bench.py /tmp/s7 /tmp/s0 --rows 300000 --cpu 7 --pairs 51 --modes force --layout arrow
python3 "$prev/spatial.py" /tmp/s0 /tmp/s7 --cpu 4 --pairs 51 --modes auto
python3 "$prev/spatial.py" /tmp/s7 /tmp/s0 --cpu 7 --pairs 51 --modes force --layout arrow
python3 summarize.py
```

For the release runs, set PG_REGRESS_SUITE to the built
`src/test/regress` directory and src to the configured PostGIS tree.
The drivers print the output directories for verify.py on stderr.
The first comparison used CPUs 10 and 11 for the PostGIS postmasters
and client. Repeat with the installation and socket arguments reversed,
seven PostgreSQL pairs with `--modes auto force` and six PostGIS pairs
per enabled mode. For the repeat, pass `--enabled-only` to verify.py and
reuse the first off directory.

```sh
taskset -c 0-3,8,9,12-15 python3 "$prev/postgres.py" "$PG_REGRESS_SUITE" /tmp/p0 /tmp/p7 --pairs 6
for mode in auto force off; do
    pairs=6
    if [ "$mode" = off ]; then pairs=1; fi
    taskset -c 11 python3 "$gis" "$src" /tmp/r0 /tmp/r7 --mode "$mode" --pairs "$pairs"
done
python3 verify.py "$pgdir" "$offdir" "$autodir" "$forcedir"
```

For the separate auto run, pin both PostGIS postmasters to CPU 5 and
run the following on CPU 6. This driver defers the database drop until
after reading active_time from pg_stat_database. It still runs the two
uninstall checks. The wall timer excludes the statistics query and the
final database drop, so these timings are kept separate.

```sh
taskset -c 6 python3 active.py "$src" /tmp/r0 /tmp/r7 --mode auto --pairs 6
# Fresh instances j7 and j0 on CPU 4 for the follow-up.
for mode in auto off force; do
    taskset -c 6 python3 active.py "$src" /tmp/j7 /tmp/j0 --mode "$mode" --tickets --pairs 9
done
taskset -c 6 python3 active.py "$src" /tmp/j7 /tmp/j0 --mode auto --pairs 9
```
