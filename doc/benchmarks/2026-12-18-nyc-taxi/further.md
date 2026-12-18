# Further direct-Parquet improvements for taxi Q3 and Q4

A small fixed-width grouping-key cache in VecAgg and a calendar-year
interval in the timestamp kernel were prototyped against
`a8e1527`, the build containing the three previous NYC taxi
optimizations. Both queries beat ClickHouse Local on the original
Parquet files with either the group cache alone or both changes.

## Measurements

The twelve 2024 yellow taxi files contain 41,169,720 rows. PostgreSQL
19.0 with pg_vexec auto mode and ClickHouse Local 26.9.13.15 used the
same 16 physical CPU cores (0–15), 32 GiB container memory limit and
original local files. PostgreSQL used 15 parallel workers plus its
leader, while ClickHouse used 16 threads. PostgreSQL used 128 MiB
work_mem and 4 GiB shared_buffers. The PostgreSQL build had debug
assertions enabled. Each row below is the median of
nine measured pairs following two warmup pairs per query. Engine
order alternated between successive pairs. All Q3 and Q4 result
groups and counts were compared against the original PostgreSQL off
results, including warmups.

| Build | PG Q3 (ms) | CH Q3 (ms) | CH / PG | PG Q4 (ms) | CH Q4 (ms) | CH / PG |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Current a8e1527 | 225.404 | 164.748 | 0.73× | 281.882 | 216.381 | 0.77× |
| Year interval only | 218.479 | 166.815 | 0.76× | 271.416 | 218.091 | 0.80× |
| Group cache only | 132.000 | 164.792 | 1.25× | 162.674 | 223.665 | 1.37× |
| Both, first run | 116.424 | 165.705 | 1.42× | 140.836 | 223.332 | 1.59× |
| Both, repeat | 113.605 | 168.407 | 1.48× | 141.283 | 229.605 | 1.63× |

The cache alone won every measured pair on both queries. Both
optimizations together also won all 36 measured query pairs across
the first and second runs. The combined repeat medians are 32.5%
and 38.5% below the corresponding ClickHouse medians. The 23
Q3 groups and 2,048 Q4 groups retain their original counts. No
Parquet materialization, SQL rewrite or change to round-to-even
semantics was required.

## 1. Cache frequently encountered groups

In `modules/vexec/exec/vecagg.c`, the existing path builds a
`VexecAggProbe` for each key of each row, computes each key hash,
combines the hashes, and performs a group-table lookup. Q3 and Q4
read over 41 million rows into a small number of groups. A
consecutive-key fast path is of limited help when passenger counts
and distances change between adjacent rows.

The prototype adds a cache of 4,096 entries per participating VecAgg.
Each entry stores the three possible 64-bit key values, a NULL mask,
and a pointer into the existing group table (40 bytes per entry on
the tested platform, approximately 160 KiB). It uses the combined
raw bits to choose a slot. A hit compares all the bits and NULL flags
and adds one directly to the group's count state. The lookup and
the transition operate in one row loop, avoiding the per-row probe
and intermediate group-pointer array.

Cache misses use the existing SQL hash and equality path. Thus signed
zeros and NaNs that compare equal in PostgreSQL can have multiple
cache entries which refer to the same SQL group. NULLs and arbitrary
finite values use their normal group semantics. Hash collisions always
require key comparison. Out-of-range values in otherwise small key
sets need no special handling.

The path is limited to an unfiltered count(*) with two or three flat
native eight-byte keys, at least one float8, no extra group columns,
and no row-level evaluator fallback. It is attempted after the
ordinary path establishes a small group set. Its memory is charged to
the hash context. A batch with fewer than half its rows finding cache
entries disables the path. Frozen, spilled and sorted tables and
inputs using precomputed child hashes use the existing aggregation
path. Cache pointers are reset with the group table's memory.

The prototype specifically uses `vexec_aggtrans_count_run` so signed
count overflow retains the regular transition's check.

## 2. Specialize date_part('year', timestamp)

In `modules/vexec/expr/k_datetime.c`, bind a year-specific kernel.
Compute the year and its January-to-January timestamp bounds from
the first active finite timestamp. When a small sample suggests
the timestamps mostly belong to that interval, two comparisons
are sufficient to produce the year for each qualifying row.
Timestamps outside the interval use the existing Gregorian
calendar calculation. Infinity, BC dates, and the timestamp
range boundaries follow the existing year semantics. Dispersed
batches return to the original kernel.

The taxi data is predominantly within the same calendar year per
batch, which makes the interval test cheap. After the aggregation
cache removes much of the grouping work, this smaller kernel's
improvement accounts for a meaningful share of the remaining time.

## Validation and integration

The prototypes are available as two independent patches in the
measurement archive. They were compiled in isolated containers with
`COPT=-Werror` and checked to apply to the current source tree.
The repository's production sources and commits were left intact.
The targeted edge-case test performed 64 comparisons against off
mode across serial/parallel execution, PostgreSQL/Arrow batch layouts
and two work_mem limits. The plans included 32 cases with group-cache
hits, four with spills and four with frozen tables. All comparisons
passed. Tested values included NULLs, both signed zeros, NaNs, infinities,
BC dates, and the minimum and maximum supported timestamp years.

54 of the 55 extension regression tests passed on this assertion-enabled
PostgreSQL build, as did all 12 metamorphic cases. The remaining test,
`vexec_batch_membership`, triggered the assertion
`classid != RelationRelationId` in PostgreSQL's aclchk.c. The same test
reproduced the identical assertion on the unmodified baseline library.
The six tests interrupted by recovery were run again with the
prototype and passed.

The prior REL_19_STABLE, PostGIS 3.7.0 and ClickBench 10M timing results
apply to the earlier three commits. Before integrating these two
prototypes, repeat those performance comparisons using the existing
baseline/candidate crossover procedure.

The archive includes the benchmark driver, raw per-execution
timings, off-mode reference results, PostgreSQL EXPLAIN JSON plans,
synthetic edge-case comparison script and regression logs.
