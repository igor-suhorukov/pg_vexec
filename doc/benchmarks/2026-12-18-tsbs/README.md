# TSBS CPU-only on PostgreSQL 19

For seven days of readings from 4,000 simulated hosts on one PostgreSQL
server, the sum of median server times fell from
**12.537 s to 3.842 s (3.26×)**. The three hourly averages by host and
the query for the five latest one-minute buckets accounted for **96% of
the time saved**. All four ran faster in `auto` in every measured pair.

The largest speedup came from averaging all ten metrics by host and hour
over a 12-hour window. Both modes returned 52,000 rows in each timed run.
Filtering for CPU usage above 90% across all hosts returned 1.56 to 1.67
million rows per run and took 452.57 ms in `off` and 267.47 ms in `auto`.

## All 16 query types

The first two timing columns give median server times. **Auto faster**
counts pairs where `auto` took less server time. For the indexed
queries, the final column shows a separate check with the same parameters
warmed once in each mode and the measurement order reversed. These
66 extra pairs are excluded from the total.

Cache order mattered for small lookups. The per-minute maxima for eight
hosts over one hour (`single-groupby-1-8-1`) took 3.02 ms in `off` and 5.52 ms
in `auto`. After warming each parameter set, both took about 0.93 ms.
All 96 timed pairs, 16 warmup pairs and 66 additional pairs matched the
earlier PostgreSQL result counts and hashes.

| TSBS query type | Off (ms) | Auto (ms) | Speedup | Auto faster | Warm off / auto (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| `single-groupby-1-1-1` | 0.764 | 0.620 | 1.23× | 3/6 | 0.130 / 0.129 |
| `single-groupby-1-1-12` | 9.203 | 7.348 | 1.25× | 3/6 | 2.183 / 2.004 |
| `single-groupby-1-8-1` | 3.018 | 5.517 | 0.55× | 3/6 | 0.932 / 0.935 |
| `single-groupby-5-1-1` | 0.212 | 0.212 | 1.00× | 3/6 | 0.146 / 0.147 |
| `single-groupby-5-1-12` | 3.069 | 3.295 | 0.93× | 3/6 | 2.425 / 2.399 |
| `single-groupby-5-8-1` | 1.429 | 1.416 | 1.01× | 3/6 | 1.038 / 1.042 |
| `cpu-max-all-1` | 5.824 | 6.456 | 0.90× | 3/6 | 1.558 / 1.569 |
| `cpu-max-all-8` | 38.180 | 42.933 | 0.89× | 3/6 | 12.896 / 12.976 |
| `cpu-max-all-32-24` | 339.779 | 207.779 | 1.64× | 3/6 | 216.767 / 141.300 |
| `double-groupby-1` | 2,125.400 | 930.959 | 2.28× | 6/6 | — |
| `double-groupby-5` | 2,700.566 | 541.216 | 4.99× | 6/6 | — |
| `double-groupby-all` | 3,627.020 | 598.088 | 6.06× | 6/6 | — |
| `groupby-orderby-limit` | 3,209.045 | 1,215.863 | 2.64× | 6/6 | — |
| `high-cpu-1` | 3.272 | 4.389 | 0.75× | 3/6 | 1.413 / 1.409 |
| `high-cpu-all` | 452.573 | 267.471 | 1.69× | 6/6 | — |
| `lastpoint` | 17.627 | 8.689 | 2.03× | 6/6 | 11.413 / 6.030 |
| **Total** | **12,536.9800** | **3,842.2525** | **3.26×** | 66/96 | — |

## How to read the numbers

The Time Series Benchmark Suite (TSBS) generator produced CPU readings for
4,000 hosts every ten seconds from January 1 through 7, 2025 UTC. Each
reading contains ten CPU metrics. We used the `cpu-only` workload with seed
123 and [TSBS revision `e0bac4d`](https://github.com/timescale/tsbs/tree/e0bac4d8fe421b61b75cdf1a3d0d93901b3942b5).
The query generator used the TimescaleDB dialect with native PostgreSQL
time bucketing and a separate tags table. This is a local comparison with
a custom timer.

- **Server.** PostgreSQL 19 `REL_19_STABLE` at `29552d60514` with pg_vexec
  `6cbc3e7` on an AMD Ryzen 9 9955HX3D. The container used CPUs 0–7
  and a 42 GiB memory limit. PostgreSQL had 4 GiB shared buffers,
  128 MiB `work_mem`, up to seven local workers per Gather and JIT off.
- **Storage.** Both modes queried the same unlogged PostgreSQL heap with
  a B-tree on `(tags_id, time DESC)` and a BRIN index on `time` with 64
  pages per range. Parquet served only as input to the load. Loading,
  index creation and `VACUUM ANALYZE` finished before timing.
- **Timing.** One local psql connection ran identical SQL in each pair.
  Each type had one warmup pair and six measured pairs. Each mode ran
  first three times. Server durations from `auto_explain` include sending
  the result rows. Buffer counts were on and per-node timing was off.
  Totals sum the 16 unrounded medians. Speedups divide `off` by `auto`.
- **Answers.** The driver compared row counts and SHA-256 hashes of complete
  results outside the timed queries. It sorted the two unordered high-CPU
  results bytewise, retaining duplicates. All other checks preserved order.

## Recheck the run

The [measurement archive](measurements.tar.gz) contains SQL, execution
plans, individual timings, result hashes, the loader and the benchmark
scripts. To verify the pairs against the earlier PostgreSQL `off` answers
and recompute the medians, run the following commands in this directory.
The reference run used PostgreSQL `5c839a2a08b9` and pg_vexec `46f4fea`.

```sh
tar xzf measurements.tar.gz
python3 tsbs/verify.py
```

To repeat the benchmark, use the two TSBS generators at the revision
above, Python 3.11 or later, PyArrow and NumPy. The archive omits the
2.42 GB of input data. The fixture used Go 1.27.5 and PyArrow 26.0.1.
The build script expects the local `pg_accel/vexec-dev:postgis370-verify`
image with Arrow C++ 26 and ICU 76 libraries, and ICU 76 headers under
`/usr/include/unicode` on the host.

```sh
cd tsbs
cp SHA256SUMS expected.sha256
bash generate.sh
sha256sum -c expected.sha256
python3 prepare.py
bash reproduce.sh /path/to/pg_accel /path/to/postgres
```
