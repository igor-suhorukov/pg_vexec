# Querying PostgreSQL trace spans in Parquet

A lookup by eight-byte span ID took 6.2 ms on `main`, down from 44.8 ms.
The same files also ran faster for time windows, grouping and node reports.
These results cover CPU execution on two branches of pg_vexec.

The [follow-up measurements](windows.md) cover time filters that can
use exact row-group statistics for counts and grouped reports.
See the [binary and grouping benchmarks](batches.md) for the subsequent
changes to ID length sums, lookups and counts by span type.
The [grouping measurements](groups.md) cover constant database IDs,
repeated text keys and the filtered node report.

## Reading a capture

Preload `vexec,vexec_parquet` on PostgreSQL 19. In a scratch database,
point [setup.sql](setup.sql) at a directory of completed trace files visible
to PostgreSQL. Use a fixed set of files while comparing results.

```sh
psql -X -v traces=/data/traces/ -f setup.sql
```

The external table declares a subset of the trace fields.
Eight-byte span IDs map to `bytea`, sixteen-byte trace IDs to `uuid`,
unsigned span types to `smallint`, and nanosecond UTC times to
`timestamptz` at PostgreSQL's microsecond resolution. For a known span,
supply its 16 hex digits to `decode`.

```sql
SET vexec.mode = auto;
SET vexec.batch_format = arrow;
EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, TIMING OFF)
SELECT name, start_time, end_time FROM trace_spans
WHERE span_id = decode('0102030405060708','hex');
```

Look for a vector scan with a kernel step for equality. The source retains
the Arrow buffer and supplies offsets for fixed-width binary IDs. The executor
can compare the bytes and compute lengths in a batch. For native unsigned
integer columns the source widens directly to the inferred SQL width.
Nanoseconds round down, including before 1970. Exact footer maxima use
the same conversion as individual rows.

A new session with cached footer indexes can project top-level fields even
when the file also has lists, maps or structures. Selecting a nested field
still needs the full schema. To inspect this optimization in a fresh session
after setup, disable parallel workers for the diagnostic query.

```sql
SET vexec.mode = auto;
SET max_parallel_workers_per_gather = 0;
SELECT sum(span_type) FROM trace_spans;
SELECT footers_projected, projections_refused FROM vexec_parquet.scan_stats();
```

## Measurements

On `main` we compared `726fd5e` with `2df92e0`. The second comparison used
`e5954f6` as the baseline and `e7a39ed` as the candidate. Both used the
same PostgreSQL 19.0 build from `REL_19_STABLE` at `29552d60514`, Arrow C++
26.0.0, GCC 14.2 and an AMD Ryzen 9 9955HX3D. CUDA was disabled.

The input consisted of 21 Parquet files captured on PostgreSQL 19.0.
They contained 215 physical columns, 1,000,000 spans from pgbench and
14 from monitoring statements. The runner checked all seven answers on
both builds against the baseline's row executor. The table shows median
execution milliseconds from 15 alternating pairs after warm-up on CPU 13.
Planning time is excluded. [Per-pair timings](spans.csv) also include
a separate run with server affinity set to CPUs 0–15.

| Query | main before | main after | Speedup | e5954f6 | e7a39ed | Speedup |
|---|---:|---:|---:|---:|---:|---:|
| Group by span type | 15.084 | 7.888 | 1.91× | 22.964 | 11.337 | 2.03× |
| Time window | 22.476 | 15.450 | 1.45× | 21.952 | 14.986 | 1.46× |
| Sum span and parent ID lengths | 72.071 | 13.274 | 5.43× | 74.729 | 14.431 | 5.18× |
| Find one span ID | 44.753 | 6.155 | 7.27× | 54.854 | 6.014 | 9.12× |
| Group plan nodes in a time range | 41.731 | 29.744 | 1.40× | 42.370 | 32.319 | 1.31× |
| Group by database OID | 11.230 | 3.805 | 2.95× | 11.140 | 3.108 | 3.58× |
| Sum node row counts | 12.178 | 6.189 | 1.97× | 8.816 | 4.191 | 2.10× |

### Repeating the comparison

The trace writer recorded every statement and plan node with nanosecond
timestamps. It wrote only spans to Parquet, used a 256 MB queue and
rotated files every three seconds. OTLP export was disabled.
A first run at 5,500 transactions/s with the default
queue dropped records and was excluded. The measured capture at 2,500
transactions/s had no new drops. Rotation and statement times vary across
runs. The files contain random identifiers and are not included here.

```sh
echo 'SELECT sum(i) FROM generate_series(1,32) AS i WHERE i % 3 <> 0;' > workload.sql
pgbench -n -c 2 -j 2 -t 100000 -R 2500 -f workload.sql postgres
```

After the queue drains and files rotate, copy the completed files to a
fixed directory. Use two servers with the same settings, user and database
name. Run the following from this directory with Python 3 and psql in PATH.

```sh
export PGUSER=postgres PGDATABASE=bench
for host in /tmp/before /tmp/after; do
  psql -X -h "$host" -v traces=/data/traces/ -f setup.sql
done
python3 measure.py /tmp/before /tmp/after --pairs 15 > timings.csv
```

