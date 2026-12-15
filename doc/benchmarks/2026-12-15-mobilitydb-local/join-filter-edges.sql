\set ON_ERROR_STOP on
BEGIN;
SET TIME ZONE 'UTC';
SET jit = off;
SET max_parallel_workers_per_gather = 0;

CREATE TEMP TABLE reuse_geoms (id integer, geom geometry);
INSERT INTO reuse_geoms VALUES (1, 'POINT(0 0)'), (2, 'POINT(8 0)'), (3, NULL);
CREATE TEMP TABLE reuse_trips (id integer, trip tgeompoint);
INSERT INTO reuse_trips VALUES
    (1, '[Point(0 0)@2020-01-01, Point(2 0)@2020-01-02]'),
    (2, '[Point(8 0)@2020-01-01, Point(9 0)@2020-01-02]'),
    (3, NULL);
ANALYZE reuse_geoms;
ANALYZE reuse_trips;

CREATE TEMP VIEW reuse_pairs AS
SELECT t.id AS trip, g.id AS geometry
FROM reuse_trips t CROSS JOIN reuse_geoms g
WHERE CASE WHEN g.id > 0 THEN
    tDwithin(t.trip, g.geom, 1.0) IS DISTINCT FROM atValue(tDwithin(t.trip, g.geom, 1.0), false)
    OR tDwithin(t.trip, g.geom, 2.0) IS DISTINCT FROM tDwithin(t.trip, g.geom, 1.0)
    ELSE tDwithin(t.trip, g.geom, -1.0) IS DISTINCT FROM atValue(tDwithin(t.trip, g.geom, -1.0), true)
END;

SET vexec.mode = off;
CREATE TEMP TABLE reuse_expected AS TABLE reuse_pairs;
SET vexec.mode = auto;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) TABLE reuse_pairs;
CREATE TEMP TABLE reuse_auto AS TABLE reuse_pairs;
SET vexec.mode = force;
CREATE TEMP TABLE reuse_force AS TABLE reuse_pairs;
SET vexec.enable_shared_exprs = off;
CREATE TEMP TABLE reuse_disabled AS TABLE reuse_pairs;

DO $$
BEGIN
    IF (SELECT count(*) FROM reuse_expected) <> 2 OR EXISTS (
        (SELECT * FROM reuse_expected EXCEPT ALL SELECT * FROM reuse_auto)
        UNION ALL (SELECT * FROM reuse_auto EXCEPT ALL SELECT * FROM reuse_expected)
        UNION ALL (SELECT * FROM reuse_expected EXCEPT ALL SELECT * FROM reuse_force)
        UNION ALL (SELECT * FROM reuse_force EXCEPT ALL SELECT * FROM reuse_expected)
        UNION ALL (SELECT * FROM reuse_expected EXCEPT ALL SELECT * FROM reuse_disabled)
        UNION ALL (SELECT * FROM reuse_disabled EXCEPT ALL SELECT * FROM reuse_expected)
    ) THEN
        RAISE EXCEPTION 'temporal join predicate reuse changed the answer';
    END IF;
END
$$;
ROLLBACK;
