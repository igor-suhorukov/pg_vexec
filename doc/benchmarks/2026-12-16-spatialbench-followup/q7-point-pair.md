# SpatialBench Q7 point-pair length

On the six-million-trip SpatialBench v0.1.0 SF1 GeoParquet input, the
original Q7 SQL went from **359.868 ms to 210.801 ms** with pg_vexec
`auto`. The candidate was faster in all five timed pairs. Its VecScan
runs vector kernels for the detour ratio, and both plans use worker
top-N sorts. All ranked rows matched. A binary COPY of all six million
trip IDs and segment lengths also produced identical SHA-256 digests.

The PostGIS pack binds `ST_Length(ST_MakeLine(a,b))` for two columns
with the same planar XY point typmod. It evaluates the length of a
single segment from the point coordinates. PostgreSQL's original
expression handles unsupported representations and nonfinite or
overflowing cases. The pack tests check coincident points, empty
points, NULLs, extreme coordinates, and both batch formats.

## Measurement

The baseline was pg_vexec `3898b32`. Both builds used PostgreSQL
`REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`,
PostGIS 3.7.0, and the same private cluster pinned to CPUs 0–15. The
restored GeoParquet files matched all ten file sizes and row-group
counts in the archived fixture manifest. Enable `auto` and use the
original [Q7 SQL and fixture](../2026-12-15-spatialbench-off-auto/measurements-current.zip).
The timing driver warmed each arm, alternated build order, discarded
one warmup pair, and used `EXPLAIN (ANALYZE, TIMING OFF, BUFFERS)`.
The direct `ST_Distance` SQL diagnostic on heap first matched the ranked
answer and established that the point-pair calculation merited a
kernel experiment.

## Performance controls

| Control | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL 19 core schedule, wall time | +0.85% | +0.67% | +0.73% |
| PostGIS 3.7.0 core, wall time | −0.05% | +0.42% | +0.19% |
| PostGIS 3.7.0 core, database active time | +0.18% | +0.24% | −0.02% |
| ClickBench 10M, sum of query medians | | +0.37% | +0.05% |

PostgreSQL and PostGIS report median paired changes. PostgreSQL used three
timed pairs in `off` and seven per enabled mode, including four with
build order reversed. PostGIS used three timed pairs per mode. The
243 PostgreSQL regression outputs and 137 PostGIS core outputs matched
their baselines in each mode, and both PostGIS uninstall checks and all
16 kernel-pack tests completed. The pg_vexec installcheck passed all
52 cases and the metamorphic run passed all 12 cases.

ClickBench used ten pairs per query and mode, with the two builds
swapped between instances for the second five pairs. All 43 answers
and plan shapes matched in both modes. Q12 in `auto` took **3.973 ms**
longer at the median of the ten paired differences.

The first kernel build enlarged the common expression state and
repeatedly slowed ClickBench Q4 and Q19 in `force`. The final kernel
keeps its state in the existing expression-specific storage. The
targeted ClickBench test reran Q4, Q16, and Q19 with both instance
assignments before the full 43-query controls.

## Other SF1 experiments

All twelve GeoParquet query answers matched the saved reference-verified
results for both builds. The isolated Q7 pairs are the basis for the
speedup above. The serial suite passes also captured the variation of
the other queries.

Capping Gather workers at four or two moved Q1 and Q3 by at most 2 ms
at the medians. Combining polygon validation with edge-index construction
saved about 1.2% on heap Q10, while GeoParquet Q10 rose from 2.295 s
to 2.335 s. The production kernel change is limited to the point-pair
length.

The Q11 GeoParquet setting sweep kept the exact count of 176,391.
Increasing `work_mem` from 128 MB to 256 MB eliminated 19,405 temp
blocks written but moved the median from 6.227 s to 6.400 s. At
128 MB, raising the total parallel worker budget to 12 and 16 gave
medians of 5.007 s and 4.790 s, respectively. The
[inline Q11 query](q11-inline.md) uses the original eight-worker
budget and has its own paired measurements.

The [measurement archive](q7-measurements.tar.gz) contains raw elapsed
times, plans, answer checks, the guard results, and the Q7 timing
driver.
