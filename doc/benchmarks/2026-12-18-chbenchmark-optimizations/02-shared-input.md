# Share the joined input of a grouped SUM and an independent HAVING total

With the hash-join costing correction already in place, the additional shared-input rewrite reduced CH-benCHmark Q11 from **66.190 ms to 35.472 ms (1.87×)** in eleven measured pairs. The final OFF/AUTO sweep completed all 22 queries with matching answers in **6.081 s OFF and 5.431 s AUTO (1.12×)**.

## Experiment and implementation

Q11 reads the same selective stock/supplier/nation join twice. One consumer computes per-item sums, and the other computes the scalar HAVING threshold. The planner experiments used the first committed library (`03dbb65`) on the ten-warehouse fixture, one warmup ordering and eleven randomized measured orderings. The rewritten SQL variants retained the original result.

| Candidate | Median Q11 execution (ms) |
| --- | ---: |
| off | 62.256 |
| original | 66.010 |
| no-repartition | 63.335 |
| no-vector-join | 64.903 |
| no-vector-agg | 64.428 |
| no-agg-split | 65.495 |
| shared-input | 33.057 |
| grouping-sets | 34.099 |
| shared-grouped | 35.750 |
| window | 36.109 |

Sharing the projected input was the fastest alternative in this screen. The planner now materializes the original inner join and feeds its two integer SUM consumers from the same narrow CTE. Both aggregates and the threshold expression retain their original types, operations and arguments. The rule requires identical analyzed inputs, immutable builtin expressions, a direct inner-join shape and a single integer grouping key. It checks that unique dimension keys bound the joined cardinality, estimates the two-column materialization within `work_mem` and compares its size with the fact heap. Distributed planning, row security, volatile or different predicates, and unsupported shapes retain their existing paths. The test includes nonempty and empty results, NULL measures, column-level grants, differing predicates, volatile functions and row security.

In the final Q11 plan the stock table is scanned once, by a parallel join, producing 17,040 rows for the CTE. The two consumers read the same CTE. The first commit already corrected the join order. The second avoids repeating that join.

## CH-benCHmark timings

Both builds used the fixed, analyzed ten-warehouse fixture and the environment described in [the first experiment](01-hashjoin-cost.md). The final query sweep ran three measured pairs after one warmup pair. Answers were compared to OFF with sorted CSV rows and multiplicity.

| Query | Final OFF ms | Final AUTO ms | OFF / AUTO |
| --- | ---: | ---: | ---: |
| Q1 | 68.340 | 36.577 | 1.87× |
| Q2 | 231.664 | 174.262 | 1.33× |
| Q3 | 99.130 | 65.236 | 1.52× |
| Q4 | 456.023 | 433.865 | 1.05× |
| Q5 | 199.222 | 196.201 | 1.02× |
| Q6 | 28.646 | 22.150 | 1.29× |
| Q7 | 85.689 | 81.207 | 1.06× |
| Q8 | 111.316 | 99.151 | 1.12× |
| Q9 | 44.812 | 30.892 | 1.45× |
| Q10 | 1872.778 | 1726.855 | 1.08× |
| Q11 | 64.713 | 33.875 | 1.91× |
| Q12 | 28.850 | 21.133 | 1.37× |
| Q13 | 79.567 | 61.156 | 1.30× |
| Q14 | 27.393 | 22.239 | 1.23× |
| Q15 | 513.924 | 398.733 | 1.29× |
| Q16 | 753.680 | 744.981 | 1.01× |
| Q17 | 169.119 | 103.915 | 1.63× |
| Q18 | 559.811 | 571.249 | 0.98× |
| Q19 | 93.604 | 32.821 | 2.85× |
| Q20 | 52.866 | 39.039 | 1.35× |
| Q21 | 501.169 | 499.315 | 1.00× |
| Q22 | 38.806 | 36.201 | 1.07× |
| **Total** | **6,081.122** | **5,431.053** | **1.12×** |

In the incremental 22-query sweep against the first commit, the totals were 5,474.473 and 5,508.070 ms. Only the Q11 plan signature changed. The short query sweep showed ordinary timing variation on the other unchanged plans. The focused eleven-pair comparison above isolates the Q11 gain.

