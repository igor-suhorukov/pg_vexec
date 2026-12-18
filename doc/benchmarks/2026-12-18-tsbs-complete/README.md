# Complete TSBS query benchmark on PostgreSQL 19

Across all 45 cases, pg_vexec reduced the sum of median server times
from **224.721 s to 61.937 s (3.63×)**. The IoT queries accounted for
93% of the time saved. The benchmark covered seven days of simulated
data for 4,000 hosts and 4,000 trucks.

The DevOps and IoT subtotal counts each of the 29 distinct query templates
once. The full total also includes the 16 cases on the separate CPU-only
dataset. This local comparison gives each case equal weight in the sum
of medians.

| Workload | Cases | pg_vexec off | pg_vexec auto | Speedup | Auto faster |
| --- | ---: | ---: | ---: | ---: | ---: |
| DevOps | 16 | 12.819 s | 7.775 s | 1.65× | 38/64 |
| IoT | 13 | 199.213 s | 47.914 s | 4.16× | 41/52 |
| CPU-only | 16 | 12.688 s | 6.248 s | 2.03× | 42/64 |
| DevOps and IoT | 29 | 212.033 s | 55.689 s | 3.81× | 79/116 |
| All three workloads | 45 | 224.721 s | 61.937 s | 3.63× | 121/180 |

For average daily driving time, the median fell from 61.824 s to 9.177 s.
In all four measured pairs, the `off` plan used a serial scan and a nested
loop that rejected 1,042,482,656 candidate matches. The `auto` plan used
seven workers with vectorized aggregation and a hash join. These timings
include the effect of the planner choosing different algorithms and
worker counts.

Two cases were slower in all four timed pairs. The DevOps hourly average
for one CPU metric took 2.055 s in `off` and 2.744 s in `auto`. The IoT
`long-driving-sessions` query took 4.019 s and 4.331 s respectively.
The detailed tables include every result, including slower index lookups.

All 180 timed pairs agreed on row counts. Of these, 172 matched exactly
after accounting for row order. The remaining eight pairs were the IoT
load and fuel averages. Their largest absolute difference was
`4.08e-13`. All 45 warmup pairs also passed the same checks.

## All 45 cases

The times below are medians of four timed runs per mode. The final
column counts pairs in which `auto` took less server time.

### DevOps

| Query | Off (ms) | Auto (ms) | Speedup | Auto faster |
| --- | ---: | ---: | ---: | ---: |
| `cpu-max-all-1` | 14.634 | 16.244 | 0.90× | 2/4 |
| `cpu-max-all-32-24` | 916.208 | 812.154 | 1.13× | 2/4 |
| `cpu-max-all-8` | 121.263 | 119.590 | 1.01× | 2/4 |
| `double-groupby-1` | 2,054.579 | 2,744.405 | 0.75× | 0/4 |
| `double-groupby-5` | 2,656.782 | 505.706 | 5.25× | 4/4 |
| `double-groupby-all` | 3,563.852 | 569.144 | 6.26× | 4/4 |
| `groupby-orderby-limit` | 2,887.778 | 2,550.635 | 1.13× | 2/4 |
| `high-cpu-1` | 10.013 | 2.832 | 3.54× | 2/4 |
| `high-cpu-all` | 460.524 | 301.202 | 1.53× | 4/4 |
| `lastpoint` | 11.253 | 6.847 | 1.64× | 4/4 |
| `single-groupby-1-1-1` | 13.896 | 14.203 | 0.98× | 2/4 |
| `single-groupby-1-1-12` | 24.182 | 24.562 | 0.98× | 2/4 |
| `single-groupby-1-8-1` | 80.369 | 102.890 | 0.78× | 2/4 |
| `single-groupby-5-1-1` | 0.208 | 0.204 | 1.02× | 2/4 |
| `single-groupby-5-1-12` | 2.670 | 2.848 | 0.94× | 2/4 |
| `single-groupby-5-8-1` | 1.058 | 1.046 | 1.01× | 2/4 |

### IoT

