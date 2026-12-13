# OSM spatial queries on PostgreSQL 19

Baseline `d245fd3`, PostgreSQL `origin/REL_19_STABLE` at
`29552d60514c85a069245110f3754f21ea8be32e`, PostGIS 3.7.0,
GEOS 3.13.1, GCC 14.2, AMD Ryzen 9 9955HX3D. All times are median
server execution milliseconds. Lower is better.

## Indexed build for a local batch of lines

One GiST search can make the 41,380-row global polygon table the
smaller input to the join. pg_vexec was already costing a
spatial join using the larger input's cardinality, but it skipped the
extent estimate if the lines alone fell below 10,000 rows.

With unmodified pg_vexec, lowering `vexec.min_rows` to 1 brought the
[Berlin assignment](potential.csv) from 39.459 to 4.453 ms. The
[scale experiment](scale.csv) showed a drawback. With one Moscow way
a nested loop took 0.013 ms and the extent plan took 0.018 ms, plus
extra planning time. The new rule keeps the global setting. Below the
threshold it considers indexed extent pruning only for at least one
batch of lines (4,096 by default), with a qualifying larger build that
would fit in memory and fewer estimated remaining polygons than lines.
The existing index and complete plan cost checks still apply.

[23 Berlin pairs](extent.csv) with both sessions on defaults for the
planner and 128 MB work_mem gave the following results.

| Query | Before | After | Time saved |
|---|---:|---:|---:|
| H3 join | 37.466 | 3.551 | 90.5% |
| Ordered H3 arrays | 38.264 | 4.948 | 87.1% |

One GiST search returned two cells. The executor checked 10,033 box
candidates and returned 5,320 pairs. With [Arrow in reverse order](extent_arrow.csv)
assignment took 39.505 → 4.542 ms. The Berlin graph query kept its
native bitmap scan (0.361 → 0.372 ms).

[Physical prefixes](scale_clean.csv) of 4,096 lines took 37.088 → 2.849 ms
in Berlin, 34.835 → 1.816 ms in Moscow and 34.272 → 10.524 ms in
Thailand. At that size planning took an extra 0.09–0.11 ms. In the
[reverse run](scale_reverse.csv) all three execution gains persisted.
The 1–1,024 row samples retained their plans. At one row the second
server was 0.012–0.018 ms slower in both orders. Use the plan and
repeat measurements for such short statements.

For similar imports, analyze the staging relation before the join and
look for one `Extent Index Searches` in EXPLAIN ANALYZE. The loader
normally creates the staging table immediately before assignment.
A fresh unanalyzed table has no histogram for this optimization.
Keep a compatible full GiST or SP-GiST index on the cells. The runtime
scan uses all visible lines, including outliers added after ANALYZE.

The core passed 50 installcheck tests, 12 metamorphic cases (seed 1949)
and PostgreSQL's 243-test parallel schedule separately with vexec
installed, off and in explain mode. The pack passed 14 tests including
the new threshold checks. The 382 nonspatial queries kept their plans and
answers. Median candidate/baseline ratios were 1.0023 on [CPU 4](general1.csv)
and 0.9977 [reversed on CPU 6](general1rev.csv). Only `length` was
over 2% slower in both. Repeating it for 151 pairs gave
[+0.7%](length1.csv) and [+0.4%](length1rev.csv).

## Reproduction

Use the [regional setup and data hashes](../2026-12-12-three-regions/README.md#reproduction).
All four input checksums matched. The two query sources and loader
schema in `openstreetmap_h3` at `6c8e5223c238` were unchanged from the
earlier fixture. Data © OpenStreetMap contributors. Berlin covers metro
infrastructure (5,292 ways), Moscow the city extract (1,234,938 lines)
and Thailand the loader's special partition 32767 (12,710 ways).
The graph query uses the routing predicate, partial index and fixed
test windows described in the regional setup. Assignment measures
the SELECT, including UNION and ordered arrays. Only Thailand's
special partition normally goes through this stage.

Build the default extensions with PGXS, COPT=-Werror, without the
experimental grid. Clone one stopped, analyzed database for each
build. Set PGUSER and PGDATABASE to postgres. Use the same PID namespace
as the server for CPU affinity. Run from this directory, using private
socket directories below. Both regional drivers compare sorted rows
including duplicates to native PostGIS. They alternate execution order
after two warmup pairs and time EXPLAIN ANALYZE with node timing off.
The scale driver disables synchronized sequential scans to sample the
same heap prefix in each clone. CSV columns follow argument order,
including in reversed trials.

```sh
a=/work/s0  # baseline
b=/work/s1  # indexed extent change only
c=/work/s1a # fresh clone of the same build
r=../2026-12-12-three-regions/bench.py
g=../2026-12-12-aggregate-kernels/bench.py
python3 "$r" "$a" "$a" --cpu 5 --pairs 13 --cities berlin --after-min-rows 1 --queries pairs assignment
python3 scale.py "$a" "$a" --lower-threshold
python3 scale.py "$a" "$c" --pairs 21
python3 scale.py "$c" "$a" --cpu 6 --pairs 21
python3 "$r" "$a" "$b" --cpu 5 --pairs 23 --cities berlin --queries pairs assignment graph filter
python3 "$r" "$b" "$a" --cpu 6 --pairs 17 --layout arrow --cities berlin --queries assignment pairs
python3 "$g" "$a" "$b" --cpu 4 --pairs 19 --modes auto
python3 "$g" "$b" "$a" --cpu 6 --pairs 19 --modes auto
python3 "$g" "$a" "$b" --cpu 5 --pairs 151 --modes auto --queries length
python3 "$g" "$b" "$a" --cpu 4 --pairs 151 --modes auto --queries length
```
