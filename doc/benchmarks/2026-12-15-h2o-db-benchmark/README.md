# H2O.ai Database-like Ops on PostgreSQL heaps

On 10 million rows, automatic batch execution sped up all 14 GROUP BY cases. The highest gain was **3.87×** for three sums over roughly one million integer groups on shuffled data. All ten JOIN cases kept PostgreSQL's hash join in `auto`. Forcing a vector hash join took longer on both input orders at all three right-hand cardinalities.

The [follow-up study](optimizations.md) measures three executor improvements and records the PostgreSQL, PostGIS, and ClickBench regression checks.

## Workload

The data came from DuckDB Labs' H2O.ai generators at revision `8bcbaa3bd952a14a236b2fe42dc3c3aea486c6fd`, using R 4.4.3 and data.table 1.17.0. The run covered the five basic GROUP BY queries and all five JOIN queries at the smallest published scale. The group input and the left side of every join had 10 million rows. The right sides had 10, 10,000 or 10 million rows. Every fixture used 0% NULL inputs. G1–G5 used the default grouping factor `K=100`. G5 also ran with `K=10` and `K=2` to vary cardinality with the same SQL, key type and row count. [H2O.ai benchmark](https://h2oai.github.io/db-benchmark/), [DuckDB Labs benchmark](https://duckdblabs.github.io/db-benchmark/), [Pinned source](https://github.com/duckdblabs/db-benchmark/tree/8bcbaa3bd952a14a236b2fe42dc3c3aea486c6fd)

The shuffled tables retain the generator's random order. Each sorted table copies the same rows in order of the query's grouping or join key. Both join sides are sorted on that key. DuckDB Labs' upstream sorted left input uses one lexicographic order across all integer keys. Sorting the loaded rows by the actual query key also keeps the payload tied to its original keys. The PostgreSQL fixture uses `text` for strings, `integer` for integer columns, and `double precision` for the decimal measures. The tables were analyzed, stored as unlogged heaps without indexes, and used C collation.

## Measurement

One instance of PostgreSQL 19.0 at `29552d60514c85a069245110f3754f21ea8be32e` ran pg_vexec at `98ba86b` with GCC 14.2 on an AMD Ryzen 9 9955HX3D. The server was pinned to logical CPU 8. The session used the native planner, JIT off, no parallel query workers, 256 MiB `work_mem`, a hash memory multiplier of 2, and 512 MiB of shared buffers. Each layout and query had one warmup per mode and six measured rounds covering every ordering of `off`, `auto` and `force`.

Timings are the server's execution times from `EXPLAIN (ANALYZE, BUFFERS, SETTINGS, TIMING OFF, FORMAT JSON)` after warmup. Fixture generation, loading, physical sorting, planning and transferring result rows to a client are outside the timed interval. The upstream harness times answer materialization into a table. Its absolute times use a different metric. The saved plans record the actual operators used in each mode. The answer checks run the original SELECT into a table in a separate execution, compare groups by key with a tolerance for floating-point reductions, and compare join row counts and two order-independent hashes over complete output rows.

## Results

Each timing cell shows median server execution time in `off / auto / force` order. The speedup columns divide `off` by `auto` for each layout. The archive contains 432 measured executions. All 72 answer checks passed.

### GROUP BY

| Query | Key | Distinct groups | Shuffled, ms | Sorted, ms | Auto speedup shuffled / sorted |
| --- | --- | ---: | ---: | ---: | ---: |
| G1 | `id1` text | 100 | 897.8 / 512.2 / 486.8 | 764.7 / 334.3 / 326.0 | 1.75× / 2.29× |
| G2 | `id1, id2` text | 10,000 | 1,137.2 / 1,001.7 / 1,010.6 | 1,038.7 / 535.8 / 535.5 | 1.14× / 1.94× |
| G3 | `id3` text | 100,000 | 2,889.7 / 905.4 / 959.9 | 1,052.6 / 564.9 / 534.9 | 3.19× / 1.86× |
| G4 | `id4` int | 100 | 999.9 / 578.6 / 365.3 | 902.4 / 593.1 / 386.9 | 1.73× / 1.52× |
| G5-K100 | `id6` int | 100,000 | 1,683.2 / 466.4 / 462.2 | 854.0 / 365.5 / 356.4 | 3.61× / 2.34× |
| G5-K10 | `id6` int | 999,965 | 3,558.7 / 920.0 / 935.6 | 1,179.8 / 432.4 / 428.7 | 3.87× / 2.73× |
| G5-K2 | `id6` int | 4,322,014 | 4,177.9 / 1,590.6 / 1,591.2 | 2,473.0 / 878.2 / 870.7 | 2.63× / 2.82× |