| Query | Off (ms) | Auto (ms) | Speedup | Auto faster |
| --- | ---: | ---: | ---: | ---: |
| `avg-daily-driving-duration` | 61,824.090 | 9,177.184 | 6.74× | 4/4 |
| `avg-daily-driving-session` | 39,503.886 | 11,683.634 | 3.38× | 4/4 |
| `avg-load` | 2,518.285 | 901.470 | 2.79× | 4/4 |
| `avg-vs-projected-fuel-consumption` | 4,937.283 | 2,002.678 | 2.47× | 4/4 |
| `breakdown-frequency` | 35,212.552 | 6,360.820 | 5.54× | 4/4 |
| `daily-activity` | 42,864.552 | 7,560.950 | 5.67× | 4/4 |
| `high-load` | 16.564 | 8.669 | 1.91× | 3/4 |
| `last-loc` | 16.254 | 8.200 | 1.98× | 4/4 |
| `long-daily-sessions` | 8,259.888 | 5,843.096 | 1.41× | 4/4 |
| `long-driving-sessions` | 4,018.848 | 4,331.380 | 0.93× | 0/4 |
| `low-fuel` | 13.567 | 11.600 | 1.17× | 1/4 |
| `single-last-loc` | 0.500 | 0.448 | 1.12× | 2/4 |
| `stationary-trucks` | 26.998 | 24.170 | 1.12× | 3/4 |

### CPU-only

| Query | Off (ms) | Auto (ms) | Speedup | Auto faster |
| --- | ---: | ---: | ---: | ---: |
| `cpu-max-all-1` | 8.492 | 8.214 | 1.03× | 2/4 |
| `cpu-max-all-32-24` | 475.697 | 715.257 | 0.67× | 2/4 |
| `cpu-max-all-8` | 43.526 | 63.554 | 0.68× | 2/4 |
| `double-groupby-1` | 2,135.360 | 1,945.216 | 1.10× | 4/4 |
| `double-groupby-5` | 2,757.961 | 533.758 | 5.17× | 4/4 |
| `double-groupby-all` | 3,735.332 | 604.546 | 6.18× | 4/4 |
| `groupby-orderby-limit` | 3,007.350 | 2,042.932 | 1.47× | 3/4 |
| `high-cpu-1` | 4.599 | 3.387 | 1.36× | 2/4 |
| `high-cpu-all` | 479.339 | 299.388 | 1.60× | 4/4 |
| `lastpoint` | 15.510 | 7.612 | 2.04× | 4/4 |
| `single-groupby-1-1-1` | 0.958 | 0.872 | 1.10× | 2/4 |
| `single-groupby-1-1-12` | 15.312 | 10.553 | 1.45× | 2/4 |
| `single-groupby-1-8-1` | 4.170 | 8.300 | 0.50× | 2/4 |
| `single-groupby-5-1-1` | 0.226 | 0.214 | 1.06× | 2/4 |
| `single-groupby-5-1-12` | 3.083 | 3.110 | 0.99× | 2/4 |
| `single-groupby-5-8-1` | 1.190 | 1.188 | 1.00× | 1/4 |

## Workloads and data

