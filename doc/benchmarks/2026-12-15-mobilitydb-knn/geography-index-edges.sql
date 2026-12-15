\set ON_ERROR_STOP on
BEGIN;
SET jit = off;
SET max_parallel_workers_per_gather = 0;
SET work_mem = '4MB';
SET enable_seqscan = off;
SET enable_bitmapscan = off;

-- Load the upstream MobilityDB 3D geography fixtures before running this test.
CREATE TEMP TABLE indexed_geography_trips AS TABLE tbl_tgeogpoint3d_big;
ANALYZE indexed_geography_trips;

CREATE TEMP VIEW indexed_geography_knn AS
SELECT q.k,
       (SELECT array_agg(p.d ORDER BY p.d)
        FROM (SELECT t.temp |=| q.g AS d
              FROM indexed_geography_trips t
              ORDER BY 1 LIMIT 5) p) AS distances
FROM tbl_geog_point3d q
WHERE q.k <= 30;

DO $$
DECLARE
    method text;
    mode text;
    line text;
    reuse_count bigint;
    uses_index boolean;
    answers jsonb;
    reference jsonb;
BEGIN
    FOREACH method IN ARRAY ARRAY['gist', 'spgist'] LOOP
        EXECUTE format('CREATE INDEX geography_knn_key ON indexed_geography_trips USING %I (temp)', method);
        PERFORM set_config('vexec.mode', 'off', true);
        EXECUTE 'SELECT jsonb_agg(a ORDER BY a.k) FROM indexed_geography_knn a' INTO reference;
        IF jsonb_array_length(reference) IS DISTINCT FROM 30 THEN
            RAISE EXCEPTION 'incomplete reference for %', method;
        END IF;

        FOREACH mode IN ARRAY ARRAY['auto', 'force'] LOOP
            PERFORM set_config('vexec.mode', mode, true);
            EXECUTE 'SELECT jsonb_agg(a ORDER BY a.k) FROM indexed_geography_knn a' INTO answers;
            IF answers IS DISTINCT FROM reference THEN
                RAISE EXCEPTION 'distance answers differ for % in % mode', method, mode;
            END IF;
            reuse_count := 0;
            uses_index := false;
            FOR line IN EXECUTE
                'EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) TABLE indexed_geography_knn'
            LOOP
                uses_index := uses_index OR line LIKE '%Index Scan using geography_knn_key%';
                IF line LIKE '%Geography Trajectory Reuses:%' THEN
                    reuse_count := split_part(line, ':', 2)::bigint;
                END IF;
            END LOOP;
            IF NOT uses_index OR reuse_count = 0 THEN
                RAISE EXCEPTION 'no indexed distance reuses for % in % mode', method, mode;
            END IF;
            RAISE NOTICE '% in % mode reused % trajectories', method, mode, reuse_count;
        END LOOP;

        DROP INDEX geography_knn_key;
    END LOOP;
END
$$;
ROLLBACK;
