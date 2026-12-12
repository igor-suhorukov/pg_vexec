# Reducing PostGIS rechecks for OSM ways on REL_19_STABLE

The baseline for this follow-up is `4b7f222`. All three changes are in
`vexec_postgis`. With `SpatialBoxJoin`, the analyzed assignment SELECT
fell from **60.697 to 33.558 ms**. PostgreSQL still chose a parallel
nested loop for the loader's original CTAS settings.

## Applying the results to openstreetmap_h3

The first assignment CTAS in `ways_32767_import.sql` runs after COPY
FREEZE. At 128 MB of work_mem, test `SET LOCAL enable_nestloop = off`
just for that statement and restore the previous setting afterwards.
Check for `SpatialBoxJoin` in EXPLAIN. The following are 15-pair medians
in ms with the loader's random_page_cost of 1.1 and up to six workers.
The unseeded rows start with NULL region arrays. Seeding writes two
copies of one matching cell to each row before the measurement.

| CTAS plan | work_mem | Seeded | Baseline | Final |
|---|---:|---|---:|---:|
| Default parallel nested loop | 128 MB | No | 173.969 | 173.464 |
| Default parallel nested loop | 128 MB | Yes | 119.021 | 117.402 |
| Box join | 128 MB | No | 103.200 | 75.725 |
| Box join | 128 MB | Yes | 111.738 | 80.528 |
| Box join | 4 MB | No | 195.221 | 194.035 |
| Box join | 4 MB | Yes | 198.057 | 198.137 |

