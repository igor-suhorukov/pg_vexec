# Single-node TPC planner improvements

The baseline was pg_vexec `ade5aeb` on assertion-free PostgreSQL 19 `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`. Both builds used the same analyzed heap tables from the DuckDB 1.5.5 TPC-H and TPC-DS scale factor 1 fixtures. TPC runs used the native planner in `vexec.mode=auto`, `work_mem=64MB`, JIT off, and zero parallel workers. Results were checked against DuckDB using the repository's TPC result comparator.

Each focused comparison enabled only the named code change. The measured pairs alternated build order after a warmup pair. There were five pairs for each TPC-DS query and seven for the final TPC-H Q9 comparison. Elapsed time includes psql connection and query planning. The final combined build matched all 22 TPC-H and 99 TPC-DS answers without per-query settings. On the baseline, 119 answers matched and Q35 and Q72 reached the 8-second limit.

| Query | Baseline median | Candidate median | Change |
| --- | ---: | ---: | --- |
| TPC-DS Q35 | 8 s timeout in all five runs | 313 ms | Cost the hashed `EXISTS` alternative |
| TPC-DS Q72 | 8 s timeout in all five runs | 1,921 ms | Avoid rescans of the large left-join inner input |
| TPC-H Q9 | 1,717 ms | 706 ms | Retain the batch scan for the selective integer hash join |

For Q35, core's scan estimate included the cost of repeatedly executing the correlated `EXISTS` plans under an `OR`. Plan finalization already chose the hashed alternatives. Pricing their one-time builds let the planner choose hash joins for the surrounding query. The estimate uses the smallest available serial or partial scan output, and applies to large sequential scans with no competing access paths. The first complete plan comparison for this change found two affected queries, Q10 and Q35.

In Q72, PostgreSQL expected one row entering the left join to `catalog_returns`. A separate `EXPLAIN ANALYZE` with a 40-second cap measured 2,024 scans of that table in 21.9 seconds. The candidate scanned it once and completed in 1.30 seconds. The existing repeat-scan rule now covers the preserved side of left joins with a hashable join condition, subject to the same hash memory limit and parameterized probe checks. Q72 was the only changed plan for this optimization on the fixture.

The catalog's DuckDB integer prefix-filter and pg_vexec join-bitmap entries describe filtering fact rows with build-side keys. Its retained-scan analysis also shows why a batch producer can disappear when priced for row output. Q9's `EXPLAIN ANALYZE` shows the resulting batch scan eliminating 5,677,930 lineitem rows using part keys before the join. With `vexec.enable_join_filter=off`, the probe candidate and baseline used the same Q9 plan.

The first combined build changed 55 plans. Requiring a filtered base build input and a sixteenfold margin on both build and join-output row estimates reduced that to 48. In five additional pairs, the new scan increased TPC-DS Q1 from a median of 59 to 62 ms on its 288,000-row probe. The final rule requires an estimated million probe rows. Q1 kept its baseline plan, the probe rule by itself changed 37 plans, and the final combined build changed 39. The rule uses the existing hash-join cost model and keeps PostgreSQL's ordinary access path in the search.

With four PostgreSQL parallel workers allowed, the final build also matched the reference for Q9, Q35, and Q72 in two spot checks each. These runs used mmap-backed dynamic shared memory to fit the parallel hash join in the container. In the single-backend follow-up, Q1 kept its baseline plan and had a +2.7% median paired timing change. The other paired probe controls improved by 21.0% on TPC-H Q8, 21.2% on TPC-DS Q7, and 23.2% on TPC-DS Q27. Costing the hashed subplans also improved TPC-DS Q10 by 58.2% in five pairs on the first combined candidate.

## ClickBench 10M

All 43 Parquet plan shapes matched using Arrow batches in `force` mode with 16 workers requested. Over seven measured pairs per query, the sum of per-query medians was 3,015 ms before and 3,014 ms after. Swapping the binaries between the two servers gave 3,131 ms before and 3,120 ms after. The same-binary control over ten queries changed by +0.61%. In the preceding build, longer 39-pair follow-ups on Q8 and Q20 gave changes between −3.24% and +1.21%, compared with −2.80% and +6.76% in their same-binary runs.

## PostgreSQL and PostGIS regression checks

All 243 PostgreSQL parallel-schedule outputs and all 137 PostGIS 3.7.0 core outputs matched byte for byte in `off`, `auto`, and `force`. PostGIS also ran two uninstall checks. Both builds had the same upstream expected-output differences in the enabled modes. The final build passed 52 pg_vexec regression tests, 12 metamorphic cases, and 16 PostGIS integration tests.

Three measured pairs followed a warmup pair. Median paired PostgreSQL wall-time changes were −3.27%, +3.25%, and +1.17% in `off`, `auto`, and `force`. In PostGIS they were +0.40%, −0.53%, and −0.30%. The PostGIS database active-time changes were +0.09%, −0.17%, and −0.39%.

The PostgreSQL `auto` follow-up used seven new pairs and reversed the initial build order. The median paired wall-time change was +0.49%, and all 243 outputs matched again.

The archive contains timings, original and candidate plans, test-output hashes, fixture provenance, and drivers. Extract it and run `python3 summarize.py .` from the extracted directory. [Measurement archive](measurements.zip)
