-- SPDX-License-Identifier: Apache-2.0
-- Run inside a transaction with temporary tables bench_build and bench_probe.
-- Each has a unique bigint id and a finite, valid XY polygonal geom in the
-- same SRID. Pick the smaller input as bench_build. Timings include setup.
\set ON_ERROR_STOP on
\timing on
SET LOCAL jit = off;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL vexec.mode = off;
ANALYZE bench_build;
ANALYZE bench_probe;
CREATE TEMP TABLE join_reference ON COMMIT DROP AS
SELECT b.id AS bid, p.id AS pid FROM bench_build b JOIN bench_probe p ON ST_Intersects(b.geom,p.geom);
CREATE INDEX ON bench_build USING gist(geom);
SET LOCAL vexec.mode = auto;
EXPLAIN (ANALYZE, TIMING OFF) SELECT count(*) FROM bench_build b JOIN bench_probe p ON ST_Intersects(b.geom,p.geom);

-- Give both sides the same finite grid. Include tiles touching an edge.
-- Generate tiles once across the extent so points on a tile boundary can
-- match through either adjacent tile. The small domain fits integer ordinals.
CREATE TEMP TABLE bench_tiles ON COMMIT DROP AS
WITH extent AS (SELECT ST_SetSRID(ST_Extent(geom)::geometry,min(ST_SRID(geom))) AS bounds
  FROM (SELECT geom FROM bench_build UNION ALL SELECT geom FROM bench_probe) u),
grid AS (SELECT t.* FROM extent e CROSS JOIN LATERAL
  ST_SquareGrid(GREATEST(ST_XMax(bounds)-ST_XMin(bounds),ST_YMax(bounds)-ST_YMin(bounds))/32,bounds) t)
SELECT row_number() OVER (ORDER BY j,i)::bigint AS tile,geom FROM grid;
CREATE INDEX ON bench_tiles USING gist(geom);
ANALYZE bench_tiles;
CREATE TEMP TABLE bench_masks ON COMMIT DROP AS
WITH objects AS (SELECT true AS build,id,geom FROM bench_build UNION ALL SELECT false,id,geom FROM bench_probe)
SELECT o.build,o.id,
       range_agg(int8range(t.tile,t.tile,'[]')) AS touched,
       range_agg(int8range(t.tile,t.tile,'[]')) FILTER (WHERE ST_ContainsProperly(o.geom,t.geom)) AS interior
FROM objects o JOIN bench_tiles t ON ST_Intersects(o.geom,t.geom)
GROUP BY o.build,o.id;
CREATE UNIQUE INDEX ON bench_masks(build,id);
ANALYZE bench_masks;
CREATE TEMP VIEW bench_pairs AS
SELECT b.id AS bid,p.id AS pid
FROM bench_probe p JOIN bench_build b ON b.geom && p.geom
JOIN bench_masks bm ON bm.build AND bm.id=b.id
JOIN bench_masks pm ON NOT pm.build AND pm.id=p.id
WHERE bm.touched && pm.touched AND
  CASE WHEN bm.interior && pm.touched OR pm.interior && bm.touched THEN true
       ELSE ST_Intersects(b.geom,p.geom) END;
EXPLAIN (ANALYZE,TIMING OFF) SELECT count(*) FROM bench_pairs;
SELECT NOT EXISTS ((TABLE join_reference EXCEPT ALL TABLE bench_pairs)
  UNION ALL (TABLE bench_pairs EXCEPT ALL TABLE join_reference)) AS equal_pairs \gset
\if :equal_pairs
SELECT count(*) AS matching_pairs FROM bench_pairs;
\else
DO $$ BEGIN RAISE EXCEPTION 'raster interval join changed the result'; END $$;
\endif
