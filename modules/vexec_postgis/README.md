# vexec_postgis

[vexec](../../README.md)'s kernel pack for [PostGIS](https://postgis.net)
(`pg_vector_executor.md` §3.17, phase VK).  An extension of its own: it
declares, in vexec's registry of kernel packs, what vexec cannot know of
PostGIS's geometry functions, so that a qual or a target over them runs a
batch's rows at a time in vexec's vector nodes, where it ran row by row.
Every result it does not take from a prefilter is PostGIS's own function's,
called by vexec through fmgr.

| Declaration | Functions | What vexec does |
|---|---|---|
| never raises | `&&` and the other eleven 2-D box operators (`geometry_overlaps`, `_same`, `_contains`, `_within`, `_left`, `_overleft`, `_below`, `_overbelow`, `_overright`, `_right`, `_overabove`, `_above`); `ST_SRID(geometry)` | calls PostGIS's function on every row |
| check: the value is a point | `ST_X`, `ST_Y` | calls PostGIS's function where the check passes; any other row goes to PostgreSQL's evaluator, where PostGIS raises its error |
| prefilter: the boxes' short-circuit | `ST_Intersects`, `ST_Touches`, `ST_Overlaps`, `ST_Crosses`, `ST_Disjoint`, `ST_Contains`, `ST_ContainsProperly`, `ST_Covers`, `ST_Within`, `ST_CoveredBy`, `ST_Equals` | evaluates the bounding-box checks and eligible point-in-polygon tests described below. PostgreSQL evaluates undecided rows in order |
| prefilter: XY line length | `ST_Length(geometry)` | accumulates segment lengths directly from serialized 2-D LineStrings and MultiLineStrings. PostgreSQL evaluates other inputs and nonfinite lengths |

For a constant polygon or multipolygon of up to 1 MiB with finite, closed
2-D rings and a cached box, the pack builds a Y-interval index once per
expression. For each planar point, it skips edge ranges outside the point's
latitude or Y coordinate, then checks the winding number against the exterior
and interior rings. Boundary points and uncertain floating-point signs go
through PostGIS. This applies to `ST_Intersects`, `ST_Disjoint`, polygon-first
`ST_Contains` and `ST_Covers`, and point-first `ST_Within` and `ST_CoveredBy`.
The planner accounts for this path when the column has a 2-D point typmod.

For `ST_Intersects`, the same literal index can also classify 2-D LineStrings
against a single simple shell, using the line tests described below.
For PostgreSQL batches, the planner checks shell eligibility for literals
up to one database page when the column is a typed XY LineString. Arrow
keeps the ordinary scan cost because converting the other input columns
can outweigh this predicate's savings. Both formats can use these tests
in a vector plan with literals up to the 1 MiB limit.

- **PostGIS versions.** The pack supports 3.7.0 and 3.7.0rc2. Both use the
  same serialized geometry format and box checks for the declared functions.
  Calls on other versions go through PostgreSQL's row evaluator.
- **A reader of its own** (`src/reader.c`), written from the format's
  description, PostGIS's `liblwgeom/gserialized.txt`: the header, the
  version 2 flags, the extended flags, the cached box, and the bodies of
  points, lines, polygons, circular strings and collections.  It decides
  nothing for a version, a flag or a type the description does not give --
  NURBS curves, triangles, TINs, polyhedral surfaces, curve polygons -- nor
  for a value it would read past its end, nor gives a box with a NaN in it.
  It includes no PostGIS header and copies no PostGIS code; PostGIS's code
  was read only to check behaviour.
- **No kernel ABI.**  The pack's checks and prefilters are C functions of
  fmgr's version-1 convention; a prefilter reports an undecided row by a soft
  error.  The pack includes only PostgreSQL's headers and vexec's
  `vexec_kernels.h`.
- **Preloaded**, on every server, in any order with vexec:
  `shared_preload_libraries = 'vexec_postgis,vexec'`.  `CREATE EXTENSION
  vexec_postgis` adds only what a person and the tests ask of it:
  `declarations()`, `prefilter()`, `is_point()` and `reader()`.

