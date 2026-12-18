# Price only hash-join output tuples charged by PostgreSQL

On the ten-warehouse CH-benCHmark fixture, the original AUTO plan for Q5 timed out. After bounding the tuple-cost discount by PostgreSQL's estimate of matches passing the hash clauses, Q5 executed in **183.218 ms** and Q11 dropped from **235.708 ms to 71.337 ms (3.30×)**. The baseline and candidate returned matching answers against OFF. The seven measured pairs were preceded by a warmup. Q5's original AUTO warmup reached the 5-second statement deadline, consistent with the earlier 30-second and 120-second timeouts.

## Why the cost changes

PostgreSQL charges `cpu_tuple_cost` per estimated tuple passing the hash clauses. The vector cost used the join relation's output estimate as the basis of its discount. These estimates can diverge in a multiway join, allowing a vector path to subtract CPU cost that was never included in the row path. The correction uses PostgreSQL's own hash-match estimation procedure, including its early-stop cases, to bound the output-tuple credit. Q11 then selects a selective supplier/nation build before probing the stock table. Q5 uses a selective join order with an ordinary PostgreSQL hash join.

The compact regression fixture selected a plan with estimated total cost −244,722,348,106.91 on the original library and +6,561.31 on the candidate. It exercises the negative cost and compares complete aggregate answers.

## Measurements

The baseline is `00c6a55804f92e0f62c9a38b1de3cf833b5eacbb`, PostgreSQL 19 `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, GCC 14.2, no assertions, AMD Ryzen 9 9955HX3D. BenchBase commit `33c00473807ebd49304d114a6d769d2d2b2bbb34` generated the ten-warehouse data with its PostgreSQL profile. Both servers used actual heap tables and upstream indexes, cloned from the same analyzed fixture, with JIT off, 128 MiB `work_mem`, three workers per Gather, and the native planner. Times are server execution medians from `EXPLAIN (ANALYZE, TIMING OFF)`.

| Workload | Original AUTO | Candidate AUTO |
| --- | ---: | ---: |
| Q5, seven measured candidate runs | 5 s timeout | 183.218 ms |
| Q11, seven measured pairs | 235.708 ms | 71.337 ms |
| 21 completed queries, three measured pairs each | 6,362.813 ms | 5,274.958 ms |
| Q5 in the full sweep | 5 s timeout | 178.883 ms |
| All 22 candidate queries | — | 5,453.841 ms |

All 22 candidate answers matched OFF in the full sweep. Q2, Q16, and Q21 also benefited from the corrected join pricing.

## Regression comparisons

PostgreSQL's 243-test parallel schedule and PostGIS 3.7.0's 137 core tests plus two uninstall checks each ran a warmup pair and three measured pairs per mode. The table reports median paired candidate/baseline wall-time change. PostGIS AUTO and FORCE had the same expected-output differences and identical captured output. PostgreSQL OFF outputs were byte-identical. AUTO changed the EXPLAIN plan in `create_index`, and FORCE changed EXPLAIN plans in `join` and `partition_join`. All non-plan output matched exactly and the original expected-output failure counts were unchanged. The extension `vexec_costs` check passed with the new regression case.

ClickBench uses the 10-million-row Parquet input, 16 workers requested, Arrow format, 64 MiB `work_mem`, and five measured pairs per query after a warmup. All 43 deterministic result comparisons passed in each mode. The total sums per-query execution medians.

| Guard | OFF change | AUTO change | FORCE change |
| --- | ---: | ---: | ---: |
| PostgreSQL wall time | −0.46% | −0.63% | +0.10% |
| PostGIS wall time | −0.23% | +0.43% | −0.79% |
| PostGIS database active time | −0.11% | −0.01% | −0.62% |
| ClickBench 10M Parquet | — | +0.13% | −0.23% |

The small observed differences were within the run-to-run variation. ClickBench AUTO totaled 2,707.253 → 2,710.801 ms and FORCE totaled 2,767.585 → 2,761.200 ms.

[Raw timing samples, CH plans, answer hashes, regression manifests and drivers](01-measurements.tar.gz).
