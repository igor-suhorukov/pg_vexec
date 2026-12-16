# Iterate the prepared polygon edge tree

SpatialBench v0.1.0 SF1 Q10 and the inline Q11 variant both run exact
point-in-polygon rechecks after GiST probes. The prepared edge tree
already stored its nodes in preorder. Each node now stores the index
following its subtree. A point recheck advances to the adjacent child
when the range can intersect the ray, or jumps over the subtree when
the range is disjoint. It visits the same leaves in the same order and
uses the existing orientation and fallback tests.

## Paired results

| Query | Storage | Baseline | Iterative | Time reduction | Timed pairs |
| --- | --- | ---: | ---: | ---: | ---: |
| Q10 | Heap | 2.233 s | 1.633 s | 26.9% | 6 |
| Q10 | GeoParquet | 2.298 s | 1.777 s | 22.7% | 6 |
| Q11 | Heap | 4.373 s | 3.254 s | 25.6% | 5 |
| Q11 | GeoParquet | 4.794 s | 3.827 s | 20.2% | 3 |

Times are medians. The iterative traversal was faster in every pair,
with the same plan shape for each query and layout.
The baseline was `fd40484`. The builds used PostgreSQL `REL_19_STABLE`
at `29552d60514c85a069245110f3754f21ea8be32e`, PostGIS 3.7.0,
eight workers per Gather, 128 MB `work_mem`, and the same fixture and
indexes. Each sample executed the query once and compared all rows with
the reference-verified answers before measuring server execution with
`EXPLAIN (ANALYZE, VERBOSE, BUFFERS, TIMING OFF)`. The runs alternated
build order. The benchmark used the original [Q10 SQL](../2026-12-15-spatialbench-off-auto/measurements-current.zip)
and the [inline Q11 variant](../2026-12-16-spatialbench-followup/q11-inline.md).

The initial Q10 GeoParquet screen compared iterative traversal,
cancelling edge chains to the right of a point, and tighter outward
rounding of edge-range bounds. The baseline was 2.309 s. The three
candidates ran in 1.789 s, 2.297 s, and 2.307 s. The Q11 screen then
compared 8, 16, and 32 edges per leaf with iterative traversal.
The 16-edge build ran in 3.827 s. The 8- and 32-edge builds ran in
3.982 s and 3.828 s. The production change keeps 16 edges per leaf.
Increasing Q11's hash memory multiplier from 2 to 8 or 32 removed
about 27,500 temporary block writes and took 4.868 s and 4.876 s,
compared with 4.815 s at the default. Moving the exact rechecks after
the trip-key join exceeded the 35 s statement timeout.

## Regression checks

| Control | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL core schedule, wall time | −1.08% | −1.17% | +1.09% |
| PostGIS core and uninstall, wall time | +2.02% | +0.66% | +0.06% |
| PostGIS core and uninstall, active time | +1.91% | +0.75% | +0.03% |
| ClickBench 10M, sum of query medians | | −0.92% | +0.37% |

PostgreSQL used two timed pairs per mode. The PostGIS run used three
pairs per mode, plus two with the builds exchanged between instances
for `auto` and `force`. Both schedules report the median paired change.
All 243 PostgreSQL outputs and 137 PostGIS core outputs matched the
baseline for each mode. Both uninstall checks and all 16 pg_vexec
PostGIS pack tests completed. ClickBench used five timed pairs per
query and mode. All 43 answers and plan shapes matched in each mode.

The core pg_vexec and Parquet binaries have the same SHA-256 digests in
both builds. PostgreSQL's core schedule uses the core extension alone,
and ClickBench preloads the core and Parquet modules. The PostGIS
prepared kernel runs only in enabled modes. Its active-time changes
in those modes were smaller than the measured variation in `off`.

The [measurement archive](edge-tree-measurements.tar.gz) includes the
paired samples, representative plans, output checks, and control timings.