The [TSBS query generator at `e0bac4d8fe42`](https://github.com/timescale/tsbs/blob/e0bac4d8fe421b61b75cdf1a3d0d93901b3942b5/cmd/tsbs_generate_queries/main.go)
lists 45 combinations of workload and query type. We generated SQL for
every combination with seed 123, scale 4,000 and the TimescaleDB dialect
with separate tag tables and native PostgreSQL time bucketing enabled.
The underlying simulators used the same seed and scale, a ten-second
sampling interval and a seven-day window starting January 1, 2025 UTC.

| Workload | Simulated devices | Measurement tables | Rows loaded |
| --- | ---: | ---: | ---: |
| DevOps | 4,000 hosts | 9 | 2,177,280,000 |
| IoT | 4,000 trucks | 2 | 435,653,834 |
| CPU-only | 4,000 hosts | 1 | 241,920,000 |
| **Total** | | **12** | **2,854,853,834** |

- **DevOps** measures CPU, disk, disk I/O, kernel, memory, network, Nginx,
  PostgreSQL and Redis. All nine tables contain 241,920,000 rows each.
  The upstream DevOps queries read CPU measurements and host tags.
  The other eight tables contribute to the load and storage footprint.
- **IoT** contains 217,821,650 readings and 217,832,184 diagnostics. The
  generator simulates missing fields, missing records and delayed batches.
  We preserved these, including one reading exactly at the January 8 UTC
  end boundary. The 4,000 distinct truck names occur in 32,288 combinations
  of metadata values, including incomplete tags. A query that returns the
  latest value for each tag ID can return several rows for one truck.
- **CPU-only** uses a separate simulation. We ran its 16 cases again on
  the same PostgreSQL instance as the other two workloads. The
  [earlier CPU-only study](../2026-12-18-tsbs/README.md) used a different
  cache state and six measured pairs. Its timings are excluded here.

The DevOps and IoT loader reads the upstream Go simulators and writes
PostgreSQL binary COPY streams. We checked the first 120,000 records of
each workload against the TSBS command-line serializer and matched every
batch count to the PostgreSQL COPY log. The CPU-only loader uses the
previously generated seven daily Parquet files. All timed queries run
on PostgreSQL heaps.

## Execution and checks

PostgreSQL 19 `REL_19_STABLE` at `29552d60514` and pg_vexec `27f309f`
ran on one AMD Ryzen 9 9955HX3D. The PostgreSQL container used CPUs 0–7
and a 42 GiB memory limit. Settings included 4 GiB shared buffers,
128 MiB `work_mem`, up to seven workers per Gather, JIT off and UTC.
The server chose plans and worker counts independently for each mode.
The host was shared. Data generation continued on separate CPUs during
some runs. Bulk loads ran between groups of timed queries.

Each workload had its own schema. The unlogged measurement tables had
BRIN indexes on time with 64 pages per range. The CPU, readings and
diagnostics tables also had B-trees on `(tags_id, time DESC)`. The loader
ran `VACUUM ANALYZE` before querying each dataset. The generated IoT SQL
still calls `time_bucket` for ten-minute and 24-hour intervals. A SQL
function maps those fixed widths to PostgreSQL `date_bin` with a UTC
midnight origin. We used the generated queries unchanged.

A single local client ran each query first in a warmup pair and then in
four timed pairs. A pair used identical SQL in both modes. We alternated
the order so each mode ran first twice. We kept the caches between runs.
`auto_explain` recorded server execution time including sending the rows,
with buffer counts enabled and per-node timing disabled. Totals sum the
unrounded median for each case. Data generation, ingestion, indexing,
planning and answer verification are outside the query timer.

The driver checked row counts and SHA-256 hashes of complete results.
It sorted unordered results bytewise while retaining duplicates. It also
checked day order for `daily-activity`, whose other columns can tie on the
day. For two IoT queries returning floating-point averages, the verifier
checks all grouping keys exactly and allows absolute or relative error
up to `1e-9` in the final averages. CPU-only answers were also checked
against the preceding PostgreSQL `off` reference run.

## Reproduce the measurements

The [archive](measurements.tar.gz) contains the SQL, measurement scripts,
data generation and loading logs, plans, samples and answer digests.
To verify the results and recompute the tables with Python 3.11 or later,
extract it in a fresh directory and run the verifier.

```sh
tar xzf measurements.tar.gz
python3 tsbs/verify.py
```

For a fresh run, use local Git checkouts containing the revisions above
and check out TSBS at `e0bac4d8fe421b61b75cdf1a3d0d93901b3942b5`.
The run used Go 1.27.5, NumPy 2.5.5, PyArrow 26.0.1 and Zstandard 1.5.6.
The scripts also require Docker, ICU 76 headers and the local
`pg_accel/vexec-dev:postgis370-verify` build image with
Arrow C++ 26 and the ICU 76 libraries. Allow about 500 GB of free space
for the generated data, databases, indexes and temporary files. The
repeat script generates and loads each dataset before timing it. It
does not attempt to recreate the original cache state.

```sh
cd tsbs
bash reproduce.sh /path/to/pg_accel /path/to/postgres /path/to/tsbs
```
