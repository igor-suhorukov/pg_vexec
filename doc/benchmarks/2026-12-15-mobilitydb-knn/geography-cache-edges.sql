\set ON_ERROR_STOP on
BEGIN;
SET jit = off;
SET max_parallel_workers_per_gather = 0;
SET work_mem = '64kB';
SET TIME ZONE 'UTC';

CREATE TEMP TABLE distance_trips (id int, trip tgeogpoint);
INSERT INTO distance_trips
SELECT i, CASE WHEN i % 2 = 0 THEN
    'SRID=4326;[Point Z(1 1 5)@2020-01-01, Point Z(2 2 6)@2020-01-02]'::tgeogpoint
    ELSE 'SRID=4326;[Point(2 2)@2020-01-01, Point(3 3)@2020-01-02]'::tgeogpoint END
FROM generate_series(1, 20) i;
INSERT INTO distance_trips VALUES (21, NULL);

CREATE TEMP TABLE distance_probes (id int, g geography);
INSERT INTO distance_probes VALUES
    (1, 'SRID=4326;Point Z(1 1 2)'), (2, 'SRID=4326;Point Z(2 2 2)'),
    (3, 'SRID=4326;Point Z(3 3 3)'), (4, 'SRID=4326;Point(1 1)'),
    (5, 'SRID=4326;Point(2 2)'), (6, 'SRID=4326;Point(3 3)'),
    (7, 'SRID=4326;Point EMPTY'), (8, NULL),
    (9, 'SRID=4326;Point Z(2 2 4)'), (10, 'SRID=4326;Point(2 2)');
ANALYZE distance_trips;
ANALYZE distance_probes;

CREATE TEMP VIEW distance_answers AS
SELECT q.id AS probe, n.id AS trip, n.d
FROM distance_probes q CROSS JOIN LATERAL (
    SELECT t.id, t.trip |=| q.g AS d
    FROM distance_trips t ORDER BY d, t.id LIMIT 4
) n;
CREATE TEMP VIEW distance_arrays AS
SELECT q.id, ARRAY(SELECT q.g |=| t.trip FROM distance_trips t ORDER BY 1, t.id LIMIT 4) AS d
FROM distance_probes q;

SET vexec.mode = off;
CREATE TEMP TABLE distance_reference AS TABLE distance_answers;
CREATE TEMP TABLE distance_arrays_reference AS TABLE distance_arrays;
SET vexec.mode = auto;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) TABLE distance_arrays;
CREATE TEMP TABLE distance_auto AS TABLE distance_answers;
CREATE TEMP TABLE distance_arrays_auto AS TABLE distance_arrays;
SET vexec.mode = force;
CREATE TEMP TABLE distance_force AS TABLE distance_answers;
CREATE TEMP TABLE distance_arrays_force AS TABLE distance_arrays;

CREATE ROLE distance_without_projection;
REVOKE EXECUTE ON FUNCTION public.trajectory(tgeogpoint, boolean) FROM PUBLIC;
GRANT SELECT ON distance_trips, distance_probes, distance_answers TO distance_without_projection;
SET ROLE distance_without_projection;
CREATE TEMP TABLE distance_restricted AS TABLE distance_answers;
RESET ROLE;

DO $$
BEGIN
    IF (SELECT count(*) FROM distance_reference) <> 40 OR EXISTS (
        (SELECT * FROM distance_reference EXCEPT ALL SELECT * FROM distance_auto)
        UNION ALL (SELECT * FROM distance_auto EXCEPT ALL SELECT * FROM distance_reference)
        UNION ALL (SELECT * FROM distance_reference EXCEPT ALL SELECT * FROM distance_force)
        UNION ALL (SELECT * FROM distance_force EXCEPT ALL SELECT * FROM distance_reference)
        UNION ALL (SELECT * FROM distance_reference EXCEPT ALL SELECT * FROM distance_restricted)
        UNION ALL (SELECT * FROM distance_restricted EXCEPT ALL SELECT * FROM distance_reference)
    ) OR EXISTS (
        (SELECT * FROM distance_arrays_reference EXCEPT ALL SELECT * FROM distance_arrays_auto)
        UNION ALL (SELECT * FROM distance_arrays_auto EXCEPT ALL SELECT * FROM distance_arrays_reference)
        UNION ALL (SELECT * FROM distance_arrays_reference EXCEPT ALL SELECT * FROM distance_arrays_force)
        UNION ALL (SELECT * FROM distance_arrays_force EXCEPT ALL SELECT * FROM distance_arrays_reference)
    ) THEN
        RAISE EXCEPTION 'cached geography distances changed the answers';
    END IF;
END
$$;

GRANT EXECUTE ON FUNCTION public.trajectory(tgeogpoint, boolean) TO PUBLIC;
INSERT INTO distance_probes VALUES (11, 'SRID=4269;Point(2 2)');
DO $$
DECLARE
    mode text;
    error_message text;
    error_code text;
    native_message text;
    native_code text;
BEGIN
    FOREACH mode IN ARRAY ARRAY['off', 'auto', 'force'] LOOP
        PERFORM set_config('vexec.mode', mode, true);
        error_message := NULL;
        BEGIN
            EXECUTE 'SELECT sum(d) FROM distance_answers';
        EXCEPTION WHEN OTHERS THEN
            GET STACKED DIAGNOSTICS error_message = MESSAGE_TEXT, error_code = RETURNED_SQLSTATE;
        END;
        IF mode = 'off' THEN
            native_message := error_message;
            native_code := error_code;
        END IF;
        IF error_message IS NULL OR (error_code, error_message) IS DISTINCT FROM (native_code, native_message) THEN
            RAISE EXCEPTION 'distance error differs in mode %', mode;
        END IF;
    END LOOP;
END
$$;
ROLLBACK;
