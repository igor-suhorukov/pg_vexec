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

-- Verify both grouping strategies, NULL propagation and independence of
-- concurrent aggregates. The two distance consumers must not share a bound.
SET LOCAL vexec.mode = off;
INSERT INTO routes VALUES (17, NULL);
CREATE TEMP VIEW min_routes AS
SELECT a.id, min(ST_Distance(trajectory(a.trip),trajectory(b.trip))) AS d,
       max(ST_Distance(trajectory(a.trip),trajectory(b.trip))) AS far,
       min(ST_Distance(trajectory(a.trip),trajectory(b.trip)))
         FILTER (WHERE a.id <> b.id) AS other
FROM routes a CROSS JOIN routes b GROUP BY a.id;
CREATE TEMP TABLE expected_min AS TABLE min_routes;
SET LOCAL vexec.mode = auto;
DO $$
DECLARE p jsonb;
BEGIN
  FOR i IN 1..2 LOOP
    PERFORM set_config('enable_hashagg', CASE i WHEN 1 THEN 'on' ELSE 'off' END, true);
    EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE min_routes' INTO p;
    IF NOT jsonb_path_exists(p, '$.**."Route Distances Pruned" ? (@ > 0)') OR
       NOT jsonb_path_exists(p, '$.**."Route Tree Reuses" ? (@ > 0)') OR
       NOT jsonb_path_exists(p, '$.**."Route Leaf Tests" ? (@ > 0)') OR EXISTS (
         (TABLE expected_min EXCEPT ALL TABLE min_routes) UNION ALL
         (TABLE min_routes EXCEPT ALL TABLE expected_min)) THEN
      RAISE EXCEPTION 'route minimum mismatch %',p;
    END IF;
  END LOOP;
END
$$;
-- Repeat positive distances with overlapping and disjoint parent boxes.
-- Change direction and move the first candidate by one float8 step at x=129.
SET LOCAL vexec.mode = off;
CREATE TEMP TABLE route_pairs (kind int, id int, trip tgeompoint);
ALTER TABLE route_pairs ALTER COLUMN trip SET STORAGE EXTERNAL;
INSERT INTO route_pairs
SELECT kind,id,tgeompointSeq(array_agg(tgeompoint(
  ST_Point(i + CASE WHEN kind=1 AND id>0 THEN
                CASE id WHEN 1 THEN 129.00000000000003::float8 ELSE 129 END ELSE 0 END,
           (i%2)*0.03125 + CASE WHEN kind=2 THEN i + CASE WHEN id>0 THEN 5 ELSE 0 END
                               ELSE 0 END),
  '2020-01-01'::timestamptz + t*interval '1 second') ORDER BY t))
FROM generate_series(1,2) kind, generate_series(0,4) id, generate_series(0,127) t,
     LATERAL (SELECT CASE id WHEN 3 THEN 127-t ELSE t END AS i) pos
GROUP BY kind,id ORDER BY kind,id;
ANALYZE route_pairs;
CREATE TEMP VIEW route_results AS
SELECT a.kind, min(ST_Distance(trajectory(a.trip),trajectory(b.trip))) AS d
FROM route_pairs a JOIN route_pairs b ON a.kind=b.kind
WHERE a.id=0 AND b.id>0 GROUP BY a.kind;
CREATE TEMP TABLE reference_routes AS TABLE route_results;
SET LOCAL vexec.mode = auto;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE route_results' INTO p;
  IF (EXISTS (SELECT FROM pg_extension WHERE extname='postgis' AND extversion='3.7.0')
      AND NOT jsonb_path_exists(p, '$.**."Route Ties Excluded" ? (@ > 0)')) OR EXISTS (
        (TABLE reference_routes EXCEPT ALL TABLE route_results) UNION ALL
        (TABLE route_results EXCEPT ALL TABLE reference_routes)) THEN
    RAISE EXCEPTION 'route tie mismatch %',p;
  END IF;
END
$$;

-- With no prior group minimum, only a proper interior crossing may
-- short-circuit. An endpoint touch and a near miss must go through PostGIS.
SET LOCAL vexec.mode = off;
INSERT INTO route_pairs
SELECT kind,id,tgeompointSeq(array_agg(tgeompoint(
  ST_Point(i, (i%2)*0.03125 + CASE WHEN id=0 THEN 0
    WHEN kind=3 THEN 63.75-i WHEN kind=4 THEN 127-i
    ELSE abs(i-64)+1e-12 END),
  '2020-01-01'::timestamptz + i*interval '1 second') ORDER BY i))
FROM generate_series(3,5) kind, generate_series(0,1) id, generate_series(0,127) i
GROUP BY kind,id;
-- The last long diagonal edge has a loose box. The second candidate
-- approaches the box more closely, but stays farther from the line.
INSERT INTO route_pairs
SELECT 6,id,tgeompointSeq(array_agg(tgeompoint(
  ST_Point(CASE id WHEN 0 THEN CASE WHEN i=127 THEN 1000 ELSE i END
                   WHEN 1 THEN 1000+i ELSE 180+i END,
           CASE id WHEN 0 THEN CASE WHEN i=127 THEN 70 ELSE (i%2)*0.03125 END
                   WHEN 1 THEN 115+(i%2)*0.03125 ELSE 100+(i%2)*0.03125 END),
  '2020-01-01'::timestamptz + i*interval '1 second') ORDER BY i))
