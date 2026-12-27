-- SPDX-License-Identifier: Apache-2.0
-- Run with psql on an isolated PostgreSQL 19 server with vexec preloaded
-- and the vexec_test module installed. No external server is required.
\set ON_ERROR_STOP on
\if :{?repetitions}
\else
\set repetitions 3
\endif
BEGIN;
SET LOCAL jit=off;
SET LOCAL max_parallel_workers_per_gather=0;
CREATE FUNCTION bench_native_handler() RETURNS fdw_handler
AS '$libdir/vexec_test','vexec_test_native_handler' LANGUAGE C STRICT;
CREATE FUNCTION bench_columns_handler() RETURNS fdw_handler
AS '$libdir/vexec_test','vexec_test_fdw_handler' LANGUAGE C STRICT;
CREATE FOREIGN DATA WRAPPER bench_native HANDLER bench_native_handler;
CREATE FOREIGN DATA WRAPPER bench_columns HANDLER bench_columns_handler;
CREATE SERVER bench_v2 FOREIGN DATA WRAPPER bench_native;
CREATE SERVER bench_v1 FOREIGN DATA WRAPPER bench_columns;
CREATE FOREIGN TABLE native_input(k int,x int,label text) SERVER bench_v2;
CREATE FOREIGN TABLE column_input(k int,x int,label text) SERVER bench_v1;
-- Stable output lets EXCEPT ALL check a projection declared VOLATILE.
CREATE FUNCTION pg_temp.ordered_identity(x int) RETURNS int
LANGUAGE plpgsql VOLATILE AS $$ BEGIN RETURN x; END $$;
CREATE TEMP TABLE measurements(workload text, mode text, trial int, ms numeric,
                               vector boolean, batches bigint, rows_read bigint,
                               fetch_calls bigint, ordered_batches bigint, native_windows int);

CREATE FUNCTION pg_temp.measure(name text, q text, repetitions int) RETURNS void
LANGUAGE plpgsql AS $$
DECLARE setting text; p jsonb; scan jsonb; same boolean;
BEGIN
    PERFORM set_config('vexec.mode','off',true);
    EXECUTE 'CREATE TEMP TABLE baseline AS '||q;
    FOREACH setting IN ARRAY ARRAY['off','auto','force'] LOOP
        PERFORM set_config('vexec.mode',setting,true);
        EXECUTE 'CREATE TEMP TABLE candidate AS '||q;
        SELECT NOT EXISTS ((TABLE baseline EXCEPT ALL TABLE candidate)
                           UNION ALL (TABLE candidate EXCEPT ALL TABLE baseline)) INTO same;
        IF NOT same THEN
            RAISE EXCEPTION 'different results for % in %',name,setting;
        END IF;
        DROP TABLE candidate;
        FOR i IN 1..repetitions LOOP
            EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, COSTS OFF, FORMAT JSON) '||q INTO p;
            scan := jsonb_path_query_first(p,'$.** ? (@."Custom Plan Provider" == "VecForeignScan")');
            IF setting='force' AND scan IS NULL THEN
                RAISE EXCEPTION 'missing vector plan for %',name;
            END IF;
            INSERT INTO measurements VALUES(name,setting,i,(p->0->>'Execution Time')::numeric,
                scan IS NOT NULL,(scan->>'Foreign Batches')::bigint,(scan->>'Foreign Rows Read')::bigint,
                (scan->>'Foreign Fetch Calls')::bigint,(scan->>'Ordered Multirow Batches')::bigint,
                jsonb_path_query_first(p,'$.**."Native Window Functions"')::int);
        END LOOP;
    END LOOP;
    DROP TABLE baseline;
END $$;
SELECT pg_temp.measure(label,sql,:repetitions) FROM (VALUES
 ('v1 filter','SELECT x*2+1 AS y FROM column_input WHERE k<5'),
 ('v2 filter','SELECT x*2+1 AS y FROM native_input WHERE k<5'),
 ('v1 decline','SELECT label FROM column_input'),
 ('v2 limit','SELECT x FROM native_input WHERE k=3 LIMIT 25 OFFSET 5'),
 ('mixed targets','SELECT x*2 AS y,ARRAY[label,x::text] AS z FROM native_input'),
 ('hash join','SELECT a.x,b.k FROM native_input a JOIN column_input b USING(x) WHERE a.k<2'),
 ('top n','SELECT x FROM native_input ORDER BY x DESC NULLS LAST LIMIT 27'),
 ('navigation','SELECT x,lag(label) OVER (PARTITION BY k ORDER BY x) FROM native_input WHERE x IS NOT NULL'),
 ('ordered projection','SELECT x*2 AS value,pg_temp.ordered_identity(k) AS k FROM native_input WHERE k<6'),
 ('filtered frame','SELECT x,sum(x*2) FILTER (WHERE k>2) OVER w AS total,
      count(*) FILTER (WHERE k<6) OVER w AS n FROM native_input WHERE x IS NOT NULL
      WINDOW w AS (ORDER BY x ROWS BETWEEN 5 PRECEDING AND CURRENT ROW)'),
 ('mixed window','SELECT x,lag(label) OVER w AS prev,rank() OVER w AS r,sum(x) OVER w AS s
      FROM native_input WHERE x IS NOT NULL WINDOW w AS (PARTITION BY k ORDER BY x)'),
 ('residual window','SELECT x,lead(x) OVER w AS nxt,array_agg(k) OVER w AS keys
      FROM native_input WHERE x IS NOT NULL WINDOW w AS (ORDER BY x ROWS 2 PRECEDING)'),
 ('partition top n','SELECT * FROM (SELECT x,row_number() OVER (PARTITION BY k ORDER BY x) AS rn
      FROM native_input WHERE x IS NOT NULL) r WHERE rn<=5'),
 ('numeric prefix','SELECT x,avg(x::numeric) OVER w AS mean,var_pop(x) OVER w AS v
      FROM native_input WHERE x IS NOT NULL WINDOW w AS (PARTITION BY k ORDER BY x)'),
 ('groups','SELECT k,sum(x) OVER (ORDER BY k GROUPS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM native_input')
) AS inputs(label,sql);
SELECT workload,mode,vector,round(percentile_cont(0.5) WITHIN GROUP (ORDER BY ms)::numeric,3) AS median_ms,
       max(batches) AS batches,max(rows_read) AS input_rows,max(fetch_calls) AS fetch_calls,
       max(ordered_batches) AS ordered_batches,max(native_windows) AS native_windows
FROM measurements GROUP BY workload,mode,vector ORDER BY workload,mode;
ROLLBACK;
