# Sparse grouped distinct

The first ClickBench guard found a slowdown in FORCE Q11. Thirty-one additional pairs put the original and candidate medians at 20.137 and 21.372 ms. After swapping the binaries on the two data directories, 51 pairs put them at 20.148 and 21.622 ms. Both plans still used two exchanges. The measurements identify a regression and do not establish its microarchitectural cause.

Q11 reads a text key and a bigint argument. An estimated 3.53% of rows pass the filter. The Parquet footer has at most 50 distinct keys in any single row group. The trial used a single exchange when a filtered scan has at most 5% of input rows, at most 32768 rows per worker and at least max(32, twice the workers) distinct group keys in one scan unit. The final version also requires a non-default estimate of argument cardinality at most half of the filtered row count. The aim is to bound the number of distinct arguments a hot group can receive. These cutoffs are conservative heuristics for testing on other data.

| Original Q11 | Baseline ms | Candidate ms | Faster pairs / 31 |
|---|---:|---:|---:|
| Trial AUTO | 23.511 | 18.809 | 22 |
| Trial FORCE | 20.434 | 18.030 | 19 |
| Final AUTO | 21.837 | 18.363 | 27 |
| Final FORCE | 25.119 | 17.432 | 25 |

See [the paired samples](q11.csv). Both new plans dropped one VecRepartition and preserved the answers with deterministic tie breaking. For example, run `python3 click.py 0 1 click parquet auto 31 q11-auto --answers --cases 11` with the control at socket 0. Measurements used sockets 1 and 0 after the crossover. CSV arm 0 always denotes the original binary.

## Why check argument cardinality

The separate synthetic fixture has 2 million rows, 4% selectivity, 64 categories and an intentionally skewed alternative. In the [trial](categories.csv), almost all selected rows going to one group with a different ID on every row slowed the query from 8.574 to 9.580 ms. The final rule retains both exchanges in that case. In the [final fixture](members.csv), four selected rows share each member ID. Grouping these repeated IDs across the categories took 7.851 ms before and 5.513 ms after, winning 17 of 17 pairs. The skewed member case was mixed at 5.794 and 5.983 ms, winning 9 of 17. Seven categories and the unfiltered query kept their ordinary plans. All sorted answers agreed. Evaluate high skew separately before generalizing to other distributions.

To reproduce the final fixture, run members.sql with DuckDB, place the file in /study, run members-init.sql in each cluster and use `python3 compare.py members 17 members.q`. The earlier fixture uses sparse.sql, sparse-init.sql and categories.q. Its trial condition omitted the argument cardinality check.
