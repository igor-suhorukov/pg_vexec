-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
-- Optional integration test, isolated database with file_fdw available.
BEGIN;
CREATE EXTENSION IF NOT EXISTS file_fdw;
CREATE SERVER mv_test_file FOREIGN DATA WRAPPER file_fdw;
SELECT current_setting('data_directory')||'/mv-fdw-'||pg_backend_pid() AS fn \gset
COPY (SELECT i%3,i FROM generate_series(1,20000) i) TO :'fn';
CREATE FOREIGN TABLE f_sales(k int,x int) SERVER mv_test_file OPTIONS (filename :'fn');
ANALYZE f_sales;
\if :{?test_batches}
DO $$
DECLARE p json;
BEGIN
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT sum(x) FROM f_sales WHERE k=1' INTO p;
    ASSERT p::text LIKE '%VecForeignScan%' AND p::text LIKE '%"Foreign Adapter": "file_fdw"%',p::text;
    ASSERT p::text LIKE '%"Vector Quals": "1 of 1"%',p::text;
    ASSERT (SELECT sum(x) FROM f_sales WHERE k=1)=66670000;
END $$;
\endif
CREATE MATERIALIZED VIEW f_groups AS SELECT k,sum(x) FROM f_sales GROUP BY k;
SELECT vexec_matview.register_external('f_groups','manual');
ANALYZE f_groups;
SET LOCAL vexec_matview.enabled=on;
PREPARE report AS SELECT sum(x) FROM f_sales;
CREATE FUNCTION pg_temp.uses_view() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p json;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE report' INTO p;
    RETURN p::text LIKE '%"Relation Name": "f_groups"%';
END $$;
DO $$ BEGIN ASSERT pg_temp.uses_view(); END $$;
SELECT vexec_matview.mark_stale('f_groups');
DO $$ BEGIN ASSERT NOT pg_temp.uses_view(); END $$;
SELECT vexec_matview.refresh_external('f_groups');
DO $$ BEGIN ASSERT pg_temp.uses_view(); END $$;
REFRESH MATERIALIZED VIEW f_groups;
DO $$ BEGIN ASSERT NOT pg_temp.uses_view(); END $$;
SELECT vexec_matview.unregister('f_groups');
SELECT vexec_matview.register_external('f_groups','ttl',interval '2 seconds');
DO $$
DECLARE cmd text;
BEGIN
    SELECT command INTO STRICT cmd FROM vexec_matview.registration_commands() command
    WHERE command LIKE '%f_groups%';
    PERFORM vexec_matview.unregister('f_groups');
    EXECUTE cmd;
    ASSERT (SELECT max_age_us=2000000 FROM vexec_matview.external_sources WHERE mv='f_groups'::regclass);
END $$;
ANALYZE f_groups;
DISCARD PLANS;
DO $$ BEGIN ASSERT pg_temp.uses_view(); END $$;
SELECT pg_sleep(2.1);
DO $$ BEGIN ASSERT NOT pg_temp.uses_view(); END $$;
DROP MATERIALIZED VIEW f_groups;
DO $$ BEGIN ASSERT NOT EXISTS (TABLE vexec_matview.external_sources); END $$;
DEALLOCATE report;
ROLLBACK;
