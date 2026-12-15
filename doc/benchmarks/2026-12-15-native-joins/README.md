# Avoiding repeated scans of a shared materialized CTE

TPC-DS Q4, Q11, and Q74 join several filtered references to the same materialized CTE by customer key. The planner estimated only a few rows per reference. Nested loops repeatedly read the producer's stored rows as a result. The path setup hook discourages nested loops when the two join keys are the same output column of a sizeable filtered CTE and a hash build is eligible. It applies the preference to either join orientation and to joins of larger inputs containing the same CTE. PostgreSQL can still choose a merge join or fall back to a nested loop.

The TPC runs used one `REL_19_STABLE` PostgreSQL node at `29552d60514c85a069245110f3754f21ea8be32e`, heap tables, the native planner, and DuckDB 1.5.5 data and reference answers at scale factor 1. JIT and parallel query were disabled. Both builds used 64 MiB of `work_mem` and the same loaded and analyzed tables. The baseline was pg_vexec `8084ac2`. Timings include planning, execution, and the local psql connection.

The focused comparison used one warmup and four measured pairs with alternating build order. It kept the default join settings and an eight-second statement timeout in both builds.

| TPC-DS query | Baseline | Median with the CTE join rule |
| --- | ---: | ---: |
| Q4 | 8 s timeout | 2,934 ms |
| Q11 | 8 s timeout | 1,753 ms |
| Q74 | 8 s timeout | 613 ms |

All measured candidate answers matched DuckDB. The original trial with `enable_nestloop = off` confirmed that replacing the rescans was worthwhile. Restricting the rule to joins with a CTE scan as an immediate input still left nested loops between the resulting join subtrees. For Q4 and Q11 those plans still hit the 12-second trial timeout. Checking the source of each join key reached those joins too.

The three plans in the table were the only changes across the 121 untuned plan shapes. In a complete answer check, all 22 TPC-H and 99 TPC-DS queries matched DuckDB. That run used a 12-second timeout and discouraged nested loops for TPC-DS Q35 and Q72 only.

## Regression checks

All 243 PostgreSQL and 137 PostGIS 3.7.0 core output files matched their respective baselines byte for byte in `off`, `auto`, and `force`. The PostGIS driver also ran two uninstall checks. Expected-output differences already present on the baseline in `auto` and `force` were identical. The candidate passed 52 pg_vexec tests, 12 metamorphic cases, and 16 PostGIS integration tests.

Median paired wall-time changes across four measured pairs per mode were −0.11%, −5.07%, and +0.05% in PostgreSQL and −0.36%, −8.19%, and +0.27% in PostGIS, in `off`, `auto`, and `force` order.

All 43 ClickBench 10M Parquet plan shapes matched in Arrow `force` mode with 16 workers. Over seven measured pairs per query, the sum of per-query medians moved from 2,697 to 2,700 ms (+0.14%). In 19 reversed-order pairs for eight queries, the six queries above 1 ms ranged from −1.68% to +2.35% by median paired change. The two remaining queries took about 0.01 ms each.

The archive contains the raw timings, plans, output manifests, and drivers. Extract it and run `python3 input/summary.py . 1`. [Measurement archive](cte-measurements.zip)