The code alone saved 26.6% on the unseeded 128 MB box plan. Keep the
normal planner settings at 4 MB on this fixture. The box plan at that
budget showed no reliable CTAS gain. The [earlier 4 MB comparison](../2026-12-12-osm-spatial/README.md#loader-measurements-and-advice)
also favored the nested loop. No planner defaults or external SQL changed.

The original `update_apply.sql` UPDATE retained its native plan and took
257.972 vs 255.755 ms across 11 pairs. In a separate 11-pair comparison
**on the final build**, the [temporary assignment table approach](../2026-12-12-osm-spatial/README.md#delta-update)
with a box join took 100.180 ms for CTAS plus UPDATE versus 264.766 ms
for the single UPDATE. This requires stable source rows and boundaries
across both statements. Under READ COMMITTED, snapshots can differ.
[Plans and timing ranges](load.txt) include all these trials.
The measurements exclude copying the input, seeding, ANALYZE, planning,
network round trips and commit.

## What the experiments changed

I reviewed HeavyDB `c657848d2f69` in `QueryEngine/ExtensionFunctionsGeo.hpp`
at `ST_Intersects_LineString_Polygon`, `ST_Distance_LineString_Polygon`
and `distance_ring_linestring`. It checks boxes, tries an initial point
and can stop on a segment hit. SedonaDB `fafee86cb611` uses geometry
statistics to select a preparation strategy and reuses prepared shapes
in `rust/sedona-spatial-join/src/refine/tg.rs` and `geo.rs`. These
suggested measuring the cost of keeping prepared polygons and the
remaining segment checks after the box scan. All timing comparisons
here use pg_vexec on PostgreSQL. PostGIS remains the reference for
results and unresolved predicates.

The analyzed fixture had 29,459 box candidates and 25,713 matches at
every revision. [candidates.sql](candidates.sql) measures the potential
using native PostGIS. [plans.sql](../2026-12-12-osm-spatial/plans.sql)
shows actual decisions, including the cost of waiting for repeat visits.

| Socket | Revision | Change | Prepared bytes | Prepared decisions | Exact checks |
|---|---|---|---:|---:|---:|
| s0 | `4b7f222` | Starting build | 995,000 | 21,584 | 7,875 |
| sd | `a3a4337` | Size ring and range arrays | 589,000 | 21,584 | 7,875 |
| sf | `a70aa6c` | Check vertices of closed and open ways | 589,000 | 25,057 | 4,402 |
| sh | `d14adb5` | Test segment separation | 589,000 | 28,088 | 1,371 |

1. A split interval tree needs at most one slot per four vertices.
   Allocating that bound alone used 845,000 bytes. Using the exact ring
   count for a single polygon brought it to 589,000. With 2,048 buffered
   polygons of 65 vertices and 16 probes each, 16 MB let the executor
   prepare 2,048 rows instead of 1,518. Point join time fell from 14.007
   to 9.420 ms and line join time from 17.878 to 9.272 ms in
   [21 pairs](memory.csv). The analyzed OSM SELECT was flat. The
   [first run](sizes.csv) had two slower medians without statistics
   and at 4 MB. Their direction changed in the [reverse run](sizesr.csv).
2. Closed ways accounted for 3,167 hits. Of 2,512 matches with both
   endpoints outside or on the boundary, 2,430 had an interior vertex.
   Trying the first and last distinct vertices and up to three more
   actual vertices cut analyzed assignment from 60.611 to 44.326 ms
   in [25 pairs](vertices.csv). The pack still checks every coordinate
   for finiteness. Collapsed lines stay on the native path.
3. Among 3,746 misses, checking segment endpoints against X and Y bounds
   could explain 516. Adding X+Y and X−Y raised the potential to 3,437.
   The executor proved 3,031 additional misses. Each consecutive segment
   needs both vertices strictly beyond a common bound. Opposite sides
   of a polygon cannot prove separation. The remaining 1,371 pairs
   still call PostGIS. Analyzed assignment fell from 43.871 to 33.322 ms
   in [25 pairs](segments.csv).

An early vertex prototype on the original allocation slowed the two
short point and line controls by 11–14%, also visible in reverse order.
A later prototype that grew the general polygon state slowed the point
control by 5.8%. Neither version shipped. The final code keeps the extra
bounds in the line-specific state.

## Combined measurements

The SELECT runs used the PostgreSQL layout, two warmups and 29 measured
pairs on CPU 4. Each pair alternated server order. Both sessions disabled
parallel queries and JIT. Times are median server execution ms from
EXPLAIN ANALYZE with node timing off.

| Query | Baseline | Final | Time saved |
|---|---:|---:|---:|
| Analyzed way and cell pairs | 54.599 | 27.633 | 49.39% |
| Analyzed assignment with ordered arrays | 60.697 | 33.558 | 44.71% |
| Assignment before ANALYZE | 62.554 | 47.409 | 24.21% |
| Assignment SELECT filtered by h3_3 = 32767 | 102.268 | 74.046 | 27.60% |
| Analyzed assignment at 4 MB | 73.789 | 56.405 | 23.56% |

[PostgreSQL layout](final.csv) and [Arrow in reverse server order](arrow.csv)
include short controls and plan nodes. The point control was 0.75% slower
in the first comparison and faster in reverse. The Arrow assignment took
34.594 ms versus 63.060 ms on the starting build. All spatial SELECT,
CTAS and UPDATE drivers checked results against native execution including
duplicates and array order. [verify.sql](verify.sql) added 49,152 lines
across 96 translated shapes. Both layouts returned the same 48,648 matches
as native execution, including at large positive and negative coordinates.

## Regression checks

The four builds used byte-identical `vexec.so` and `postgis-3.so`.
Only the pg_vexec PostGIS pack changed. The [382 general controls](generic.csv)
compared results and plan nodes on 150,000 rows with 15 pairs per query.
The median final/baseline ratio was 1.006 on CPU 5 and 1.000 in the
[31-pair reverse run](reverse.csv) on CPU 7. Among cases with a baseline
of at least 0.1 ms, none slowed by more than 2% in both orders. Very short
queries can vary by a large percentage with a one-microsecond shift.
The [final memory check](memfinal.csv) repeated the buffered polygon
workload. At 12 MB the line join fell from 27.095 to 9.456 ms.

The supplied PostGIS working tree was at `9e62247b8` (3.8.0dev), with no
3.7.0 tag locally. I built the archived 3.7.0 release at
`1fdbb1cbb0e076816be06c401c5a5a2cf2c487f9` against the test PostgreSQL.
The source archive from the local `postgis370-20261208` benchmark had
SHA-256 `c22525edf5d3c838469430f7b74afcbca94c881472915692f127e8491365facd`.
Both SQL and the shared library were version 3.7.0, with GEOS 3.13.1
and PROJ 9.6.0.

[postgis.py](postgis.py) ran 137 configured core SQL files and two
uninstall checks. It captured the test runner's processed output before
cleanup and compared it byte for byte across builds within each mode.
Wall time includes database and extension setup, SQL clients, output
capture, expected-output comparisons and uninstall. Round zero warmed
both servers and is excluded from the medians below.

| PostGIS suite run | Pairs | Baseline seconds | Final seconds | Raw failures on each build |
|---|---:|---:|---:|---:|
| [Auto alongside other tests](relauto.csv) | 5 | 7.760 | 7.839 | 3 |
| [Auto in isolation, reversed](clean.csv) | 7 | 7.723 | 7.595 | 3 |
| [Force](relforce.csv) | 3 | 8.086 | 8.072 | 9 |
| [Off reference](reloff.csv) | 1 | 8.382 | 8.400 | 0 |

The first auto run rose 1.0%, the isolated repeat fell 1.7%, and force
was within 0.2%. There was no repeatable suite slowdown. No SQL output
changed between builds. The release runner expects native plans. Its
three auto differences were `regress_brin_index`, `regress_brin_index_3d`
and `regress_index`. In both auto and force, replacing only `Vec Seq Scan`
and `Vec Bitmap Heap Scan` with their native node names made all 137
outputs match off. These runs exclude the loader/dumper, slow tests,
upgrades and optional extensions. They cannot establish performance on
every geometry distribution or deployment.

The pack passed all 14 installcheck tests. Core passed 50 installcheck
tests and 12 metamorphic cases (seed 1949). PostgreSQL passed the
243-test parallel schedule separately in installed, off and explain modes.

## Reproduction

Follow the [fixture and build instructions](../2026-12-12-osm-spatial/README.md#reproduction)
for the 12,710 Thailand ways and 41,380 H3 cells in `openstreetmap_h3`
at `cc006aaff5be`. The input hashes matched that report. The host was an
AMD Ryzen 9 9955HX3D with GCC 14.2. Build PostgreSQL 19.0 from
`origin/REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`
with ICU 76, libxml, zlib, LZ4 and Zstd, without readline. Build the
pack with PGXS and `COPT=-Werror` for each revision. Preload
`vexec_postgis,vexec` and clone the stopped fixture into separate
disposable servers. Use C locale, UTF8, 384 MB shared_buffers, 256 MB
temp_buffers, 128 MB work_mem, fsync off, autovacuum off and JIT off.

Run from this directory in the server PID namespace with `psql` on PATH,
`PGDATABASE=postgres`, `PGUSER=postgres`, and `resources` pointing at
`loader/src/main/resources`. The example socket directories follow the
table above. In reverse CSV files the final revision is the first
server, so the percentage column uses it as the denominator.

```sh
g=../2026-12-12-osm-spatial
a=/tmp/s0
d=/tmp/sd
f=/tmp/sf
b=/tmp/sh
psql -X -h "$b" -f candidates.sql
psql -X -h "$b" -f verify.sql
python3 memory.py "$a" "$d" --cpu 4
python3 memory.py "$a" "$b" --cpu 4
python3 "$g/bench.py" "$a" "$d" --cpu 4 --pairs 21 --queries \
  loader fresh_loader loader:4 pt mids centres scratch bbox coord
python3 "$g/bench.py" "$d" "$a" --cpu 7 --pairs 27 --queries \
  fresh_loader loader:4 pairs loader delta_loader
q="pairs loader fresh_loader delta_loader loader:4 pt mids centres scratch bbox coord"
python3 "$g/bench.py" "$d" "$f" --cpu 4 --pairs 25 --queries $q
python3 "$g/bench.py" "$f" "$b" --cpu 4 --pairs 25 --queries $q
python3 "$g/bench.py" "$a" "$b" --cpu 4 --pairs 29 --queries \
  pairs loader fresh fresh_loader delta delta_loader loader:4 pt mids centres scratch bbox coord
python3 "$g/bench.py" "$b" "$a" --cpu 7 --pairs 23 --layout arrow --queries $q
python3 "$g/load.py" "$a" "$b" --pairs 15 --no-nestloop
python3 "$g/load.py" "$a" "$b" --pairs 15
python3 "$g/load.py" "$a" "$b" --pairs 15 --no-nestloop --memory 4
python3 "$g/update.py" "$a" "$b" "$resources/update_apply.sql" --pairs 11
python3 "$g/update.py" "$b" "$b" "$resources/update_apply.sql" --pairs 11 \
  --materialize --no-nestloop
driver=../2026-12-12-aggregate-kernels/bench.py
python3 "$driver" "$a" "$b" --cpu 5 --pairs 15 --modes auto
python3 "$driver" "$b" "$a" --cpu 7 --pairs 31 --modes auto
```

For the PostGIS suite use two additional private clusters with the same
preload, 256 MB shared_buffers, default work_mem, no parallel queries,
checkpoint_timeout of 1 hour and max_wal_size of 4 GB. Use separate
socket directory names, here `pg0` and `pgh`. Pin the postmasters to CPU
9. Set `src` to a built, configured 3.7.0 source tree. The runner needs
the release's Perl test dependencies and permissions to create and drop
its test database. The logs and captured output go into a fresh temporary
directory printed on stderr.

```sh
# Configure the extracted release after autogen.sh and install it on both builds.
./configure --with-pgconfig="$pg_config" --without-raster --without-topology \
  --without-sfcgal --without-gui --without-address-standardizer \
  --without-interrupt-tests --without-protobuf
# From this benchmark directory after make and make install
taskset -c 10 python3 postgis.py "$src" "$pg0" "$pgh" --mode auto --pairs 5
taskset -c 10 python3 postgis.py "$src" "$pg0" "$pgh" --mode force --pairs 3
taskset -c 10 python3 postgis.py "$src" "$pgh" "$pg0" --mode auto --pairs 7
taskset -c 10 python3 postgis.py "$src" "$pg0" "$pgh" --mode off --pairs 1
```