## Cumulative release comparisons

The final two changes were compared to the original `00c6a55` library. PostgreSQL 19 and PostGIS used three measured pairs per mode after warmup. PostgreSQL captured 243 outputs per run. Its plan-only changes were the same files as for the first commit, with every other output byte matching. PostGIS captured 137 core outputs and performed two uninstall checks. All outputs matched in each mode. The PostgreSQL expected-output failure counts were unchanged at 0 in OFF, 31 in AUTO, and 86 in FORCE. The PostGIS counts were unchanged at 0, 3 and 9. The full 55-test extension suite passed.

| PostgreSQL wall time | Forward paired change | Reverse paired change | Crossover change |
| --- | ---: | ---: | ---: |
| auto | +0.34% | +0.28% | +0.31% |
| force | +0.54% | +0.29% | +0.41% |

The OFF control changed by -0.00% in the initial assignment.

| PostGIS 3.7.0 mode | Wall time change | Database active time change |
| --- | ---: | ---: |
| off | -0.15% | -0.11% |
| auto | -0.58% | -0.85% |
| force | -0.08% | -0.13% |

ClickBench 10M Parquet used five measured pairs in each direction per query, with identical analyzed fixture copies, 16 requested workers, Arrow format and 64 MiB work_mem. All 43 plans and deterministic answer checks matched in both enabled modes. Swapping libraries between the two installations gave the crossover results below.

| ClickBench mode | Forward original ms | Forward final ms | Reverse original ms | Reverse final ms | Crossover change |
| --- | ---: | ---: | ---: | ---: | ---: |
| auto | 2,709.016 | 2,715.258 | 2,712.398 | 2,697.719 | -0.16% |
| force | 2,717.686 | 2,735.587 | 2,717.372 | 2,695.645 | -0.07% |

The initial Q29 AUTO and Q33 FORCE outliers were repeated with thirteen measured pairs in the reverse assignment. Their median times were 203.268/203.472 ms and 206.828/206.175 ms, respectively. The timing differences in the release suites were small and comparable to measured run variation.

## Mixed CH-benCHmark validation

The workflow used fresh clones, 16 transactional clients, one analytical client, 200 offered transaction requests per second, READ COMMITTED, a 20-second warmup and a 90-second measured phase. The server was pinned to eight physical cores. OFF used the original library and AUTO used both changes. Each mode had a 30-second statement deadline.

| Mode | Measured OLTP req/s | OLTP p99 ms | Measured OLAP req/s | Completed OLAP (full phase) | Unexpected SQL errors |
| --- | ---: | ---: | ---: | ---: | ---: |
| OFF | 200.00 | 13.648 | 3.956 | 425 | 0 |
| AUTO | 200.00 | 13.837 | 3.549 | 423 | 0 |

| Query | OFF measured samples | OFF median ms | AUTO measured samples | AUTO median ms |
| --- | ---: | ---: | ---: | ---: |
| Q5 | 16 | 251.010 | 16 | 174.465 |
| Q11 | 19 | 53.102 | 18 | 29.992 |

Both modes completed all 22 analytical query types with zero unexpected SQL errors. The realized query mix differed: there were 24 measured Q10 requests in AUTO and 14 in OFF, with medians of 1.652 s and 1.763 s respectively. The sum of the 22 per-query latency medians was 5.579 s OFF and 5.045 s AUTO. The measured request rates above preserve the actual, unequal query mix. The raw per-transaction histograms and query latencies include both Q5 and Q11. The completed and unexpected outcome counts include warmup and the final in-flight requests. Latencies and request rates are from the measured window.

## Reproduction and evidence

Use the pinned source revisions, 10-million-row Parquet file, and BenchBase fixture from the first experiment. The archive contains the exact paired timing scripts, SQL prototype screen, regression manifests, the two controlled library assignments, mixed-workload configurations, outcome histograms, and complete answer checks. All timed comparisons ran sequentially on the isolated local server and used the same cloned data within each comparison.

[Raw measurements, plans, query-screen variants, regression manifests, and commands](02-measurements.tar.gz).
