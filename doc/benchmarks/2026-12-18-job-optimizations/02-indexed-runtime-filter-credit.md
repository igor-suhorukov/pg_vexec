# Bound the heap runtime-filter cost credit in selective multiway joins

December 18, 2026. The same full JOB fixture and PostgreSQL 19 server as [the streaming index driver study](01-streaming-index-driver.md).

## Measurements and mechanism

The additional heap runtime-filter cost credit was introduced in `bf17c3de`. It prices the work saved when a vector scan rejects rows on a build-side key before deforming other columns. In JOB 4a the credit makes a parallel movie_info_idx hash join cheaper than the selective keyword-driven indexed nested loop. The resulting plan executes 352,990 title index lookups, versus 5,820 in the native keyword-driven plan.

Disabling the runtime filter on the original library isolates its cost model. The measurements are medians of three executions per setting after warmup.

| Query | AUTO (ms) | AUTO, join filter disabled (ms) | AUTO, hash alternative disabled (ms) |
| --- | ---: | ---: | ---: |
| 4a | 200.074 | 53.929 | 52.081 |
| 30c | 1,642.542 | 1,024.604 | 1,017.858 |
| 33b | 45.130 | 9.539 | 8.439 |
| 7c | 341.291 | 1,029.349 | 1,017.471 |

7c demonstrates the importance of preserving the price for useful heap runtime filters. Its parallel VecHashJoin reduces execution time substantially. In the 30c and 33b plans the final nodes are native, but the prices of the vector alternatives affect the genetic join search.

The accepted adjustment limits the extra credit for a dense indexed heap probe in a scalar aggregate over at least four base relations. The probe must have a usable B-tree index whose first key supports the integer equality, and its own restrictions must retain at least 1/8 of the table by estimate. Another base input must have at least 10,000 tuples and a restriction estimated to retain at most 1/64 of them. The ordinary vector hash-join cost and execution-time runtime filter remain available.

The condition on the probe's own restrictions distinguishes 4a (516,081 estimated scan rows from 1,380,035 tuples) from 7c (approximately 84,528 estimated rows from 2,963,664 tuples). The condition on a selective alternative input preserves 33a, whose U.S. company predicate estimates 85,132 of 234,997 rows, while 33b's Netherlands predicate estimates 2,264. Earlier binary suppression of the heap credit without that alternative-input check increased 33a from 10.720 to 41.387 ms. The final gate retains its original plan.

## Paired JOB results

The two planner changes were tested together in seven alternating measured pairs after one warmup pair. All original SQL answers matched OFF.

| Query | Original AUTO (ms) | Updated AUTO (ms) | Speedup | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| 4a | 199.428 | 31.281 | 6.38× | 7/7 |
| 7c | 351.664 | 333.103 | 1.06× | 6/7 |
| 25a | 1,280.682 | 728.042 | 1.76× | 7/7 |
| 25b | 146.675 | 85.110 | 1.72× | 7/7 |
| 26b | 98.176 | 75.466 | 1.30× | 7/7 |
| 28b | 288.247 | 333.533 | 0.86× | 0/7 |
| 28c | 161.458 | 159.087 | 1.01× | 3/7 |
| 29b | 7.657 | 7.690 | 1.00× | 4/7 |
| 29c | 637.268 | 423.900 | 1.50× | 7/7 |
| 30a | 559.272 | 306.939 | 1.82× | 7/7 |
| 30b | 101.682 | 115.822 | 0.88× | 0/7 |
| 30c | 1,691.395 | 901.672 | 1.88× | 7/7 |
| 33a | 10.760 | 11.469 | 0.94× | 3/7 |
| 33b | 43.150 | 9.443 | 4.57× | 7/7 |

The original 28b and 30b plans remain faster in the forward seven-pair comparison. The regressions are 45.286 ms and 14.140 ms respectively, and the 28b increase also appears in the reverse full sweep. These are changes in the genetic join order. All remaining changed JOB plans were measured in the table, and the 7c and 33a controls retain their original plans.

