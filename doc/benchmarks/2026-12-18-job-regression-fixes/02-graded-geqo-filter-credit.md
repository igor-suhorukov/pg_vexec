# Grade the partial runtime-filter credit during genetic join search

December 18, 2026. Baseline `3bc619e`, with the independent-key partial probe fix already applied. The PostgreSQL revision, compiler, JOB fixture, statistics and server settings are the same as in the [first regression fix](01-partial-star-probes.md). JOB uses 128 MiB work_mem, JIT off and three allowed local workers.

## Regression and selectivity controls

The original regression investigation compared `0fae632` with its parent `3ce430c`. JOB 28b increased from 265.073 to 292.473 ms in 18 paired executions, with all 18 pairs slower. The final cost remained 6,724.38. Disabling GEQO or the runtime-filter credit made the plan structures identical. The serial candidate for joining `mi_idx` and `it2` increased in estimated cost from 12,161.94 to 18,477.42. The rejected partial alternatives also influence genetic search.

The indexed-probe rule withheld the extra credit as soon as the probe retained one eighth of its own rows by estimate. In JOB, `movie_info_idx` contains 1,380,035 estimated tuples.

| Predicate | Estimated rows | Fraction |
| --- | ---: | ---: |
| `info > '5.0'` (4a) | 516,081 | 37.40% |
| `info > '6.5'` (28b) | 309,122 | 22.40% |
| `info > '7.0'` (28b variant) | 197,456 | 14.31% |
| `info < '0.0'` (28c variant) | 181,026 | 13.12% |
| `info > '7.5'` (28b variant) | 133,072 | 9.64% |

## Candidate measurements

The first experiment restored full credit below a quarter of the probe's rows during repeated join search. It recovered 28b's original parent plan, but two rating variants changed and the 7.0 variant slowed in both library assignments. Restoring the credit only for serial candidates did not fix 28b. Restoring it only for partial candidates recovered the same parent plan. The next experiments varied the saved CPU cost instead of the binary eligibility decision. Every candidate was screened over all 113 JOB queries and the rating sweep.

The following are forward medians of seven measured pairs per changed case. A dash indicates that the candidate retained the baseline plan for the case, so it was screened without execution timing in that experiment.

| Candidate | 28b (ms, before → after) | 28b with 7.0 (ms) | 28c with 0.0 (ms) |
| --- | ---: | ---: | ---: |
| Full credit below 1/4 during GEQO | 328.349 → 296.043 | 149.401 → 165.606 | 99.964 → 105.217 |
| Linear taper from 1/8 to 1/4 | — | — | changed plan, untimed |
| Half credit in the moderate range | 301.104 → 98.118 | 127.492 → 199.360 | 84.983 → 76.007 |
| Linear taper from 1/8 to 3/8 | 299.662 → 145.393 | 124.427 → 176.450 | 78.645 → 81.192 |
| Credit scaled by the rejected fraction | 300.983 → 251.280 | — | 76.019 → 80.060 |
| Taper bounded below by half credit | 297.199 → 96.193 | — | 78.953 → 66.987 |

The accepted candidate uses the existing indexed-probe guard. When the planner indicates repeated join search and the probe is partial, a selective private build can retain a fraction of the CPU savings if the probe's restrictions keep between one eighth and one quarter of its tuples. The fraction decreases from one at 1/8 to one half at 3/16 and retains that half credit up to the 1/4 cutoff. Costs of pages, join output, hash build and all other eligibility checks are unaffected. The serial guard retains its original cutoff.

The compact regression fixture extends the independent-key test with a second dimension sharing the selective key, and a probe restriction estimated to retain about 23% of the fact table. The fixture enables GEQO on four relations and disables nested-loop paths to isolate partial hash-probe costing. With the previous library the plan cost is identical with the filter credit on and off (19,315.73). With the bounded credit the measured estimates are 17,419.21 and 19,323.38. The test checks the cost relationship and SQL answer.

## Exact-build crossover

The cleaned-up implementation reproduced every plan of the bounded-taper candidate. Of 113 original JOB plans, 112 match the baseline in full, including every intermediate estimate. All 54 indexed SSB query/worker plans from the first fix also match in full. Five measured execution pairs after warmup in each library assignment were used for the original queries below. All complete answers matched OFF.

| Query | Baseline AUTO (ms) | Fixed AUTO (ms) | Time change |
| --- | ---: | ---: | ---: |
| 4a | 33.514 | 33.649 | +0.40% |
| 7c | 332.702 | 328.969 | −1.12% |
| 25a | 743.018 | 735.491 | −1.01% |
| 26b | 71.430 | 64.356 | −9.90% |
| 28b | 327.687 | 127.587 | −61.06% |
| 28c | 160.776 | 162.898 | +1.32% |
| 30b | 117.386 | 119.049 | +1.42% |
| 30c | 922.233 | 887.142 | −3.80% |
| 33b | 10.817 | 10.879 | +0.57% |

All ten 28b pairs are faster, a pooled speedup of **2.57×**. Planning medians are 48.632 and 47.742 ms. The final plan has an estimated cost of 6,724.39 instead of 6,724.38. The changed partial candidate costs lead the genetic search to a better order of native nested loops. The join filters on complete_cast and the two cast-type tables are evaluated earlier, and the company indexes are probed much later.

| Index lookup | Baseline loops | Fixed loops |
| --- | ---: | ---: |
| title | 16,694 | 1,591 |
| movie_info | 5,674 | 179 |
| movie_companies | 8,532 | 13 |
| company_name | 43,624 | 150 |

The rating sweep tested 27 combinations across 4a, 28b and 28c. Only 28b with 6.5 and 28c with 0.0 change plan structure. The 7.0 variant keeps its original plan and estimates. Seven measured pairs per assignment give 325.366 → 129.444 ms for 28b with 6.5 (all 14 faster). The 28c variant with 0.0 gives 98.526 → 101.404 ms (10/14 slower), compared with 78.953 → 66.987 ms in the earlier forward run of the same bounded credit. The isolated retest used three warmups and 15 measured pairs in each assignment, with no preceding queries. Its pooled median was 69.608 → 68.818 ms (−1.14%, 13/30 pairs slower). The paired median ratio was 0.974. The timing varies with query order and buffer residency. Its answer matches OFF in all assignments.

## Combined regression guards

The exact combined library was compared with the original `0fae632` library using two measured pairs after warmup for PostgreSQL 19 and PostGIS 3.7.0. All 243 PostgreSQL output files and all 139 PostGIS results match exactly, including the existing OFF/AUTO/FORCE failure counts of 0/31/86 and 0/3/9, respectively. All 43 ClickBench 10M Parquet answers and plan signatures match in AUTO and FORCE, across five measured pairs per query.

| Suite | Mode | Wall or summed median time change | Database active time change |
| --- | --- | ---: | ---: |
| PostgreSQL 19 | OFF | −0.11% | — |
| PostgreSQL 19 | AUTO | −0.44% | — |
| PostgreSQL 19 | FORCE | −0.42% | — |
| PostGIS 3.7.0 | OFF | −0.36% | −0.49% |
| PostGIS 3.7.0 | AUTO | −1.10% | −0.82% |
| PostGIS 3.7.0 | FORCE | −0.89% | −0.68% |
| ClickBench 10M | AUTO | −0.97% | — |
| ClickBench 10M | FORCE | +0.05% | — |

All 55 extension regression tests passed on the exact combined library. The new graded-credit fixture passed both its plan-cost and answer checks.

[Raw timing pairs, plan screens, rating experiments, answer checks and regression manifests](02-measurements.tar.gz)
