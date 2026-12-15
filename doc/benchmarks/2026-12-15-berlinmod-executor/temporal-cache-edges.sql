\set ON_ERROR_STOP on
BEGIN;
SET TIME ZONE 'UTC';
SET search_path = public;
SET jit = off;
SET max_parallel_workers_per_gather = 0;
SET work_mem = '4MB';

CREATE TEMP TABLE cache_trips (id integer, trip tgeompoint);
ALTER TABLE cache_trips ALTER COLUMN trip SET STORAGE EXTERNAL;
WITH samples AS (
    SELECT string_agg(format('Point(%s %s)@%s', n, n % 2,
                             timestamptz '2020-01-01 00:00:00+00' + n * interval '1 second'),
                      ', ' ORDER BY n) FILTER (WHERE n < 600) AS first_sequence,
           string_agg(format('Point(%s %s)@%s', n, n % 2,
                             timestamptz '2020-01-01 00:00:00+00' + n * interval '1 second'),
                      ', ' ORDER BY n) FILTER (WHERE n >= 900) AS second_sequence
    FROM generate_series(0, 1499) AS g(n)
)
INSERT INTO cache_trips
SELECT id, format('{[%s), [%s]}', first_sequence, second_sequence)::tgeompoint
FROM samples CROSS JOIN generate_series(1, 24) AS g(id);
INSERT INTO cache_trips VALUES (25, 'Point(4 0)@2020-01-01 00:02:00+00'), (26, NULL);

CREATE TEMP TABLE cache_instants (instant timestamptz);
INSERT INTO cache_instants
SELECT timestamptz '2020-01-01 00:00:00+00' + n * interval '1 second'
FROM unnest(ARRAY[-1, 0, 1, 120, 598, 599, 600, 899, 900, 1499, 1500]) AS g(n);
INSERT INTO cache_instants VALUES ('infinity'), ('-infinity'), (NULL);
ANALYZE cache_trips;
ANALYZE cache_instants;

CREATE TEMP VIEW cache_positions AS
SELECT t.id, i.instant, valueAtTimestamp(t.trip, i.instant) AS position
FROM cache_trips t CROSS JOIN cache_instants i
WHERE valueAtTimestamp(t.trip, i.instant) IS NOT NULL;

SET vexec.mode = off;
CREATE TEMP TABLE cache_reference AS TABLE cache_positions;
SET vexec.mode = auto;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) TABLE cache_positions;
CREATE TEMP TABLE cache_auto AS TABLE cache_positions;
SET vexec.mode = force;
CREATE TEMP TABLE cache_force AS TABLE cache_positions;

CREATE ROLE mobility_cache_no_bounds;
REVOKE EXECUTE ON FUNCTION public.startTimestamp(tgeompoint) FROM PUBLIC;
GRANT SELECT ON cache_trips, cache_instants, cache_positions TO mobility_cache_no_bounds;
SET ROLE mobility_cache_no_bounds;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) TABLE cache_positions;
CREATE TEMP TABLE cache_without_acl AS TABLE cache_positions;
RESET ROLE;

GRANT EXECUTE ON FUNCTION public.startTimestamp(tgeompoint) TO mobility_cache_no_bounds;
REVOKE USAGE ON SCHEMA public FROM PUBLIC;
SET ROLE mobility_cache_no_bounds;
CREATE TEMP TABLE cache_through_view AS TABLE cache_positions;
RESET ROLE;

DO $$
BEGIN
    IF (SELECT count(*) FROM cache_reference) <> 145 OR EXISTS (
        (SELECT * FROM cache_reference EXCEPT ALL SELECT * FROM cache_auto)
        UNION ALL (SELECT * FROM cache_auto EXCEPT ALL SELECT * FROM cache_reference)
        UNION ALL (SELECT * FROM cache_reference EXCEPT ALL SELECT * FROM cache_force)
        UNION ALL (SELECT * FROM cache_force EXCEPT ALL SELECT * FROM cache_reference)
        UNION ALL (SELECT * FROM cache_reference EXCEPT ALL SELECT * FROM cache_without_acl)
        UNION ALL (SELECT * FROM cache_without_acl EXCEPT ALL SELECT * FROM cache_reference)
        UNION ALL (SELECT * FROM cache_reference EXCEPT ALL SELECT * FROM cache_through_view)
        UNION ALL (SELECT * FROM cache_through_view EXCEPT ALL SELECT * FROM cache_reference)
    ) THEN
        RAISE EXCEPTION 'cached timestamp lookup answers differ';
    END IF;
END
$$;
ROLLBACK;
