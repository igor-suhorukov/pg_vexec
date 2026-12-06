-- SPDX-License-Identifier: Apache-2.0
-- psql -X -d osmworld -v ways=ways_32767 -v cells=h3_3_bounds_complex -f way_join_bench.sql
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ;
-- Use the caller's JIT and parallel settings, including for measured SELECTs.
SELECT current_setting('max_parallel_workers_per_gather') AS parallel_workers,
       current_setting('jit') AS jit, current_setting('work_mem') AS work_mem;
CREATE TEMP VIEW measured_pairs AS
SELECT w.id AS way_id, c.id AS cell_id
FROM :"ways" w JOIN :"cells" c ON ST_Intersects(w.linestring,c.bounds);
SET LOCAL vexec.mode = off;
CREATE TEMP TABLE native_pairs ON COMMIT DROP AS TABLE measured_pairs;
SET LOCAL vexec.mode = auto;
CREATE TEMP TABLE auto_pairs ON COMMIT DROP AS TABLE measured_pairs;
SELECT NOT EXISTS (
  (TABLE native_pairs EXCEPT ALL TABLE auto_pairs)
  UNION ALL
  (TABLE auto_pairs EXCEPT ALL TABLE native_pairs)
) AS agrees \gset
\if :agrees
SELECT count(*) AS matched_pairs FROM auto_pairs;
\else
DO $$ BEGIN RAISE EXCEPTION 'spatial join changed the result'; END $$;
\endif
-- An OSM ways partition also carries the previously assigned cell IDs.
SELECT EXISTS (SELECT FROM pg_attribute WHERE attrelid = format('%I', :'ways')::regclass
               AND attname = 'h3_3_multi_regions' AND attnum > 0 AND NOT attisdropped) AS loader \gset
\if :loader
CREATE TEMP VIEW loader_groups AS
SELECT way_id, array_agg(cell_id ORDER BY cell_id) AS cells
FROM (TABLE measured_pairs
      UNION
      SELECT w.id, unnest(w.h3_3_multi_regions) FROM :"ways" w) AS hits
GROUP BY way_id;
SET LOCAL vexec.mode = off;
CREATE TEMP TABLE native_groups ON COMMIT DROP AS TABLE loader_groups;
SET LOCAL vexec.mode = auto;
CREATE TEMP TABLE auto_groups ON COMMIT DROP AS TABLE loader_groups;
SELECT NOT EXISTS (
  (TABLE native_groups EXCEPT ALL TABLE auto_groups)
  UNION ALL
  (TABLE auto_groups EXCEPT ALL TABLE native_groups)
) AS groups_agree \gset
\if :groups_agree
SELECT count(*) AS ways_with_cells FROM auto_groups;
\else
DO $$ BEGIN RAISE EXCEPTION 'loader changed the grouped, ordered cell arrays'; END $$;
\endif
\endif
-- Round zero warms both plans. Alternate their order in the five measured rounds.
SELECT format('SET LOCAL vexec.mode = %L; SELECT %L AS trial;
               EXPLAIN (ANALYZE, BUFFERS, TIMING OFF) %s',
              mode, workload || ' ' || mode || ' ' || round, statement)
FROM generate_series(0,5) round
CROSS JOIN (VALUES (1,'off'),(2,'auto')) m(position,mode)
CROSS JOIN (VALUES ('pairs','SELECT count(*) FROM measured_pairs'),
                   ('loader','TABLE loader_groups')) q(workload,statement)
WHERE workload = 'pairs' OR :'loader'::boolean
ORDER BY round, workload, CASE WHEN round % 2 = 0 THEN position ELSE -position END \gexec
ROLLBACK;
