-- SPDX-License-Identifier: Apache-2.0
-- psql -X -d osmworld -v ways=ways_32767 -v cells=h3_3_bounds_complex -f way_join_bench.sql
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ;
SET LOCAL jit = off;
SET LOCAL max_parallel_workers_per_gather = 0;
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
-- Round zero warms both plans. Alternate their order in the five measured rounds.
SELECT format('SET LOCAL vexec.mode = %L; SELECT %L AS trial;
               EXPLAIN (ANALYZE, BUFFERS, TIMING OFF) SELECT count(*) FROM measured_pairs',
              mode, mode || ' ' || round)
FROM generate_series(0,5) round CROSS JOIN (VALUES (1,'off'),(2,'auto')) m(position,mode)
ORDER BY round, CASE WHEN round % 2 = 0 THEN position ELSE -position END \gexec
ROLLBACK;
