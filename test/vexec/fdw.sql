-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
BEGIN;
CREATE FUNCTION batch_test_handler() RETURNS fdw_handler
AS '$libdir/vexec_test','vexec_test_fdw_handler' LANGUAGE C STRICT;
CREATE FOREIGN DATA WRAPPER batch_test HANDLER batch_test_handler;
CREATE SERVER batch_server FOREIGN DATA WRAPPER batch_test;
CREATE FOREIGN TABLE batch_data(k int,x int,label text) SERVER batch_server;
SET LOCAL vexec.mode=force;
CREATE FUNCTION pg_temp.check_scan(sql text, expected text)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE p json; actual record; baseline record;
BEGIN
    PERFORM set_config('vexec.mode','off',true);
    EXECUTE sql INTO baseline;
    PERFORM set_config('vexec.mode','force',true);
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,COSTS OFF,FORMAT JSON) '||sql INTO p;
    IF expected IS NOT NULL THEN
        ASSERT p::text LIKE '%VecForeignScan%',p::text;
        ASSERT p::text LIKE '%"Foreign Input": "'||expected||'"%',p::text;
    ELSE
        ASSERT p::text NOT LIKE '%VecForeignScan%',p::text;
    END IF;
    EXECUTE sql INTO actual;
    ASSERT row_to_json(actual)::text = row_to_json(baseline)::text,sql;
END $$;
SELECT pg_temp.check_scan('SELECT count(*) FROM batch_data','FDW columns');
SELECT pg_temp.check_scan('SELECT sum(x),count(label),sum(length(label)) FROM batch_data WHERE k=3','FDW columns');
SELECT pg_temp.check_scan('SELECT count(label) FROM batch_data','FDW slots');
SELECT pg_temp.check_scan('SELECT x FROM batch_data LIMIT 1',NULL);
SELECT pg_temp.check_scan('SELECT sum(x) FROM batch_data WHERE x+1>0',NULL);
-- Rescan the same cursor three times with a changing aggregate FILTER.
DO $$
DECLARE p json; totals bigint[];
BEGIN
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,COSTS OFF,FORMAT JSON)
        SELECT i,(SELECT sum(x) FILTER (WHERE k=i) FROM batch_data)
        FROM generate_series(1,3) i' INTO p;
    ASSERT p::text LIKE '%FDW columns%' AND p::text LIKE '%"Actual Loops": 3%',p::text;
    SELECT array_agg((SELECT sum(x) FILTER (WHERE k=i) FROM batch_data) ORDER BY i)
    FROM generate_series(1,3) i INTO totals;
    ASSERT totals=ARRAY[3897530,3901170,3904810]::bigint[];
END $$;
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE baseline AS
SELECT k,sum(x),count(label),sum(length(label)) AS bytes FROM batch_data WHERE x>200 GROUP BY k;
SET LOCAL vexec.mode=force;
CREATE TEMP TABLE grouped AS
SELECT k,sum(x),count(label),sum(length(label)) AS bytes FROM batch_data WHERE x>200 GROUP BY k;
DO $$ BEGIN
    ASSERT NOT EXISTS ((TABLE baseline EXCEPT ALL TABLE grouped)
                       UNION ALL (TABLE grouped EXCEPT ALL TABLE baseline));
END $$;
PREPARE report(int) AS SELECT sum(x) FROM batch_data WHERE k=$1;
SELECT pg_temp.check_scan('EXECUTE report(3)','FDW columns');
DEALLOCATE report;
ROLLBACK;