Sorting reduced the `auto` runtime of G5 at every cardinality. At about one million groups it went from 920.0 to 432.4 ms. PostgreSQL's row aggregate also benefited from sorting, which accounts for the smaller relative gain in that case. At 4.32 million groups, `auto` took 1,590.6 ms shuffled and 878.2 ms sorted. G4's `auto` plan used a row scan below `VecAgg`. Its `force` plan used `VecScan` and ran about 1.5× faster than `auto` in either layout.

Separate verbose plans show how the aggregate processed the sorted keys. In G1, `VecAgg` reused the preceding row's group for 9.997 million rows on sorted input and 100,172 on shuffled input. For G5 at about one million groups, it formed about one million key runs on sorted input and reused the preceding group for about nine million rows. On shuffled input it reported nine million direct group array hits.

### JOIN

| Query | Key and join | Distinct RHS keys | Output rows | Shuffled, ms | Sorted, ms | Auto speedup shuffled / sorted |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| J1 | `id1` int, inner | 10 | 8,998,860 | 666.5 / 687.2 / 1,015.4 | 696.8 / 707.3 / 993.1 | 0.97× / 0.99× |
| J2 | `id2` int, inner | 10,000 | 8,998,412 | 844.9 / 852.1 / 1,116.4 | 689.0 / 692.5 / 1,078.1 | 0.99× / 0.99× |
| J3 | `id2` int, left | 10,000 | 10,000,000 | 851.8 / 858.0 / 1,325.0 | 710.6 / 709.4 / 1,145.9 | 0.99× / 1.00× |
| J4 | `id5` text, inner | 10,000 | 8,998,412 | 898.2 / 901.8 / 1,320.0 | 754.3 / 755.3 / 1,200.5 | 1.00× / 1.00× |
| J5 | `id3` int, inner | 10,000,000 | 9,000,000 | 5,679.4 / 5,686.8 / 6,398.8 | 4,817.0 / 4,811.1 / 6,230.1 | 1.00× / 1.00× |

With up to 10,000 right-hand keys, `force` increased time by 32–61% relative to `off`. These queries returned 9–10 million rows and projected columns from both sides. With 10 million right-hand keys, `force` increased time by 13% shuffled and 29% sorted. The J5 warmup plans recorded about 624 MiB of temporary writes in `off` and `auto` and 1,440 MiB in `force`, in both layouts. PostgreSQL used two hash batches. The vector hash join spilled 20 million rows across 32 partitions. Sorting the rows improved the J5 `auto` median from 5.687 s to 4.811 s with the same hash join plan.

## Reproduction

Use R with `data.table`, Python 3 and a disposable PostgreSQL database with `shared_preload_libraries = 'vexec'`. Initialize the cluster with C collation and UTF-8, set `shared_buffers = '512MB'` and turn off autovacuum for the run. The load phase creates the `h2o_bench` schema and needs space for the source heaps, their sorted copies and temporary files. Set `PGHOST`, `PGPORT` and `PGDATABASE` for that database.

```sh
git clone https://github.com/duckdblabs/db-benchmark.git db-benchmark
git -C db-benchmark checkout 8bcbaa3bd952a14a236b2fe42dc3c3aea486c6fd
mkdir h2o-data
cd h2o-data
for k in 100 10 2; do
    Rscript ../db-benchmark/_data/groupby-datagen.R 1e7 "$k" 0 0
done
Rscript ../db-benchmark/_data/join-datagen.R 1e7 0 0 0
sha256sum --check /path/to/report/data.sha256
cd ..
python3 /path/to/report/bench.py --data h2o-data --out h2o-run
```

[Driver](bench.py) · [Input hashes](data.sha256) · [Raw timing samples](samples.csv) · [Timing medians and plan signatures](summary.csv) · [Warmup and verbose diagnostic plans](plans.zip) · [Answer checks](checks.csv)