PostGIS 3.7.0's `ST_Equals` compares its two boxes through
`gbox_same_2d_float()`, whose tests of the minimums compare one box's value
with itself, so only the maximums decide (`liblwgeom/gbox.c:195-203`).  The
prefilter decides exactly where PostGIS does, and no more.

## Spatial joins

For an inner join on `ST_Intersects(a.geom, b.geom)`, `vexec.mode=auto`
can choose a `SpatialBoxJoin` in place of repeated GiST probes. It packs
one input into a temporary bounding-box index and scans the other input.
PostGIS evaluates the original predicate on every candidate pair that
the pack cannot decide. The index is built in blocks sized
from `work_mem`. For a fully consumed join that exceeds one block, the
planner compares rescanning the probe input with partitioning both inputs
in temporary files. It costs temporary I/O and the estimated number of
partitions each probe will visit. Each build row belongs to one partition.
A probe is routed to every overlapping partition extent, including when
its distance radius crosses a partition boundary. Skewed partitions replay
their own probe file for additional blocks. EXPLAIN ANALYZE reports
`Spatial Partitions` and `Routed Probe Tuples` when routing runs.
For wide spilled rows the executor can retain the geometry key within the
block budget. A rejected candidate then avoids fetching the projected row.
EXPLAIN ANALYZE reports `Spilled Key Rechecks` and `Spill Payload Reads`.

This path accepts base tables with ordinary scan filters. A single
intersection predicate requires both columns to declare the same positive
SRID. With an explicit PostGIS `a.geom && b.geom` guard on the same
columns, it also accepts unconstrained geometry from temporary tables when
PostgreSQL evaluates the guard first. It retains both SQL predicates. For
example, `geometry(LineString,4326)` can join to `geometry(Geometry,4326)`.
The planner costs both input orientations alongside its usual paths.
For typed planar line–polygon intersections, it uses the analyzed geometry
widths and estimated candidates per probe to price reusing a complex polygon
across consecutive PostGIS calls. Use
`EXPLAIN (ANALYZE, BUFFERS)` to see the chosen plan. A spatial join reports
its build blocks, spilled rows, and exact predicate tests. The index returns
candidate positions in batches of up to 64. Only matches form joined tuples.
Compare `Box Candidates` and `Joined Tuples Formed` in EXPLAIN ANALYZE to
see how many candidate pairs avoided copying the projected attributes.

The default index is a packed tree. The [experimental grid](../../doc/benchmarks/2026-12-12-geo-indexes/GRID.md)
can replace it for individual resident inner-join blocks of at least 2,048
rows. It sizes both axes from the input extent and uses the same memory
as the tree. Crowded cells, wide keys, partitioned joins and spills keep
the tree. Look for `Grid Blocks` in EXPLAIN ANALYZE. To experiment, build
`modules/vexec` from clean objects with `VEXEC_SPATIAL_GRID=1`. Use the
same setting for this pack's `installcheck` to include `spatial_grid`.
This is a per-query index and requires no schema changes.

For `ST_Intersects` between a 2-D LineString and a Polygon or Geometry
column, a repeated polygon can use a prepared edge index. A strictly
interior vertex proves intersection. It tests the first and last distinct
vertices, then samples up to three more by position along the vertex array.
This also works on closed ways. To rule out an intersection, the index
stores the shell's extrema along X, Y, X+Y and X−Y. For every segment,
both ends must lie strictly beyond the same bound. The bound can differ
between segments. If these tests are inconclusive, the pack checks the
whole line envelope against the shell's indexed edges. When all edge
boxes miss it, the winding number at one corner applies to the entire
envelope. The index skips chains to the left and counts crossings of
chains to the right using only the two endpoints. Each range keeps exact
Y bounds and outward-rounded X bounds. A sampled vertex can use the same
test. PostGIS checks unresolved crossings and boundary cases.
The fast path requires one simple shell that winds once around its box
centre, a line with two distinct vertices, finite XY values and geometries
of at most 1 MiB each. The executor
uses spare block memory for build polygons. If it packs the lines instead,
it prepares a probe polygon once when the first batch has at least four
candidates and reuses that index across batches. It reserves at most 64 KiB
from the payload budget for this case and can also use unspent block memory.
The executor stops trying this shortcut if the first 32 attempts decide no
pairs. EXPLAIN ANALYZE reports `Prepared Build Rows` or `Prepared Probe Rows`
and counts both positive and negative decisions under `Prepared Predicate Tests`.

