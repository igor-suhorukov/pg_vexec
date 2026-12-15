# Avoiding repeated scans at underestimated joins

Statistics underestimated the row counts for several TPC joins. The chosen nested loops repeatedly scanned a join input that was large enough for those rescans to dominate execution time. The new rule makes a hashable alternative preferable when one input is a costly join or subquery estimated to return few rows and the other input is estimated to fit within the hash memory budget. It applies to either join orientation, preserves parameterized probes, and leaves joins feeding plain ungrouped aggregates to PostgreSQL's usual selection.

The comparison used the same single-node `REL_19_STABLE` heap fixture and settings as the shared CTE comparison. The baseline included the shared CTE change. The measured comparison used a warmup and three pairs in alternating build order. The only query-local override in the focused comparison discouraged nested loops for Q72 in both builds. [Shared CTE comparison](README.md)

An initial version slowed TPC-DS Q8 from 110 to 122 ms by the per-build medians. It replaced a cheap materialized inner join with a plan that evaluated an expression join after processing more rows. Another trial avoided that change but still slowed Q94. Limiting the preference to expensive intermediate inputs and keeping the usual selection for plain aggregates preserved the baseline plans for Q8, Q64, and Q94.

| Query | Shared CTE build | With the rescan rule | Median paired change |
| --- | ---: | ---: | ---: |
| TPC-H Q2 | 1,843 ms | 122 ms | −93.4% |
| TPC-DS Q17 | 1,018 ms | 252 ms | −74.7% |
| TPC-DS Q24 | 230 ms | 179 ms | −20.6% |
| TPC-DS Q25 | 529 ms | 294 ms | −44.6% |
| TPC-DS Q29 | 1,131 ms | 658 ms | −43.2% |
| TPC-DS Q50 | 4,234 ms | 197 ms | −95.4% |
| TPC-DS Q54 | 6,477 ms | 1,308 ms | −81.1% |

Q72 was the only additional changed untuned plan. Seven follow-up pairs with the same query-local override yielded a −0.32% median paired change for Q72. The same follow-up gave −0.31% for Q8, +0.27% for Q64, and +1.83% for Q94. All four plan shapes matched within their follow-up pairs.

In Q50, `EXPLAIN ANALYZE` showed 2,023 scans of the 73,049-row date dimension before the change and one scan afterward. In Q2 the original nested loop discarded 87.7 million pairs at the part-key filter. Both observations refer to the plans for the queries as supplied by the benchmark.

All 121 answers matched DuckDB in the full validation. That run used a 12-second statement timeout and discouraged nested loops for Q35 and Q72 only.

## Regression checks

The 243 PostgreSQL and 137 PostGIS 3.7.0 core outputs matched the original pg_vexec `8084ac2` build byte for byte in `off`, `auto`, and `force`, including the baseline's existing expected-output differences. The PostGIS driver also ran two uninstall checks. The candidate passed 52 pg_vexec tests, 12 metamorphic cases, and 16 PostGIS integration tests.

Median paired wall-time changes over three measured pairs per mode were −1.90%, −0.93%, and −0.37% in PostgreSQL and +3.29%, +1.02%, and +0.10% in PostGIS, in `off`, `auto`, and `force` order. In three more PostGIS `off` pairs with the starting build order reversed, median wall time changed by −0.17% and database active time by −0.68%.

All 43 ClickBench 10M Parquet plan shapes matched in Arrow `force` mode with 16 workers. Over seven paired runs, the sum of per-query medians went from 2,781 to 2,770 ms (−0.40%). The same-binary control varied from −7.25% to +9.02% across the seven cases retested. Q20 showed a +7.77% median paired change in the reverse-order run and −1.40% over 39 pairs after swapping the binaries between the two server configurations.

The archive contains the raw timings, plans, output manifests, and drivers. Extract it and run `python3 input/summary.py . 2`. [Measurement archive](rescan-measurements.zip)
