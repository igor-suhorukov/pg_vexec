# Correlated averages over a materialized CTE

TPC-DS Q1 repeatedly scanned the materialized `customer_total_return` CTE to calculate an average for the current store. The second change lets the [grouped scalar rewrite](README.md) compute that average once per store. It verifies that the CTE is shared and that its input measure is a sum over a bounded numeric column. The original CTE reference and its permissions stay in the plan.

On the same one-node REL_19_STABLE fixture at scale factor 1, the original Q1 timed out after 45 seconds. A grouped SQL prototype matched DuckDB and ran in 60–75 ms across three executions. The full comparison found three changed plans. Five focused executions of each original query matched DuckDB and gave the following medians.

| TPC-DS query | Original elapsed time | Grouped CTE median |
| --- | ---: | ---: |
| Q1 | 45 s timeout | 64.4 ms |
| Q30 | 5,391 ms | 43.6 ms |
| Q81 | 21,924 ms | 65.0 ms |

With both commits' source changes, the full single-node run matched DuckDB on all 121 queries. The five-query join tuning and 12-second timeout were the same in every full follow-up.

The new regression test compares the output with PostgreSQL and checks that an explicitly inlined CTE retains the scalar plan.

## Regression checks

The final build matched the original build byte for byte across all 243 PostgreSQL and 137 PostGIS 3.7.0 core output files in `off`, `auto`, and `force` modes. The PostGIS driver also ran two uninstall checks. Median paired wall-time changes in those three modes were +0.59%, −0.17%, and −0.35% for PostgreSQL and −2.02%, −1.19%, and +0.59% for PostGIS. The final build passed 52 pg_vexec tests, 12 metamorphic cases, and 16 PostGIS integration tests.

The PostGIS core driver reported the same expected-output differences in both builds, with zero in `off`, three in `auto`, and nine in `force`. For example, the three `auto` cases print `Vec Seq Scan` where the upstream fixtures expect `Seq Scan`. With both builds using the newer PostGIS integration code at `938edab`, the final build passed all 16 integration tests again. The 139 core and uninstall checks had matching output in `auto`, and their median paired wall time increased 0.43% across three measured pairs.

All 43 ClickBench 10M plan shapes matched the first change's build. Over seven paired executions per query, the sum of per-query medians moved from 3,690 to 3,694 ms. In the nine-query fresh-postmaster follow-up, each median paired change was between −13.3% and +6.5%. Same-binary changes were as large as +15.0%.

[Raw timings, plans, and regression manifests](cte-measurements.zip)
