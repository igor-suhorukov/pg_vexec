\set ON_ERROR_STOP on
BEGIN;
SET TIME ZONE 'UTC';
SET search_path = mobility_bench, public;
SET jit = off;
SET max_parallel_workers_per_gather = 0;
SET vexec.mode = auto;
SELECT current_setting('server_version_num');

CREATE TEMP TABLE edge_trips (id integer, trip tgeompoint);
INSERT INTO edge_trips VALUES
(1, '{[Point(0 0)@2020-01-01 00:00:00+00, Point(1 0)@2020-01-01 00:01:00+00), [Point(2 0)@2020-01-01 00:03:00+00, Point(3 0)@2020-01-01 00:04:00+00]}'::tgeompoint),
(2, 'Point(4 0)@2020-01-01 00:02:00+00'::tgeompoint),
(3, NULL);
CREATE INDEX edge_trip_time_gist ON edge_trips USING gist (trip);
ANALYZE edge_trips;
CREATE TEMP TABLE edge_instants (instant timestamptz);
INSERT INTO edge_instants
SELECT * FROM generate_series('2020-01-01 00:00:00+00'::timestamptz,
                              '2020-01-01 00:04:00+00'::timestamptz, interval '30 seconds');
INSERT INTO edge_instants VALUES ('infinity'), ('-infinity'), (NULL);
ANALYZE edge_instants;

SET vexec.mode = off;
CREATE TEMP TABLE edge_reference AS
SELECT t.id, i.instant, valueAtTimestamp(t.trip, i.instant) AS position
FROM edge_trips t CROSS JOIN edge_instants i
WHERE valueAtTimestamp(t.trip, i.instant) IS NOT NULL;

SET vexec.mode = auto;
CREATE TEMP TABLE edge_candidate AS
SELECT t.id, i.instant, valueAtTimestamp(t.trip, i.instant) AS position
FROM edge_trips t CROSS JOIN edge_instants i
WHERE valueAtTimestamp(t.trip, i.instant) IS NOT NULL;

DO $$
BEGIN
  IF (SELECT count(*) FROM edge_reference) <> 6 OR EXISTS (
      (SELECT * FROM edge_reference EXCEPT ALL SELECT * FROM edge_candidate)
      UNION ALL
      (SELECT * FROM edge_candidate EXCEPT ALL SELECT * FROM edge_reference)) THEN
    RAISE EXCEPTION 'timestamp lookup answers differ';
  END IF;
END
$$;

EXPLAIN (COSTS OFF)
SELECT t.id, i.instant FROM edge_trips t CROSS JOIN edge_instants i
WHERE valueAtTimestamp(t.trip, i.instant) IS NOT NULL;

CREATE ROLE mobility_time_no_span;
REVOKE EXECUTE ON FUNCTION public.span(timestamptz) FROM PUBLIC;
GRANT SELECT ON edge_trips, edge_instants TO mobility_time_no_span;
SET ROLE mobility_time_no_span;
EXPLAIN (COSTS OFF)
SELECT t.id, i.instant FROM edge_trips t CROSS JOIN edge_instants i
WHERE valueAtTimestamp(t.trip, i.instant) IS NOT NULL;
SELECT count(*) FROM edge_trips t CROSS JOIN edge_instants i
WHERE valueAtTimestamp(t.trip, i.instant) IS NOT NULL;
RESET ROLE;
ROLLBACK;
