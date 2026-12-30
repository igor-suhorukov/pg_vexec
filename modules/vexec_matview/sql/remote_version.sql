-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
-- Run against a fresh PostgreSQL instance on a Unix socket with local trust.
CREATE EXTENSION IF NOT EXISTS postgres_fdw;
CREATE TABLE mv_remote_data AS SELECT i%5 AS k,i AS x FROM generate_series(1,20000) i;
CREATE TABLE mv_remote_version(generation bigint);
INSERT INTO mv_remote_version VALUES(1);
SELECT current_setting('port') AS port,current_database() AS db,
       split_part(current_setting('unix_socket_directories'),',',1) AS sock \gset
CREATE SERVER mv_loopback FOREIGN DATA WRAPPER postgres_fdw
OPTIONS (host :'sock', port :'port', dbname :'db');
CREATE USER MAPPING FOR CURRENT_USER SERVER mv_loopback;
CREATE FOREIGN TABLE sales_fdw(k int,x int) SERVER mv_loopback
OPTIONS (schema_name 'public',table_name 'mv_remote_data');
CREATE FOREIGN TABLE generation_fdw(generation bigint) SERVER mv_loopback
OPTIONS (schema_name 'public',table_name 'mv_remote_version');
ANALYZE sales_fdw;
\if :{?test_batches}
DO $$
DECLARE p json;
BEGIN
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT sum(x) FROM sales_fdw WHERE k=1' INTO p;
    ASSERT p::text LIKE '%VecForeignScan%' AND p::text LIKE '%"Foreign Adapter": "postgres_fdw"%',p::text;
    ASSERT p::text LIKE '%Remote SQL%WHERE%',p::text;
    ASSERT (SELECT sum(x) FROM sales_fdw WHERE k=1)=39994000;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT x*2 FROM sales_fdw WHERE k=1' INTO p;
    ASSERT p::text LIKE '%VecForeignScan%' AND p::text LIKE '%"Foreign Adapter": "postgres_fdw"%',p::text;
    ASSERT p::text LIKE '%Remote SQL%WHERE%',p::text;
    ASSERT p::text LIKE '%"Actual Rows": 4000%',p::text;
    ASSERT p::text LIKE '%"Foreign Batches": 40,%',p::text;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT k,x,
        row_number() OVER (PARTITION BY k ORDER BY x) FROM sales_fdw WHERE k>0' INTO p;
    ASSERT p::text LIKE '%"Window Input": "batches"%' AND p::text LIKE '%"Foreign Adapter": "postgres_fdw"%',p::text;
    ASSERT p::text LIKE '%Remote SQL%WHERE%ORDER BY%',p::text;
    ASSERT p::text LIKE '%"Actual Rows": 16000%',p::text;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
        SELECT i,(SELECT sum(x) FILTER (WHERE k=i) FROM sales_fdw) FROM generate_series(1,3) i' INTO p;
    ASSERT p::text LIKE '%"Actual Loops": 3%' AND p::text LIKE '%"Foreign Adapter": "postgres_fdw"%',p::text;
    ASSERT (SELECT array_agg((SELECT sum(x) FILTER (WHERE k=i) FROM sales_fdw) ORDER BY i)
            FROM generate_series(1,3) i) = ARRAY[39994000,39998000,40002000]::bigint[];
    PERFORM set_config('vexec.enable_fdw_adapters','off',true);
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT x FROM sales_fdw WHERE k=1' INTO p;
    ASSERT p::text LIKE '%FDW slots%',p::text;
END $$;
\endif
CREATE MATERIALIZED VIEW fdw_report AS SELECT k,sum(x) FROM sales_fdw GROUP BY k WITH NO DATA;
SELECT vexec_matview.register_external('fdw_report','remote_version',version_relation=>'generation_fdw');
DO $$
DECLARE cmd text;
BEGIN
    SELECT command INTO STRICT cmd FROM vexec_matview.registration_commands() command
    WHERE command LIKE '%fdw_report%';
    PERFORM vexec_matview.unregister('fdw_report');
    EXECUTE cmd;
    ASSERT (SELECT version_relation='generation_fdw'::regclass FROM vexec_matview.external_sources WHERE mv='fdw_report'::regclass);
END $$;
ANALYZE fdw_report;
SET vexec_matview.enabled=on;
PREPARE remote_total AS SELECT sum(x) FROM sales_fdw;
CREATE FUNCTION pg_temp.check_report(expected boolean, amount bigint) RETURNS void LANGUAGE plpgsql AS $$
DECLARE p json; n bigint;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE remote_total' INTO p;
    ASSERT (p::text LIKE '%"Relation Name": "fdw_report"%')=expected, p::text;
    EXECUTE 'EXECUTE remote_total' INTO n;
    ASSERT n=amount;
END $$;
SELECT pg_temp.check_report(true,200010000);
BEGIN;
INSERT INTO mv_remote_data VALUES(4,42);
UPDATE mv_remote_version SET generation=generation+1;
COMMIT;
SELECT pg_temp.check_report(false,200010042);
DO $$
DECLARE oldfile oid := pg_relation_filenode('fdw_report');
BEGIN
    ASSERT vexec_matview.refresh_external_incremental('fdw_report')=1;
    ASSERT pg_relation_filenode('fdw_report')=oldfile;
END $$;
SELECT pg_temp.check_report(true,200010042);
INSERT INTO mv_remote_version VALUES (3);
SELECT pg_temp.check_report(false,200010042);
DEALLOCATE remote_total;
DROP MATERIALIZED VIEW fdw_report;
DROP SERVER mv_loopback CASCADE;
DROP TABLE mv_remote_data,mv_remote_version;
