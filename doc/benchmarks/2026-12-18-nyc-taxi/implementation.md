# NYC taxi executor optimizations

Three local commits implement the measured improvements from the prior tuning study.

| Commit | Change |
| --- | --- |
| `f7192c0` | Vectorize float8 round and dround using PostgreSQL's `rint` operation. |
| `21f0793` | Specialize grouping of by-value float8 keys using PostgreSQL-compatible normalized hashes and equality. |
| `a8e1527` | Permit packed partial aggregation across a column permutation, retaining the receiving stage's existing key/state mapping. |

The baseline is `9c1bdf812d22704fb8e29ae30468bee29468689d`. The
original SQL was used in all timed query comparisons. No data
transformation or query rewrite was required.

## NYC taxi, direct Parquet

The same twelve source files contain 41,169,720 rows. The results
below are medians of seven measured baseline/candidate pairs after a
warmup. Each stage compares its cumulative build with the baseline.
The host's absolute query times varied between stages.

| Cumulative build | Q3 baseline (ms) | Q3 candidate (ms) | Q4 baseline (ms) | Q4 candidate (ms) |
| --- | ---: | ---: | ---: | ---: |
| Round kernel | 149.811 | 151.549 | 334.504 | 218.038 |
| + Float8 group keys | 160.384 | 135.637 | 352.112 | 177.483 |
| + Packed projection | 173.702 | 144.726 | 387.028 | 170.803 |
| Final, servers reversed | 289.478 | 235.749 | 649.625 | 289.256 |

The final build improved Q3 by about 1.20–1.23× and Q4 by
2.25–2.27×. All original query result groups and counts agreed.
The Q4 candidate's scan runs two kernel steps with no row-by-row
target. Its exchange now carries packed groups and writes zero
temporary blocks, compared with 4,088–4,092 on the baseline.

## PostgreSQL and PostGIS release controls

PostgreSQL 19.0 was built from the local origin/REL_19_STABLE checkout
at `29552d60514c85a069245110f3754f21ea8be32e`. PostGIS 3.7.0 was
built against that installation using GEOS 3.13.1, PROJ 9.6.0 and
ICU 76. All builds used GCC 14.2 with assertions disabled.

The existing paired drivers compared the 243 PostgreSQL parallel
schedule test outputs and 137 PostGIS core test outputs byte for
byte. The PostGIS runs also include two uninstall checks. Each mode
had one warmup pair, then four measured pairs per mode except
PostGIS off, which had two. The host was shared. PostgreSQL and
PostGIS ran concurrently on disjoint physical CPU sets.

| Suite/mode | Baseline median wall (s) | Candidate median wall (s) | Median paired change | Failures vs upstream, both builds |
| --- | ---: | ---: | ---: | ---: |
| PostgreSQL off | 4.886 | 4.813 | −1.26% | 0 |
| PostgreSQL auto | 4.860 | 4.828 | −0.27% | 31 |
| PostgreSQL force | 5.083 | 5.096 | +0.22% | 86 |
| PostGIS off | 8.408 | 8.367 | −0.47% | 0 |
| PostGIS auto | 7.858 | 7.910 | +0.36% | 3 |
| PostGIS force | 7.914 | 7.859 | −0.83% | 9 |

PostGIS median paired database active-time changes were −0.51%,
+0.22%, and −0.43% in off, auto, and force. The baseline and candidate
matched on all 3,645 paired PostgreSQL files and 1,781 paired PostGIS
core files, including warmups. The upstream differences in the
enabled modes were present on both builds, and the PostGIS enabled
outputs matched off after the existing scan-name normalization.

The final build also passed all 55 standalone pg_vexec tests,
12 metamorphic cases and 16 standalone PostGIS pack tests. Added
regression cases cover wire-exact float8 rounding of ties, zeros,
infinities, NaN, finite boundaries and NULL; float8 grouping with
other keys, spilling and parallel execution; and projected packed
exchanges in memory and on disk.

## ClickBench 10M

Each stage used a clone of the same analyzed 10-million-row
ClickBench database. The original benchmark statements were timed
with EXPLAIN (ANALYZE, TIMING OFF). Deterministic tie breaking in
a separate result check did not change the timed SQL. All 43
Parquet results matched in auto and force, including the wide
Q24 output.