Round −1 is a warm-up. Arm 0 is the baseline and arm 1 the candidate.
[measure.py](measure.py) uses `auto`, Arrow batches, 64 MB work memory,
JIT off and zero parallel workers per gather. It selects an actual ID
and derives time bounds from the capture. Workloads with broader schemas,
other encodings or different distributions can have different costs.

## Regression checks

The [PostgreSQL driver](../2026-12-13-duckdb-in/postgres.py) ran the 243-test
parallel schedule. The [PostGIS driver](../2026-12-13-duckdb-comparisons/active.py)
ran the 139-test core suite from PostGIS 3.7.0. All output files matched
their branch baselines byte for byte. Both builds passed the upstream suites
in `off`. Relative to upstream expected output, both had the same 31 and 86
PostgreSQL differences and 3 and 10 PostGIS differences in `auto` and
`force` respectively.

The table reports the median of paired percentage changes. Positive means
slower. PostgreSQL uses schedule wall time, PostGIS uses database active time.
The [individual pairs](suites.csv) exclude the initial warm-ups. Each PostgreSQL
cell contains five pairs. PostGIS has three pairs in `off`, eight on `main`
and seven for the second comparison in the enabled modes. The additional
simultaneous runs are reported separately.

| Build | Suite | off | auto | force |
|---|---|---:|---:|---:|
| main | PostgreSQL | +2.22% | −0.23% | −1.40% |
| main | PostGIS | +2.41% | −2.70% | −1.06% |
| e7a39ed | PostgreSQL | +1.70% | +0.13% | +0.89% |
| e7a39ed | PostGIS | +6.44% | +4.92% | +1.07% |

The machine was shared. In particular, PostGIS timings for the second build rose
even with vector execution off. A separate build logged each binding of the
new bytea kernels. The PostGIS suite in `auto` and `force` bound none of them,
and a bytea control query bound all four. Neither upstream suite loads
`vexec_parquet`.

To control for changing load, the second build ran six more pairs in each
enabled mode ran simultaneously on CPUs 10 and 13. The servers swapped
cores between pairs. The median change was +0.47% in `auto` and +0.23% in
`force`. The answers matched in all 12 pairs.

With Parquet preloaded, all 64 executor regressions on `main` and 62 on
`e7a39ed` passed. Each also passed 12 metamorphic cases, client
checks, 23 Parquet tests and five isolation tests.

### ClickBench

The [paired driver](../2026-12-22-local/click.py) ran the [43 queries](../2026-12-22-local/pg-query-body.sql)
against the same 10,000,000-row Parquet file on both servers. Its SHA-256
is `166352e123c67b7909f82441a64a078aec314803a7d64ebac32b1c2e9aa72388`.
The table definition is `click-setup.sql` in the [benchmark archive](../2026-12-22-dynamic-pruning/measurements.zip).
The table had 16 parallel workers and was analyzed before cloning. The
servers used CPUs 0–15, Arrow batches, 64 MB work memory, 16 workers per
gather, 16 pool workers, 2176 MB exchange memory, aggregate splitting off
and JIT off.

The [query results](clickbench.csv) give execution medians of seven
alternating pairs after warm-up. Separate answer checks used deterministic
tie breakers for LIMIT. Plan shapes compare operators, custom providers,
aggregate strategies, partial modes and planned worker counts.

All 172 baseline/candidate comparisons returned identical answers and
plan shapes. The totals sum the 43 per-query medians in milliseconds.
The last column takes the median percentage change in the [seven pairs
of totals](clickbench-pairs.csv), summing each round separately.

| Build | Mode | Baseline | Candidate | Change | Median paired change |
|---|---|---:|---:|---:|---:|
| main | auto | 2377.308 | 2365.160 | −0.51% | −0.02% |
| main | force | 2342.467 | 2373.045 | +1.31% | +0.59% |
| e7a39ed | auto | 2404.687 | 2404.903 | +0.01% | −0.40% |
| e7a39ed | force | 2284.748 | 2286.558 | +0.08% | +0.57% |

For queries above 1 ms in the baseline, either a 5% increase in median
execution time or a median paired increase above 5% triggered 19 extra
pairs. The repeat columns in the query CSV keep these separate from the
original comparison.

Of 32 repeats, four paired medians exceeded +5%, all for Q3 and Q8.
Their baseline execution times were under 5 ms. A final check restarted
all servers in reverse order, swapped which server ran first and measured
51 more pairs of each query in both modes. All changes in the CSV use the
original baseline as the denominator.

| Build | Mode | Q3 after restart | Q8 after restart |
|---|---|---:|---:|
| main | auto | −2.86% | +3.23% |
| main | force | −1.59% | +3.68% |
| e7a39ed | auto | −3.88% | −3.19% |
| e7a39ed | force | −1.57% | +2.09% |

Q3 ran faster in all four comparisons after the restart. Q8 took up to
3.68% longer on three of them and ran faster on the fourth. The shared
host and the variation between runs limit how precisely these measurements
can distinguish small performance changes from noise.