FROM generate_series(0,2) id, generate_series(0,127) i GROUP BY id ORDER BY id;
CREATE TEMP TABLE crossing_reference AS TABLE route_results;
SET LOCAL vexec.mode = auto;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE route_results' INTO p;
  IF (EXISTS (SELECT FROM pg_extension WHERE extname='postgis' AND extversion='3.7.0')
      AND NOT jsonb_path_exists(p, '$.**."Route Crossings" ? (@ == 1)')) OR EXISTS (
        (TABLE crossing_reference EXCEPT ALL TABLE route_results) UNION ALL
        (TABLE route_results EXCEPT ALL TABLE crossing_reference)) THEN
    RAISE EXCEPTION 'route crossing mismatch %',p;
  END IF;
END
$$;
-- A geometric crossing must never mask a mixed-SRID error.
UPDATE route_pairs SET trip = setSRID(trip,3857) WHERE kind=3 AND id=1;
DO $$
BEGIN
  PERFORM * FROM route_results WHERE kind=3;
  RAISE EXCEPTION 'expected a mixed-SRID error';
EXCEPTION WHEN OTHERS THEN
  IF SQLERRM NOT ILIKE '%mixed SRID%' THEN RAISE; END IF;
END
$$;

-- Both arguments can be external, inline or NULL. The instant is outside
-- every sequence. Test the native three-valued predicates in a join filter.
SET LOCAL vexec.mode = off;
INSERT INTO routes VALUES (18, tgeompoint 'Point(1 1)@2019-01-01');
CREATE TEMP VIEW close_pairs AS
SELECT a.id AS a, b.id AS b FROM routes a, routes b WHERE
  eDwithin(a.trip,b.trip,2) AND
  tDwithin(a.trip,b.trip,2) IS NOT NULL AND
  eIntersects(a.trip,b.trip) IS FALSE;
CREATE TEMP TABLE expected_pairs AS TABLE close_pairs;
SET LOCAL vexec.mode = auto;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE close_pairs' INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Temporal Operand Reuses" ? (@ > 0)') OR
     NOT EXISTS (TABLE expected_pairs) OR EXISTS (
       (TABLE expected_pairs EXCEPT ALL TABLE close_pairs) UNION ALL
       (TABLE close_pairs EXCEPT ALL TABLE expected_pairs)) THEN
    RAISE EXCEPTION 'temporal pair cache or result mismatch %',p;
  END IF;
END
$$;

-- Evaluate the same movement input under different aggregate FILTERs.
-- The 1.3 speed function rejects instants. Keep it behind FILTER.
SET LOCAL vexec.mode = off;
SET LOCAL enable_hashagg = on;
CREATE TEMP VIEW movement AS
SELECT id % 3 AS grp, sum(length(trip)) AS distance,
  max(length(trip)) FILTER (WHERE id <> 4) AS longest,
  tCount(speed(trip)) FILTER (WHERE id <> 18)::text AS active,
  tMax(speed(trip)) FILTER (WHERE id < 14)::text AS fastest
FROM routes GROUP BY 1;
CREATE TEMP TABLE expected_movement AS TABLE movement;
DO $$
DECLARE p jsonb;
BEGIN
  FOR i IN 1..2 LOOP
    PERFORM set_config('vexec.mode', CASE i WHEN 1 THEN 'auto' ELSE 'force' END, true);
    EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE movement' INTO p;
    IF (i = 1 AND NOT jsonb_path_exists(p, '$.**."Motion Metric Reuses" ? (@ > 0)')) OR
       (i = 2 AND NOT jsonb_path_exists(p, '$.**."Custom Plan Provider" ? (@ == "VecAgg")')) OR
       EXISTS ((TABLE expected_movement EXCEPT ALL TABLE movement) UNION ALL
               (TABLE movement EXCEPT ALL TABLE expected_movement)) THEN
      RAISE EXCEPTION 'motion aggregate mismatch %',p;
    END IF;
  END LOOP;
END
$$;

-- Repeated spans with identical endpoints but different inclusivity.
-- Only the closed upper bound includes the first instant of each route.
SET LOCAL vexec.mode = off;
CREATE TEMP TABLE windows AS
SELECT i, CASE WHEN i % 3 <> 0 THEN
  span('2020-01-01 00:00:00+00'::timestamptz,
       '2020-01-01 00:00:01+00'::timestamptz, true, i % 2 = 0)
  END AS period
FROM generate_series(1,36) i;
ANALYZE windows;
CREATE TEMP VIEW clips AS
SELECT id,i FROM routes,windows WHERE atTime(trip,period) IS NOT NULL;
CREATE TEMP TABLE expected_clips AS TABLE clips;
SET LOCAL vexec.mode = auto;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE clips' INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Temporal Clip Reuses" ? (@ > 0)') OR
     (SELECT count(*) FROM expected_clips) <> 192 OR EXISTS (
       (TABLE expected_clips EXCEPT ALL TABLE clips) UNION ALL
       (TABLE clips EXCEPT ALL TABLE expected_clips)) THEN
    RAISE EXCEPTION 'temporal clip cache or result mismatch %',p;
  END IF;
  CREATE INDEX ON routes USING gist(trip);
  PERFORM set_config('enable_seqscan', 'off', true);
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON)
    SELECT id,i FROM routes,windows WHERE atTime(trip,period) IS NOT NULL' INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Index Cond"') OR
     (SELECT count(*) FROM routes,windows WHERE atTime(trip,period) IS NOT NULL) <> 192 THEN
    RAISE EXCEPTION 'temporal overlap or result mismatch %',p;
  END IF;
END
$$;
ROLLBACK;