| Parquet storage, pass | Baseline sum of per-query medians (ms) | Candidate sum (ms) | Change |
| --- | ---: | ---: | ---: |
| Round kernel, auto | 1,975.531 | 1,926.943 | −2.46% |
| + Float8 group keys, auto | 2,072.622 | 2,113.378 | +1.97% |
| Final auto, forward | 2,055.767 | 2,094.279 | +1.87% |
| Final auto, reverse | 3,344.543 | 3,333.832 | −0.32% |
| Final force, forward | 2,066.381 | 2,079.560 | +0.64% |
| Final force, reverse | 3,336.711 | 3,312.663 | −0.72% |

The final direct-Parquet comparison used five timed pairs per query
in each direction. The intermediate screens used three. Reversing
the binary assignment eliminated the aggregate slowdown. Taking the
geometric mean of the two direction-level sum ratios gives a +0.77%
change in auto and −0.04% in force. Paired bootstrap intervals are
−0.29% to +2.24% and −1.26% to +1.19%, respectively. Absolute timings
differ across sessions, so direction-level ratios are used instead
of pooling absolute medians across periods. The experiment does not
establish a repeatable suite-wide performance regression.

The direct-Parquet plan checks found no changed repartition format
among the 43 ClickBench queries. Q3/Q4 of NYC Taxi explicitly
exercise the modified paths.


### Individual query controls

Ten noisy query/mode cases were retested with 15 measured pairs
in each binary assignment, plus a 15-pair control in which both
servers ran the baseline binary. The table shows median paired
candidate/baseline time changes (the control compares two baseline
servers).

| Mode/query | Baseline/baseline | Forward | Reverse |
| --- | ---: | ---: | ---: |
| auto Q17 | +0.31% | −3.14% | −2.99% |
| auto Q26 | +2.86% | −8.96% | −3.55% |
| auto Q31 | −0.96% | −3.97% | +0.86% |
| auto Q32 | +3.97% | −9.58% | +0.78% |
| auto Q34 | +1.29% | +1.09% | +1.07% |
| auto Q35 | −0.47% | −0.86% | −0.95% |
| force Q19 | +3.40% | −2.86% | −0.34% |
| force Q27 | −11.00% | +4.18% | +6.42% |
| force Q35 | +1.70% | +3.19% | +0.40% |
| force Q40 | +0.83% | −6.97% | −5.10% |

For Q27, a further 61-pair run in each assignment measured
30.537 → 31.876 ms (+4.99% paired) in the forward order,
30.873 → 30.436 ms (−0.19% paired) in reverse, and an A/A
control of 30.683 → 29.459 ms (−1.58% paired). This query
uses the same scan and sort plan in the two builds.
The repeated measurements do not show a consistent query-level
slowdown across binary assignments, though small differences
remain possible.

### Native heap control

The same 10-million-row dataset was also loaded into a full-width,
unlogged heap, analyzed and vacuumed before cloning. The intermediate
auto screens used three paired measurements, and the final auto
comparison used two in each binary assignment. All 43 deterministic
final heap result sets matched.

| Heap storage, pass | Baseline sum (ms) | Candidate sum (ms) | Change |
| --- | ---: | ---: | ---: |
| Round kernel | 20,776.976 | 19,760.096 | −4.89% |
| + Float8 group keys | 19,854.683 | 19,865.626 | +0.06% |
| Final auto, forward | 26,711.511 | 26,298.961 | −1.54% |
| Final auto, reverse | 27,425.123 | 27,519.615 | +0.34% |

The direction-normalized final heap change was −0.60% (paired
bootstrap interval −1.07% to −0.14%).

## Environment and raw measurements

The test container used the locally cached
`pg_accel/vexec-dev:postgis370-verify` image, pinned to CPUs 0–15
of the AMD Ryzen 9 9955HX3D, with a 42 GiB memory limit and 6 GiB
shared memory. The direct Parquet/heap clusters had 4 GiB shared
buffers, UTC, JIT off, and autovacuum off. Cloned data directories
share identical statistics. ClickBench used Arrow batches,
16 workers per Gather, a 16-worker pool, 2,176 MiB exchange
memory and 64 MiB work_mem. Taxi used PostgreSQL batches,
15 workers per Gather, a disabled worker pool and 128 MiB
work_mem. The heap control measures auto, while direct Parquet
measures both auto and force.

The archive contains paired timings, plans, query result digests,
the release comparison manifests, the test logs and the measurement
drivers. The standalone source builds are from the three commits
listed above. The input checksums and build configuration are included.