When an inner join builds on eligible polygons and a line has several
box candidates, the executor can fetch and decompress the line once for
all their predicate checks. It keeps at most one such line per join,
subject to the block's remaining preparation budget and a 1 MiB size
limit. EXPLAIN ANALYZE reports `Detoasted Probe Rows` when this happens.
See the [Thailand measurements](../../doc/benchmarks/2026-12-13-osm/README.md#reusing-toasted-lines)
for the difference between a fresh load and an analyzed join.

`SpatialBoxJoin` also supports inner and left joins, `EXISTS`, and `NOT EXISTS` with these
PostGIS predicates on columns declaring the same positive SRID.

- `ST_Touches`, `ST_Crosses`, and `ST_Overlaps` use overlapping boxes to
  find candidates on 2-D geometry columns. PostGIS decides each candidate,
  including shared endpoints, shared edges, and overlapping interiors.
- `ST_Contains(area.geom, point.geom)`, `ST_Covers(area.geom, point.geom)`,
  `ST_Within(point.geom, area.geom)` and `ST_CoveredBy(point.geom, area.geom)`
  accept a point or multipoint and a polygon, multipolygon or generic
  geometry column. Only eligible shapes use the prepared polygon test. The executor
  keeps SQL argument order whichever input it indexes. An eligible build
  polygon can decide an interior point using its prepared edge index.
  PostGIS checks boundary points, including points on the edge of a hole.
- `ST_DWithin(a.geom, b.geom, 500.0)` uses a constant radius in the planar
  geometry's coordinate units. The tree expands each probe box on all four
  sides and PostGIS checks the exact distance of every candidate. The radius
  must be finite, nonnegative, and below the maximum single-precision float
  used by PostGIS's distance routine. Other radii and the `geography`
  overload use PostgreSQL's ordinary plans.

For inner joins, `ST_Distance(a.geom, b.geom) <= 500.0` and its commuted
form can use the same box search on 2-D `Point` columns with matching
positive SRIDs. PostgreSQL still evaluates the original comparison for
every candidate. The radius has the same restrictions as above. In auto
mode the planner considers unfiltered inputs without a row goal, builds
on the smaller side (at least 64 estimated rows), and requires statistics
on the larger side. The search diameter must be less than half its longer
axis. Statistics affect the plan choice only. The exact test and the boxes
use the current rows.

For these selective point joins and `ST_DWithin` on the same point types,
auto mode can consider a tree with as few as 4,096 estimated rows on the
larger side. Raising `vexec.min_rows` above its default of 10,000 disables
this exception. Scan thresholds and the rules for other joins stay the same.

For a spatial `LEFT JOIN`, the executor indexes the preserved side.
It emits every matching pair, then each unmatched physical row once with
NULLs on the right. This works for unindexed PostGIS and GeoParquet
inputs, including duplicate rows and zones with no events. A post-join
filter that needs the null-extended rows keeps PostgreSQL's ordinary plan.

```sql
SELECT d.id, count(e.id)
FROM districts d LEFT JOIN events e ON ST_Within(e.geom, d.boundary)
GROUP BY d.id;
```

An inner box join can feed a second inner box join when its output
columns are plain variables. This preserves all combinations of matching
zones for a route, including overlapping zones and repeated route IDs.
For example, count cross-zone pairs with

```sql
SELECT count(*) FILTER (WHERE a.id <> b.id)
FROM routes r
JOIN districts a ON ST_Within(r.pickup, a.geom)
JOIN districts b ON ST_Within(r.dropoff, b.geom);
```

Look for two `SpatialBoxJoin` nodes. At the default `vexec.min_rows`,
the second join can qualify on the estimated number of pairs before
filtering. The planner leaves two separate references to a routes table
intact. Replacing a self-join by one reference requires a unique, non-null
key and equivalent restrictions on both references.

For a spatial `EXISTS`, the executor indexes a block of outer rows and
returns each one at its first match. A match bit follows each physical row
through its block, preserving duplicates when multiple shapes or partitions
match. EXPLAIN identifies this path with `Join Type: Semi`.

For an unfiltered inner join with an indexed point column, the planner can
also choose a nested loop with a `SpatialExtentFilter`. It costs the number
of polygon probes using PostGIS statistics. At execution it scans the points
once to compute their actual extent, filters the other input against that
extent, and passes each surviving geometry to the regular parameterized
index scan and exact PostGIS recheck. Stale statistics affect the choice of
plan only. EXPLAIN ANALYZE reports rows outside the point extent.

For a point–polygon join, the same runtime extent can filter the polygon input
before a `SpatialBoxJoin` builds its index. An eligible build polygon gets a
prepared edge index on its second candidate visit if the block has space.
EXPLAIN ANALYZE reports the number of prepared build rows, cumulative bytes
allocated for their indexes, and pairs decided by them. Each build block streams the points
and applies the original predicate. The planner also prices individual index
fetches for table sources that report their cost.

For an unfiltered line–polygon intersection, the planner can also use
`SpatialExtentFilter` when one index search costs less than scanning the
polygon input and the full polygon build is estimated to fit in one
in-memory block. When only the polygon input reaches `vexec.min_rows`,
the lines must fill at least one `vexec.batch_rows` batch and pruning
must be expected to leave fewer polygons than lines. This allowed
[Berlin's H3 assignment](../../doc/benchmarks/2026-12-13-osm/README.md)
to use one GiST search at the default thresholds. The executor scans the
visible lines to compute the search box, including lines added since ANALYZE.

For both point and line extents, the polygon lookup can use a GiST or
SP-GiST index whose leading key supports the pack's 2-D `&&` operator.
Partial indexes and ND-only operator classes are ineligible. Look for
`Extent Index` and `Extent Index Searches` in EXPLAIN ANALYZE. On the
[OSM fixture](../../doc/benchmarks/2026-12-12-geo-indexes/README.md),
using an existing SP-GiST index saved 41.5% on the way–cell join.
GiST still gave the fastest result on that fixture.

### Pruning an indexed join before ANALYZE

For a large, geographically compact batch without statistics, psql can
generate a scalar subquery for the batch extent. Run this example from
the module directory with your own relation and geometry column. Both
geometry columns must declare the same positive SRID. The indexed side
needs a 2-D overlap index, such as GiST.

```sql
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL vexec.mode = auto;
\set extent_relation staging.tracks
\set extent_column path
\i batch_extent.sql

SELECT t.id, a.id
FROM staging.tracks t JOIN areas a
  ON a.shape && :batch_extent
 AND ST_Intersects(t.path, a.shape);
COMMIT;
```

The [helper](batch_extent.sql) quotes the identifiers and reads the SRID
from the column declaration. The extent is computed inside the join
statement using its snapshot. Keep the original exact predicate. Use
the same unfiltered table and column for the extent and the inner join.
For a quoted name pass the relation as a regclass string and the column
as its literal name, as in the [regression test](test/sql/batch_extent.sql).

Look for a single index search feeding `SpatialBoxJoin` in
`EXPLAIN (ANALYZE, BUFFERS)`. Measure the cost of the extra scan on your
data. This is opt-in because a small input, a wide extent or a native
nested loop can leave too little work to prune. Ordinary SQL and planner
settings are unchanged when the helper is unused.

For WGS84 batches with distant outliers, a single rectangle can cover
most of the indexed table. For a geometry column declared with SRID
4326 and valid longitude and latitude coordinates, the same helper
also sets `:batch_extents`. Use it in place of the single rectangle
in the join above.

```sql
SELECT t.id, a.id
FROM staging.tracks t JOIN areas a
  ON a.shape && ANY (:batch_extents)
 AND ST_Intersects(t.path, a.shape);
```

The subquery groups by two-character geohash and takes the extent of
the full geometries in each group. A track crossing a cell boundary
remains covered. `ANY` tests a row once even if it overlaps several
rectangles. Keep the single extent for compact imports and ordinary
index probes for small batches. In the [outlier experiment](../../doc/benchmarks/2026-12-14-extents/README.md)
the grouped filter reduced the polygons entering the join from 34,065
to 653. Computing the groups cost extra time on compact input.

To compare every pair and the loader’s grouped, ordered cell arrays on an existing OSM import, run
this command from the module directory. Both tables must be on the search path. The benchmark keeps the session’s parallel and JIT settings and alternates native and automatic plans. Inputs without `h3_3_multi_regions` run the pair comparison alone.

```sh
psql -X -d osmworld -v ways=ways_32767 -v cells=h3_3_bounds_complex -f test/way_join_bench.sql
```

To time the cross-cell import itself, run the following on a disposable database
containing the loader's way schema and populated cell boundaries. The TSV path
is read by the server. The benchmark creates a scratch schema in a transaction
and rolls it back. It compares heap and managed Parquet under both executor modes,
times COPY, assignment, the destination write and each index, then checks every
ID and ordered array against native heap execution. The GiST build is reported
separately from the loader's ID index. For older exports or optional loader
columns, pass their actual comma-separated COPY column list with `-v way_columns`.
The ID index includes `version` and `geom_hash` when both columns exist.

```sh
psql -X -d osmworld -v input=/input/ways/32767.tsv -f test/way_load_bench.sql
```

## Building and testing

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config          # vexec installed there
make PG_CONFIG=... install
test/run.sh test       # the pack's suites on one node, with the pack and without it
test/run.sh corpus     # PostGIS's own core regression tests, off, force, and force with the pack
test/run.sh cluster    # a coordinator and its segments of the Cloudberry port
```

To benchmark a constant polygon against a point table, supply a headerless
CSV containing a bigint ID and a hex WKB point in each row.

```sh
psql -X -d bench -f test/bench.sql < points.csv
psql -X -d bench -v joins=1 -f test/bench.sql < points.csv
```

The point benchmark compares the auto and force results with PostgreSQL with `EXCEPT ALL` and alternates
five timed runs per mode after warmup. The optional polygon benchmark measures
a temporary GiST on the smaller input and tile ranges for touched and interior
cells. It reports preparation time separately and checks every matching ID pair.

The legs run in containers of pg_accel's port image, which carries PostGIS
3.7.0 and its build tree.

- `reader` -- the reader against PostGIS over a corpus of random geometries
  and edges: for every value it knows, its type, its emptiness and its box
  are PostGIS's, and SRIDs' bytes are equal where SRIDs are.
- `declarations` -- PostGIS's own functions against the declarations,
  without vexec, over every pair of the corpus: each prefilter's answers are
  the predicate's own, on no pair it raises on; the box operators and
  `ST_SRID` raise nothing; `ST_X` and `ST_Y` raise nowhere the check passes,
  and everywhere else.
- `answers` -- queries over every declared function give PostgreSQL's
  answers -- rows and errors -- in vexec's force mode in both batch formats;
  the same expected output with the pack and without it.
- `plans`, `versions` -- the declared calls named in EXPLAIN, and
  `ALTER EXTENSION postgis UPDATE` to a version the pack does not name, in
  another session, unbinding them in this one.

The PostGIS corpus harness normalizes scan names in the `qnodes` helpers
of a temporary copy of the core regression SQL. It maps `Vec Seq Scan`
to `Seq Scan` and `Vec Bitmap Heap Scan` to `Bitmap Heap Scan` before
PostGIS compares the results with its expected output. The remaining
scan names, node sequence, counts and query results are compared as before.
`test/corpus-kept` holds explicitly reviewed differences between sessions.

## Licence

Apache-2.0: the pack includes no PostGIS header and copies no PostGIS code.
PostGIS is under the GPL, version 2 or later.  The licence is the user's to
confirm (`pg_vector_executor.md` §8).
