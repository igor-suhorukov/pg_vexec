# OSM line intersections in Berlin, Moscow and Thailand

This comparison starts at `18210f5` and ends at `e82b018`. The test
builds share the same PostgreSQL, PostGIS and pg_vexec core binaries.
Only the PostGIS pack changed. All measurements use PostgreSQL 19.0
from `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`.

## Queries and data

The [driver](bench.py) uses two queries from `openstreetmap_h3`
at `cc006aaff5be`.

* `graph` follows `region_graph/.../PostgresRegionSource.java`'s WAYS
  query, including the routing predicates, `&&`, `ST_Intersects`, tags,
  node references, `ST_AsBinary` and ID order. Each full table has
  the partial GiST index from `region_graph_indexes.sql`. The WKB is
  supplied as a constant, as in a custom plan. A parameter in a generic
  plan does not qualify as a literal. `filter` isolates the intersection
  on all ways and projects IDs. `rect` substitutes a rectangle.
* `assignment` follows the SELECT in `ways_32767_import.sql`. It joins
  ways to the 41,380 segmentized cells with `ST_Intersects`, combines
  with the existing-cell branch using UNION and orders the cells within
  each array. All three inputs have no previous assignment here, so that
  branch unnests a NULL smallint array. `pairs` measures the join alone.
  These queries use analyzed tables. Timings exclude import and writing
  the final table. The loader's original typed Thailand table and actual
  array column are also covered by [separate controls](guard.csv).

| Input | LineStrings | Routable rows | Rows returned by graph | H3 matches |
|---|---:|---:|---:|---:|
| Berlin metro | 5,292 | 724 | 569 | 5,320 |
| Moscow city extract | 1,234,938 | 465,135 | 270,830 | 1,235,520 |
| Thailand ways partition 32767 | 12,710 | 9,044 | 6,684 | 25,713 |

The Berlin source covers metro infrastructure. Thailand's partition
contains unusually long ways. Results for these two extracts have
limited geographic scope. Moscow also has a separate 38,960-row
unindexed sample (`id % 32 = 0`) to test scans without the routing
index. For Berlin and Moscow I applied the assignment query to all
exported lines to study the spatial workload. The loader normally
assigns just its special partition this way.

For repeatable region inputs I chose 128-edge planar buffers centered
at (13.40, 52.52), (37.62, 55.75) and (100.50, 13.75) with radii of
0.145, 0.16 and 4.5 degrees respectively. These are test windows.
The geometries, tags and node references of the ways come from local
OpenStreetMap data, © OpenStreetMap contributors.

## Measured results and recommendations

All times below are median server execution milliseconds with pg_vexec
in auto mode. The [full Moscow comparison](moscow.csv) used nine pairs.
The shorter [regional repeat](regions5.csv) used 35 pairs on CPU 5.
The [initial run](regions.csv) on CPU 7 had wide timing ranges, so I
repeated the regional queries on CPU 5 and also ran a
[reverse-order check](regions_reverse.csv) on CPU 4.

| Input and query | Baseline | Final | Change in time |
|---|---:|---:|---:|
| Berlin metro H3 join | 47.510 | 40.170 | −15.45% |
| Berlin metro assignment | 49.167 | 42.431 | −13.70% |
| Berlin metro graph | 0.371 | 0.391 | +5.39% |
| Moscow full H3 join | 733.319 | 528.260 | −27.96% |
| Moscow full assignment | 1,201.786 | 984.936 | −18.04% |
| Moscow full graph | 304.145 | 194.140 | −36.17% |
| Moscow full filter | 415.338 | 232.819 | −43.94% |
| Thailand H3 join | 32.411 | 32.288 | −0.38% |
| Thailand assignment | 41.277 | 40.903 | −0.91% |
| Thailand graph | 7.128 | 6.181 | −13.29% |
| Thailand filter | 10.968 | 7.547 | −31.19% |

* **Berlin.** At 5,292 ways the default 10,000-row threshold kept
  the extent filter out of the plan. In a transaction for a similar
  small extract, test `SET LOCAL vexec.min_rows = 1000` before assignment.
  With statistics and 128 MB of work_mem, this let the executor
  find two cells in one GiST search. A [31-pair comparison on the
  final build](local.csv) reduced the join from 36.815 to 2.967 ms
  and assignment from 39.059 to 4.511 ms. This is a separate setting
  experiment. Check EXPLAIN for `SpatialExtentFilter` and the extent
  index. The code leaves global defaults alone. The default graph
  query stayed on a native bitmap scan. Its 20 µs increase on CPU 5
  changed direction on CPU 4.