The four original target queries win every timed pair. A rating-filter sweep on 4a confirms the effect for the original threshold and for 6.5 (145.726 to 49.105 ms), while the alternative thresholds 0.0, 3.0, 8.5, 9.5 and 99 keep the same plans. A country-filter sweep on 33b changes the Netherlands result from 44.623 to 10.148 ms while the U.S., France and Germany variants keep their original plans.

The full 113-query confirmation exchanged the libraries between the cloned databases, executed the original SELECT to check each complete answer against the saved OFF result and then ran one timed pair. All 113 answers matched. Execution totals were **94.465 s → 91.490 s (3.15% less)** and planning plus execution totals were 96.177 s → 93.207 s. Twelve of 113 plan structures changed. In the swapped comparison 25a took 1,248.531 → 756.142 ms, 4a took 177.139 → 41.253 ms, 30c took 1,673.059 → 919.289 ms and 33b took 50.739 → 9.681 ms.

## Exact final build

The driver guard was reordered to check the partial-path list before more expensive conditions and explicitly restricted to single-node planning. The final combined library reproduces all 113 candidate estimate plans byte for byte. An additional three measured pairs confirm the requested queries on this binary. All answers match OFF, and all 55 extension regression tests pass, including the two new cost tests.

| Query | Original AUTO (ms) | Final AUTO (ms) | Speedup | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| 4a | 165.834 | 32.783 | 5.06× | 3/3 |
| 7c | 342.991 | 337.872 | 1.02× | 2/3 |
| 25a | 1,135.232 | 751.239 | 1.51× | 3/3 |
| 30a | 548.336 | 296.660 | 1.85× | 3/3 |
| 30c | 1,693.347 | 927.745 | 1.83× | 3/3 |
| 33b | 46.290 | 10.395 | 4.45× | 3/3 |

## Regression guards

The exact final build was compared against `acc60dd` using the 243-test PostgreSQL 19 parallel regression schedule and the 137 PostGIS 3.7.0 core tests plus two uninstall checks. Each mode used two measured pairs following warmup. All outputs matched exactly, with PostgreSQL's existing failure counts of 0/31/86 and PostGIS's existing counts of 0/3/9 for OFF/AUTO/FORCE, respectively. ClickBench 10M Parquet used five measured pairs per query with 16 workers requested. All 43 deterministic answers and plan signatures matched in AUTO and FORCE.

| Suite and mode | Paired wall time change | Database active time change |
| --- | ---: | ---: |
| PostgreSQL OFF | −0.46% | — |
| PostgreSQL AUTO | −0.63% | — |
| PostgreSQL FORCE | −0.01% | — |
| PostGIS OFF | +0.31% | +0.21% |
| PostGIS AUTO | +0.74% | +0.39% |
| PostGIS FORCE | −0.15% | −0.08% |

| ClickBench mode | Original (ms) | Final (ms) | Change |
| --- | ---: | ---: | ---: |
| AUTO | 2,988.204 | 2,967.705 | −0.69% |
| FORCE | 2,985.861 | 2,968.691 | −0.58% |

Before the serial-planning short-circuit refinement, the combined candidate also passed three paired regression runs per mode. PostgreSQL AUTO changed by −0.06%, PostGIS AUTO by +0.77% wall time and +0.65% active time, and ClickBench AUTO by −1.29%. A three-pair PostGIS AUTO crossover at that stage measured +0.34% wall time and +0.40% active time. These checks used the same original baseline and the same JOB plan shapes and costs as the exact final build.

The final PostGIS AUTO crossover exchanged the library assignments again and used five measured pairs. Its median wall time change was −0.37% and active time change was −0.13%. All outputs still matched. Across the seven measured pairs on the exact final library the median change is +0.24% wall time and +0.02% active time. The timings vary in both directions.

## Remaining measured cost

For single-node analytical queries with selective indexed joins, the measurements favor preserving the join order, parallel index drivers and realistic cost estimates. The next large JOB expense is visible in 26c, which still took 25.228 s in the final full sweep. Its plan generates 41,119,579 rows at a nested loop estimated to return 462 rows and probes the keyword index once per row. That large cardinality error and repeated index access account for much more execution time than the smaller vectorizable hash joins. An improvement there would need its own paired experiment.

[Raw timings, plans, answer checks and regression manifests](02-measurements.tar.gz)
