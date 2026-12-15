\set ON_ERROR_STOP on
BEGIN;
SET TIME ZONE 'UTC';
SET jit = off;
SET max_parallel_workers_per_gather = 0;

CREATE TEMP TABLE relation_geoms (id integer, geom geometry);
INSERT INTO relation_geoms VALUES (1, 'POINT(0 0)'), (2, 'POINT(8 0)'), (3, NULL);
CREATE TEMP TABLE relation_trips (id integer, trip tgeompoint);
INSERT INTO relation_trips VALUES
    (1, '[Point(0 0)@2020-01-01, Point(2 0)@2020-01-02]'),
    (2, '[Point(8 0)@2020-01-01, Point(9 0)@2020-01-02]'),
    (3, NULL);
ANALYZE relation_geoms;
ANALYZE relation_trips;

CREATE TEMP VIEW relation_pairs AS
SELECT t.id AS trip, g.id AS geometry
FROM relation_trips t CROSS JOIN relation_geoms g
WHERE tIntersects(t.trip, g.geom) IS DISTINCT FROM atValue(tIntersects(t.trip, g.geom), false)
  AND tDisjoint(t.trip, g.geom) IS DISTINCT FROM atValue(tDisjoint(t.trip, g.geom), true);

SET vexec.mode = off;
CREATE TEMP TABLE relation_expected AS TABLE relation_pairs;
SET vexec.mode = auto;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) TABLE relation_pairs;
CREATE TEMP TABLE relation_auto AS TABLE relation_pairs;
SET vexec.mode = force;
CREATE TEMP TABLE relation_force AS TABLE relation_pairs;

DO $$
BEGIN
    IF (SELECT count(*) FROM relation_expected) <> 2 OR EXISTS (
        (SELECT * FROM relation_expected EXCEPT ALL SELECT * FROM relation_auto)
        UNION ALL (SELECT * FROM relation_auto EXCEPT ALL SELECT * FROM relation_expected)
        UNION ALL (SELECT * FROM relation_expected EXCEPT ALL SELECT * FROM relation_force)
        UNION ALL (SELECT * FROM relation_force EXCEPT ALL SELECT * FROM relation_expected)
    ) THEN
        RAISE EXCEPTION 'repeated spatial relationship evaluations changed the answer';
    END IF;
END
$$;
ROLLBACK;
