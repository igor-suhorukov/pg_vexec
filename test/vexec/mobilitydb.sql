-- SPDX-License-Identifier: Apache-2.0
-- Run with psql -X -v ON_ERROR_STOP=1 after installing MobilityDB and vexec.
BEGIN;
SET LOCAL jit = off;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL timezone = 'UTC';
SET LOCAL vexec.mode = off;
CREATE TEMP TABLE routes (id int, trip tgeompoint);
ALTER TABLE routes ALTER COLUMN trip SET STORAGE EXTERNAL;
INSERT INTO routes
SELECT id, tgeompointSeq(array_agg(tgeompoint(ST_Point(i, id + sin(i)),
           '2020-01-01'::timestamptz + i * interval '1 second') ORDER BY i))
FROM generate_series(1,16) id CROSS JOIN generate_series(1,128) i
GROUP BY id;
CREATE TEMP TABLE stops AS
SELECT i, ST_Point(1, i + sin(1)) AS geom FROM generate_series(1,16) i;
ANALYZE routes;
ANALYZE stops;
CREATE TEMP VIEW visits AS SELECT id,i FROM routes JOIN stops
  ON ST_Intersects(trajectory(trip),geom);
CREATE TEMP TABLE expected AS TABLE visits;
SET LOCAL vexec.mode = auto;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE visits' INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Trajectory Cache Hits" ? (@ > 0)') OR
     (SELECT count(*) FROM expected) <> 16 OR EXISTS (
       (TABLE expected EXCEPT ALL TABLE visits) UNION ALL
       (TABLE visits EXCEPT ALL TABLE expected)) THEN
    RAISE EXCEPTION 'trajectory cache or result mismatch %',p;
  END IF;
END
$$;
ROLLBACK;
