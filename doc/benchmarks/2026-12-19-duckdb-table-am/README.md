# ClickBench on native DuckDB storage and Parquet

On this host the median warm PostgreSQL sweep took **1.398 s with
vexec_duckdb on DuckDB 2.0.1 and 1.909 s with vexec_parquet**. DuckDB used
**2.13×** as much file space. Each comparison used a fresh load with the
same input order, rows and PostgreSQL queries. Each table was analyzed
separately.

## DuckDB 2.0.1

| Measurement | DuckDB | Parquet |
| --- | ---: | ---: |
| Median of seven 43-query sweeps, ms | 1,398.129 | 1,909.492 |
| Range of sweep totals, ms | 1,369.653–1,407.860 | 1,888.781–1,930.340 |
| File bytes | 1,845,506,048 | 868,362,587 |
| Q07, date extrema, ms | 3.854 | 0.455 |
| Q14, grouped distinct users, ms | 49.719 | 45.775 |
| Q23, multiple text filters, ms | 63.347 | 164.543 |
| Q24, wide top ten, ms | 35.241 | 107.659 |
| Q38, most frequent titles under filters, ms | 32.889 | 14.958 |

The [individual timings](timings-2.0.1.csv) show lower per-query medians
for Parquet on Q07, Q08, Q10, Q14, Q37 and Q38. The new DuckDB file was
21.6% smaller than the one written by 1.5.3. Upgrading leaves existing
files unchanged.

## DuckDB 1.5.3

| Measurement | DuckDB | Parquet |
| --- | ---: | ---: |
| Median of seven 43-query sweeps, ms | 1,436.156 | 1,913.900 |
| Range of sweep totals, ms | 1,423.553–1,497.257 | 1,889.333–1,956.309 |
| File bytes | 2,353,541,120 | 868,362,587 |
| Q07, date extrema, ms | 3.660 | 0.451 |
| Q14, grouped distinct users, ms | 51.560 | 44.101 |
| Q23, multiple text filters, ms | 65.787 | 164.648 |
| Q24, wide top ten, ms | 38.947 | 107.687 |
| Q38, most frequent titles under filters, ms | 42.759 | 14.638 |

In the [original run](timings.csv), Parquet was faster on Q07, Q08, Q14,
Q37 and Q38. It can answer Q07 from metadata. A separate Q24 EXPLAIN
ANALYZE showed 16 workers launched,
a vexec_duckdb batch source, and a bounded sort fetching late columns by TID.

## Reproduction and checks

Follow the [module's benchmark instructions](../../../modules/vexec_duckdb/README.md#clickbench-comparison).
Both runs used PostgreSQL 19.0, pg_accel based on 38010ee with this module,
Arrow 26.0.0, an AMD Ryzen 9 9955HX3D with 16 physical
cores and a local Unix socket. The input file had 10,000,000 rows in 82
Parquet row groups and SHA-256
`166352e123c67b7909f82441a64a078aec314803a7d64ebac32b1c2e9aa72388`.
The DuckDB table was loaded in a single serial INSERT SELECT. The benchmark
used the same persistent psql session for both tables, one warmup sweep
each, then seven alternating pairs, Parquet first in odd measured rounds.
The 16 persistent vexec workers belonged to the benchmark database.
Worker reuse matters because opening the native database costs time in
each new process. These results describe warm reads, excluding load time.
Both CSV files record client milliseconds for each query in each measured
sweep. Sum the 43 timings for each round first, then take the median of
those seven totals. The individual query figures above are medians.

The driver compared the result text for both tables. Q18, Q19, Q25, Q31,
Q32, Q33, Q39, Q40 and Q41 had differences in at least one round in both
runs. Q22 also differed in the 1.5.3 run. Separate executions with
additional ordering for ties or unordered LIMIT matched in every case.
The timed SQL was unchanged. A separate serial
`COPY (SELECT * FROM ... ) TO STDOUT (FORMAT binary)` with vexec off
also produced identical SHA-256 hashes across all 105 columns and rows,
`d2837cb4ea0530e36747b7accc7b8173b2edfd6a977ef1184319a8103c2bc253`.