* **Moscow.** Keep the routing partial GiST index. Use the actual
  region WKB as a plan constant where possible. The [full Arrow
  graph query](arrow_full.csv) also improved from 303.805 to 196.592
  ms. The direct filter used an ordinary sequential scan in Arrow.
* **Thailand.** Gains came primarily from filtering ways by a fixed
  polygon. The assignment timings were close. In the initial run
  the graph query was 2.62% slower. The CPU 5 repeat and the CPU 4
  reverse run were faster. The long lines often span cells, so their
  entire envelope rarely fits on one side of an edge. The [original
  loader controls](guard.csv) include a 5.86% slowdown at 4 MB in
  one series. The [repeat](assign.csv) measured 1.50% slower and
  the [reverse Arrow comparison](guard_arrow.csv) 2.02% faster.
  Two [reversed PostgreSQL runs](spill.csv) at 4 MB, each with 53
  pairs, measured 60.454 vs 60.633 ms (+0.30%) and 59.503 vs
  58.214 ms (−2.21%) in baseline-to-final order. The initial slowdown
  did not repeat consistently.
  I would keep the earlier [memory and plan guidance](../2026-12-12-osm-refinement/README.md#applying-the-results-to-openstreetmap_h3)
  and check the plan on the actual partition.

## Experiments behind each change

HeavyDB `c657848d2f69` checks bounding boxes before line and ring
segments in `QueryEngine/ExtensionFunctionsGeo.hpp`, especially
`ST_Intersects_LineString_Polygon` and `distance_ring_linestring`.
SedonaDB `fafee86cb611` reuses a prepared probe across candidates
in `rust/sedona-spatial-join/src/refine/geo.rs`. Its `tg.rs` uses
geometry complexity to choose a side and supports Y stripes. I examined
whether the existing pg_vexec edge index could do more work for a
repeated literal and for short lines. No external engine code or
tolerance rule is used.

1. **Reuse a constant polygon** (`0e93bf7`). A prepared polygon
   already had a Y index for points. On lines the old evaluator
   passed overlapping boxes back to PostGIS. The pack now shares
   that tree with the simple-shell line evaluator. The planner
   only discounts typed XY line scans when it can certify a shell
   within one page of literal data. [Nine full Moscow pairs](literal_large.csv)
   put the graph query at 303.772 vs 193.231 ms. The
   [25-pair comparison](literal.csv) put Thailand at 7.966 vs 6.724 ms.
   Berlin kept its native scan. [Forced vector execution](literal_force.csv)
   took Berlin's filter from 1.881 to 0.808 ms.
2. **Check the whole way's envelope** (`f3ef66b`). In the
   [native potential check](potential.sql), 4,704 of Berlin's 4,713
   non-matching box candidates and 9,442 of 9,444 Moscow sample misses
   also missed when the line was replaced by its envelope. When
   cheaper tests cannot decide a pair, the pack computes a tight envelope
   from all validated vertices. If no polygon edge box touches it,
   the winding number at the lower left corner applies throughout.
   The new test is conservative and keeps possible crossings on PostGIS.
   [23 paired measurements](envelope_d.csv) show the Berlin join
   falling from 49.212 to 40.338 ms and the Moscow sample join from
   21.580 to 12.989 ms. Testing envelopes up front on short lines left
   812 and 866 exact checks respectively. Testing them after cheaper
   checks on all eligible lines left 504 and 374. Keeping the extra
   loop in a separate function also avoided a roughly 5% point-control
   slowdown seen in the inline prototype.
3. **Keep ordinary Arrow scan costing** (`e82b018`). The first
   estimate made an unindexed wide query switch to an Arrow vector
   scan. In [31 pairs](cost_arrow.csv), retaining the old costing
   reduced that query from 9.924 to 9.280 ms. Against the starting
   revision, the [same query](new_arrow.csv) was flat at 8.959 vs
   8.956 ms. There is a tradeoff. The unindexed Moscow sample's narrow
   Arrow filter also keeps the old sequential scan, losing a gain
   seen in the prototype. The estimate has no information about
   the other projected fields. Arrow plans selected on other grounds
   still use the prepared line test. PostgreSQL batches retain the
   discount.

Exact checks from [the join plans](counters.txt) are shown below.
The file contains groups 0, 1 and d in this table's row order. The
last change only affects the literal scan estimate. The number of
exact checks can vary slightly with scan order because the executor
prepares a key after reuse.

| Input | Box candidates | Before the envelope change | With envelope check |
|---|---:|---:|---:|
| Berlin | 10,033 | 4,479 | 504 |
| Moscow sample | 48,421 | 7,706 | 374 |
| Moscow full | 1,538,527 | 247,965 | 11,494 |
| Thailand | 29,459 | 1,371 | 1,349 |

## Regression checks

I used medians of server execution times from EXPLAIN ANALYZE with
node timing disabled. The regional driver warms each side twice and
alternates the order in each pair on the same CPU. It compares the
SHA-256 of sorted output rows from both revisions against native
execution, keeping duplicate rows and array ordering. CSV files
use the first socket as the percentage denominator. Reverse runs
list the new revision first.

The pg_vexec PostGIS pack passed all 14 tests including new coverage
for mixed geometry columns, closed lines, holes, boundaries, SRID
errors, toasted lines and envelopes. The [additional geometry check](../2026-12-12-osm-refinement/verify.sql)
matched all 48,648 results on 49,152 lines with both layouts. The
unchanged core passed 50 installcheck tests, 12 metamorphic cases
and PostgreSQL's 243-test parallel schedule separately in installed,
off and explain modes.

### PostGIS 3.7.0

[The release driver](../2026-12-12-osm-refinement/postgis.py) compared
the 137 configured core SQL outputs byte for byte across builds within
each mode. The release runner includes two more uninstall checks.
These are wall-clock seconds including database setup and cleanup.
Round zero is excluded.

| Mode | Pairs | Baseline | Final | Raw failures per build |
|---|---:|---:|---:|---:|
| [Auto](postgis_auto.csv) | 5 | 7.169 | 7.166 | 3 |
| [Force](postgis_force.csv) | 5 | 7.225 | 7.231 | 9 |
| [Off, separate run](off_alone.csv) | 5 | 8.577 | 8.564 | 0 |

The raw failures are existing differences in expected plans. Replacing
just the `Vec Seq Scan` and `Vec Bitmap Heap Scan` node names with their
native names made all outputs agree with off. The enabled-mode medians
moved by less than 0.1%. Off was slower during the [initial reference](postgis_off.csv)
and the [reverse comparison](off_reverse.csv) alongside other workloads.
That difference disappeared in the separate repeat. The scope excludes
optional extensions, loader/dumper, upgrades and slow tests.


### General queries

The [382-query control](general.csv) had a median final/baseline
time ratio of 1.0094. [Reversing server order](general_reverse.csv)
gave 1.0056. To investigate, I repeated the driver on fresh databases
with only the vexec extension created. With 21 pairs on CPU 6 the
ratios were 1.0000 for [two baseline servers](identical.csv),
1.0111 for [baseline vs final](isolated.csv) and 1.0079
[without the PostGIS pack preloaded](plain.csv). Both installations
used byte-identical vexec core libraries.

I then [swapped just vexec_postgis.so](crossover.csv) between
two copies of the baseline installation. These used fresh databases,
384 MB of shared buffers and the same other memory and query settings.
Both servers preloaded the pack and vexec. With the servers stopped
before each trial, I installed the libraries as follows and restarted
both servers. Each trial ran the general driver in auto mode with
server x first and server y second for 23 pairs. The CSV gives each
server's median time per query in milliseconds.

| Trial | CPU | x | y | Median final/baseline ratio |
|---|---:|---|---|---:|
| 1 | 6 | Baseline | Final | 1.0041 |
| 2 | 4 | Final | Baseline | 1.0000 |
| 3 | 6 | Final | Baseline | 0.9958 |
| 4 | 4 | Baseline | Final | 1.0016 |

Taking the median of the four ratios per query and then the median
over queries gave 1.0007. No single query was more than 1% slower
in all four trials. For example, `add4_series` took 5.2% longer
in trial 1 and was faster in the other three. The initial small
difference did not consistently follow the library. These controls
cannot rule out smaller changes or regressions on other workloads.
## Reproduction

Build PostgreSQL with ICU 76, libxml, zlib, LZ4 and Zstd, without
readline. Build the extensions with PGXS and `COPT=-Werror`. The
measurements used an AMD Ryzen 9 9955HX3D, GCC 14.2 and GEOS 3.13.1.
The supplied PostGIS checkout was on 3.8.0dev at `9e62247b8` without
a local release tag. I built the archived 3.7.0 release source at
`1fdbb1cbb0e076816be06c401c5a5a2cf2c487f9` against this PostgreSQL.
The [previous report](../2026-12-12-osm-refinement/README.md#regression-checks)
records the archive checksum and configuration.

Use disposable C-locale UTF8 servers with `vexec_postgis,vexec`
preloaded. The regional servers had shared_buffers 512 MB, temp_buffers
256 MB and work_mem 128 MB. Autovacuum, fsync, JIT and parallel query
were disabled. Prepare one database, stop the server and clone it.
Use one installation per build and private sockets ending in s0
(`18210f5`), s1 (`0e93bf7`), sd (`f3ef66b`) and se (`e82b018`).
The tests used a pinned copy of the core at `18210f5` throughout,
excluding concurrent changes in the shared worktree.

The original inputs are external. The [extraction script](extract.sh)
uses osmium 1.17.0 and libosmium 2.21.0. It sorts Berlin, exports
LineStrings including untagged ways and joins node references by way ID.
The first two files below are under the local map directory.

| Source | SHA-256 |
|---|---|
| `berlin/metro/2026-10-31/subways.osm` | `23494586bb001a0b56e1e43fbdd4e2458938c37d0bfff64ab3a3629abf4801ca` |
| `moscow/moscow-261028.osm.pbf` | `7f7ea3b4325577692818735c9f1093f2874a2fea03f149aa59fc18d5c7bcee28` |
| `32767.tsv` | `594cc6f8eb381fbfc08c163619a1088cbf011cb7d70f040c14d14475ed8922de` |
| `h3_poly.tsv.gz` | `3d3b9e5e2becdfc93f251fc92d166dbefcece109915aae66ac592eeeefe8424b` |

Run from this directory. Set `map` to the directory of local extracts,
`inputs` to a fresh directory mounted as `/inputs` on each server and
`resources` to the loader's `loader/src/main/resources` directory.
The server needs COPY and zcat access. Use the same PID namespace as
PostgreSQL for backend affinity. Set PGUSER and PGDATABASE to postgres.

```sh
bash extract.sh "$map" "$inputs"
cp "$map/thailand/thailand-latest_loc_ways/ways/32767.tsv" "$inputs/"
cp "$resources/h3_poly.tsv.gz" "$inputs/"
g=../2026-12-12-osm-spatial
a=/tmp/s0
b=/tmp/s1
d=/tmp/sd
e=/tmp/se
python3 "$g/setup.py" "$resources/database_init.sql" | psql -X -h "$a"
psql -X -h "$a" -f regions.sql
psql -X -h "$a" -f potential.sql
# Clone the stopped fixture and start the comparison servers.
python3 bench.py "$a" "$b" --cpu 7 --pairs 25 --queries graph filter rect bbox
python3 bench.py "$a" "$b" --cpu 7 --pairs 9 --cities moscow --queries graph filter
python3 bench.py "$a" "$b" --cpu 7 --pairs 23 --mode force --queries graph filter rect
python3 bench.py "$b" "$d" --cpu 7 --pairs 23 --queries pairs assignment filter graph
python3 bench.py "$d" "$e" --cpu 7 --pairs 31 --layout arrow --queries graph filter rect
python3 bench.py "$a" "$e" --cpu 7 --pairs 31 --layout arrow --queries graph filter assignment
python3 bench.py "$a" "$e" --cpu 7 --pairs 9 --cities moscow
python3 bench.py "$a" "$e" --cpu 4 --pairs 7 --cities moscow --layout arrow --queries graph filter
python3 bench.py "$a" "$e" --cpu 7 --pairs 27 --queries graph filter rect bbox pairs assignment
python3 bench.py "$a" "$e" --cpu 5 --pairs 35 --queries graph filter rect bbox pairs assignment
python3 bench.py "$e" "$a" --cpu 4 --pairs 31 --queries graph filter assignment
python3 bench.py "$e" "$e" --cpu 7 --pairs 31 --cities berlin --after-min-rows 1000 \
    --queries graph filter rect pairs assignment
python3 "$g/bench.py" "$a" "$e" --cpu 7 --pairs 33 --queries \
    pt mids centres loader pairs fresh_loader delta_loader loader:4 scratch bbox coord
python3 "$g/bench.py" "$e" "$a" --cpu 4 --layout arrow --pairs 25 --queries \
    pt mids centres loader fresh_loader loader:4 scratch bbox coord
python3 "$g/bench.py" "$a" "$e" --cpu 5 --pairs 31 --queries loader fresh_loader pairs delta_loader loader:4
python3 "$g/bench.py" "$e" "$a" --cpu 6 --pairs 53 --queries loader:4 pairs loader:4
driver=../2026-12-12-aggregate-kernels/bench.py
python3 "$driver" "$a" "$e" --cpu 7 --pairs 19 --modes auto
python3 "$driver" "$e" "$a" --cpu 4 --pairs 19 --modes auto
psql -X -h "$e" -f ../2026-12-12-osm-refinement/verify.sql
```

For release tests follow the [PostGIS runner instructions](../2026-12-12-osm-refinement/README.md#reproduction)
with `pg0` and `pge` as separate socket names. Use five measured
pairs in each enabled mode. To repeat the join counters on each server,
run EXPLAIN ANALYZE with timing off in auto mode on the pairs query in
the driver, replacing the city name as appropriate.
