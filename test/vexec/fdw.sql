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
SELECT pg_temp.check_scan('SELECT x FROM batch_data LIMIT 1','FDW columns');
SELECT pg_temp.check_scan('SELECT sum(x) FROM batch_data WHERE x+1>0','FDW columns');
-- Materialize the full output, including duplicate rows and NULLs, without
-- putting a SQL cursor or a parent aggregate above the scan under test.
CREATE FUNCTION pg_temp.compare_scan(sql text, required text[], ordered boolean DEFAULT false,
                                     mode text DEFAULT 'force') RETURNS void LANGUAGE plpgsql AS $$
DECLARE p json; detail text; same boolean;
BEGIN
    PERFORM set_config('vexec.mode','off',true);
    EXECUTE 'CREATE TEMP TABLE expected_rows AS '||sql;
    PERFORM set_config('vexec.mode',mode,true);
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,COSTS OFF,FORMAT JSON) '||sql INTO p;
    IF required IS NULL THEN
        ASSERT p::text NOT LIKE '%VecForeignScan%',p::text;
    ELSE
        ASSERT p::text LIKE '%VecForeignScan%',p::text;
        FOREACH detail IN ARRAY required LOOP
            ASSERT position(detail IN p::text)>0,p::text;
        END LOOP;
    END IF;
    EXECUTE 'CREATE TEMP TABLE actual_rows AS '||sql;
    PERFORM set_config('vexec.mode','off',true);
    IF ordered THEN
        SELECT (SELECT jsonb_agg(to_jsonb(r) ORDER BY ctid) FROM expected_rows r)
           IS NOT DISTINCT FROM (SELECT jsonb_agg(to_jsonb(r) ORDER BY ctid) FROM actual_rows r)
           INTO same;
    ELSE
        SELECT NOT EXISTS ((TABLE expected_rows EXCEPT ALL TABLE actual_rows)
                           UNION ALL (TABLE actual_rows EXCEPT ALL TABLE expected_rows)) INTO same;
    END IF;
    ASSERT same,sql;
    DROP TABLE expected_rows,actual_rows;
    PERFORM set_config('vexec.mode','force',true);
END $$;
SELECT pg_temp.compare_scan('SELECT k,x,x*2+1 AS y,length(label) AS n,x AS again FROM batch_data',
                            ARRAY['FDW columns','"Kernel Steps": 3']);
SELECT pg_temp.compare_scan('SELECT label FROM batch_data',ARRAY['FDW slots','"Batch Reader Declines": 1']);
SELECT pg_temp.compare_scan('SELECT x*2+1 AS y FROM batch_data',ARRAY['FDW columns'],false,'auto');
SELECT pg_temp.compare_scan('SELECT k FROM batch_data LIMIT 17',ARRAY['"Maximum Fetch Rows": 17','"Foreign Rows Read": 17'],true);
SELECT pg_temp.compare_scan('SELECT tableoid AS source_oid FROM batch_data',NULL);
SET LOCAL vexec.enable_scan=off;
SELECT pg_temp.compare_scan('SELECT x*2 FROM batch_data',NULL);
SET LOCAL vexec.enable_scan=on;
-- Columns used only by a local filter must still be read by the FDW.
SELECT pg_temp.compare_scan('SELECT label FROM batch_data WHERE k=2 AND x>100',
                            ARRAY['FDW columns','"Vector Quals": "2 of 2"']);
SELECT pg_temp.compare_scan('SELECT x*2 AS doubled FROM batch_data WHERE k IN (1,4) OR x IS NULL',
                            ARRAY['FDW columns','"Vector Quals": "1 of 1"']);
SELECT pg_temp.compare_scan('SELECT 42 AS v FROM batch_data WHERE k<0',ARRAY['FDW columns']);
SELECT pg_temp.compare_scan('SELECT x FROM batch_data WHERE x+1>0',ARRAY['FDW columns']);
SELECT pg_temp.compare_scan('SELECT x FROM batch_data WHERE k=4 LIMIT 12',ARRAY['"Maximum Fetch Rows": 12'],true);
CREATE EXTENSION IF NOT EXISTS file_fdw;
CREATE SERVER batch_file FOREIGN DATA WRAPPER file_fdw;
SELECT current_setting('data_directory')||'/batch-stream-'||pg_backend_pid() AS fn \gset
SET LOCAL vexec.mode=off;
COPY (SELECT * FROM batch_data) TO :'fn';
CREATE FOREIGN TABLE file_data(k int,x int,label text) SERVER batch_file OPTIONS(filename :'fn');
SET LOCAL vexec.mode=force;
SELECT pg_temp.compare_scan('SELECT length(label) AS n,x FROM file_data WHERE k=8',
                            ARRAY['FDW columns','"Foreign Adapter": "file_fdw"','"Vector Quals": "1 of 1"']);
SET LOCAL vexec.enable_fdw_adapters=off;
SELECT pg_temp.compare_scan('SELECT k,label FROM file_data WHERE k=3',ARRAY['FDW slots'],true);
SET LOCAL vexec.enable_fdw_adapters=on;
SELECT pg_temp.compare_scan('SELECT k,label FROM file_data WHERE k=3',
                            ARRAY['"Foreign Adapter": "file_fdw"','"Foreign Rows Read": 10007'],true);
-- Both sides can use native batches, or mix FDW slots with a local scan.
CREATE FOREIGN TABLE batch_more(k int,x int,label text) SERVER batch_server;
CREATE TEMP TABLE dim AS SELECT i k, 'name-'||i label FROM generate_series(1,8) i;
ANALYZE dim;
SELECT pg_temp.compare_scan('SELECT a.x,a.label,b.k FROM batch_data a JOIN batch_more b ON a.x=b.x WHERE b.k<5 AND a.x>100',
                            ARRAY['VecHashJoin','"Outer Input": "batches"','"Inner Input": "batches"']);
SELECT pg_temp.compare_scan('SELECT a.x,a.k,b.label FROM batch_data a LEFT JOIN dim b USING(k)',ARRAY['VecHashJoin','FDW columns']);
SELECT pg_temp.compare_scan('SELECT a.x,a.label FROM batch_data a WHERE NOT EXISTS (SELECT FROM batch_more b WHERE b.x=a.x AND b.k<2)',ARRAY['VecHashJoin','FDW columns']);
SELECT pg_temp.compare_scan('SELECT f.x,d.label FROM file_data f JOIN dim d USING(k) WHERE f.k<3',
                            ARRAY['VecHashJoin','"Foreign Adapter": "file_fdw"']);
SET LOCAL work_mem='128kB';
SELECT pg_temp.compare_scan('SELECT a.x,b.label FROM batch_data a JOIN file_data b ON a.x=b.x',
                            ARRAY['VecHashJoin','FDW columns','"Foreign Adapter": "file_fdw"']);
RESET work_mem;
-- ORDER BY must preserve key direction, null ordering and top-N offsets.
SELECT pg_temp.compare_scan('SELECT k,x,label FROM batch_data WHERE k<8 ORDER BY k DESC,x NULLS FIRST',
                            ARRAY['VecSort','"Input": "batches"','FDW columns'],true);
SELECT pg_temp.compare_scan('SELECT label,x FROM batch_data ORDER BY x DESC NULLS LAST LIMIT 25 OFFSET 7',
                            ARRAY['VecSort','"Bound": 32','FDW columns'],true);
SELECT pg_temp.compare_scan('SELECT x,k FROM batch_data WHERE k>2 ORDER BY x*2 DESC NULLS LAST,k',
                            ARRAY['VecSort','"Input": "batches"','"Kernel Steps": 2'],true);
SET LOCAL work_mem='128kB';
SELECT pg_temp.compare_scan('SELECT x,k,label FROM file_data ORDER BY x ASC NULLS LAST,k DESC',
                            ARRAY['VecSort','"Foreign Adapter": "file_fdw"','external merge'],true);
RESET work_mem;
-- Stream peers, bounded frames and partitions across many short batches.
SET LOCAL vexec.batch_rows=1024;
SELECT pg_temp.compare_scan('SELECT k,x,row_number() OVER (PARTITION BY k ORDER BY x) AS rn FROM batch_data WHERE x IS NOT NULL',
                            ARRAY['VecSort','StreamingWindow','"Window Input": "batches"'],true);
SELECT pg_temp.compare_scan('SELECT x,k,rank() OVER (ORDER BY k) AS rk,dense_rank() OVER (ORDER BY k) AS dr FROM batch_data',
                            ARRAY['StreamingWindow','"Window Batches": 10']);
SELECT pg_temp.compare_scan('SELECT k,x,sum(x) OVER w AS s,count(x) OVER w AS n,
              min(x) OVER w AS lo,max(x) OVER w AS hi FROM file_data
              WINDOW w AS (PARTITION BY k ORDER BY x ROWS BETWEEN 7 PRECEDING AND CURRENT ROW)',
                            ARRAY['"Foreign Adapter": "file_fdw"','Window Frame Rows','Window Batches'],true);
SELECT pg_temp.compare_scan('SELECT k,label,row_number() OVER () AS n FROM batch_data WHERE k<4',
                            ARRAY['FDW columns','Window Batches','Vector Quals'],true);
SELECT pg_temp.compare_scan('SELECT x,k,lag(label) OVER (PARTITION BY k ORDER BY x) AS prev FROM batch_data WHERE x IS NOT NULL',
                            ARRAY['StreamingWindow','VecSort','FDW columns','"Window Input": "batches"',
                                  'lag with one carry per batch'],true);
-- A worker can wrap its final window in a projection and a local FETCH
-- before the ordered merge. Only the inner query has window functions.
SELECT pg_temp.compare_scan('WITH w AS (SELECT x,k,lag(label) OVER (PARTITION BY k ORDER BY x) AS prev
                                 FROM batch_data WHERE x IS NOT NULL)
                            SELECT * FROM (SELECT x,k,prev FROM w) t
                            ORDER BY k,x FETCH FIRST 2300 ROWS ONLY',
                            ARRAY['StreamingWindow','VecSort','FDW columns','"Window Input": "batches"'],true);
SELECT pg_temp.compare_scan('SELECT x,k,lag(label,1,''first'') OVER w AS prev,lag(label) OVER w AS p2
         FROM batch_data WHERE k<9 WINDOW w AS (PARTITION BY k ORDER BY x,label)',
         ARRAY['StreamingWindow','"Window Input": "batches"','Window Batches'],true);
SELECT pg_temp.compare_scan('SELECT x, sum(x) OVER () AS n FROM batch_data',ARRAY['Window Storage','FDW columns']);
SELECT pg_temp.compare_scan('SELECT k,x,row_number() OVER () AS n FROM batch_data LIMIT 5',
                            ARRAY['"Foreign Rows Read": 5'],true);
SELECT pg_temp.compare_scan('SELECT * FROM (SELECT k,x,row_number() OVER (PARTITION BY k ORDER BY x) AS rn
       FROM batch_data WHERE x IS NOT NULL) q WHERE rn<=3',
       ARRAY['VecForeignWindow','"Window Row Limit": 3','Window Rows Skipped'],true);
SELECT pg_temp.compare_scan('SELECT * FROM (SELECT x,row_number() OVER () AS rn FROM batch_data) q WHERE rn<6',
       ARRAY['VecForeignWindow','"Foreign Rows Read": 6'],true);
SELECT pg_temp.compare_scan('SELECT k,x,row_number() OVER (PARTITION BY k ORDER BY x) AS rn FROM batch_data WHERE x IS NOT NULL LIMIT 15',
                            ARRAY['StreamingWindow','VecSort','Window Batches'],true);
SELECT pg_temp.compare_scan('SELECT k,x,count(*) OVER (PARTITION BY k ORDER BY x
              ROWS UNBOUNDED PRECEDING) AS n FROM batch_data WHERE k>0
              ORDER BY x DESC NULLS LAST LIMIT 17',
                            ARRAY['VecSort','FDW columns','Window Batches'],true);
SET LOCAL vexec.batch_format=arrow;
SELECT pg_temp.compare_scan('SELECT k,x,label,rank() OVER (ORDER BY k) AS n FROM batch_data',
                            ARRAY['FDW columns','Window Batches'],false,'auto');
RESET vexec.batch_format;
SELECT pg_temp.compare_scan('SELECT k,x,row_number() OVER () AS n FROM batch_data WHERE k<0',
                            ARRAY['Window Batches','FDW columns']);

RESET vexec.batch_rows;
CREATE FUNCTION batch_native_handler() RETURNS fdw_handler
AS '$libdir/vexec_test','vexec_test_native_handler' LANGUAGE C STRICT;
CREATE FOREIGN DATA WRAPPER batch_native HANDLER batch_native_handler;
CREATE SERVER native_server FOREIGN DATA WRAPPER batch_native;
CREATE FOREIGN TABLE native_data(k int,x int,label text) SERVER native_server;
SELECT pg_temp.compare_scan('SELECT k,x,label FROM native_data WHERE k<4',
                            ARRAY['"Foreign Batch API": 2','"Borrowed Batches": 74','"Dictionary Columns": 74'],true);
SELECT pg_temp.check_scan('SELECT sum(x),count(label) FROM native_data','FDW columns');
SELECT pg_temp.compare_scan('SELECT x FROM native_data WHERE k<3 OFFSET 19 LIMIT 142',
                            ARRAY['"Maximum Fetch Rows": 161'],true);
SELECT pg_temp.compare_scan('SELECT x FROM file_data LIMIT 8 OFFSET 25',
                            ARRAY['"Foreign Adapter": "file_fdw"','"Maximum Fetch Rows": 33'],true);
SET LOCAL plan_cache_mode=force_generic_plan;
PREPARE page(bigint,bigint) AS SELECT x FROM batch_data WHERE k=1 LIMIT $1 OFFSET $2;
DO $$
DECLARE p json; r record;
BEGIN
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) EXECUTE page(5,3)' INTO p;
    ASSERT p::text LIKE '%"Maximum Fetch Rows": 8,%',p::text;
    EXECUTE 'EXECUTE page(5,3)' INTO r;
    ASSERT r.x=34;
    EXECUTE 'EXECUTE page(NULL,45)' INTO r;
    ASSERT r.x=496;
END $$;
DEALLOCATE page;
RESET plan_cache_mode;
SELECT pg_temp.compare_scan('SELECT x*2 AS y,ARRAY[x,k] AS pair FROM native_data WHERE k<5',
                            ARRAY['Row-by-Row Targets','Kernel Steps'],true);
SELECT pg_temp.compare_scan('SELECT x+10 AS y,ARRAY[label] AS labels FROM file_data WHERE k=3 LIMIT 5',
                            ARRAY['Row-by-Row Targets','"Foreign Adapter": "file_fdw"'],true);
SELECT pg_temp.compare_scan('SELECT 42/(x-3) AS v FROM native_data WHERE x<>3 AND 99/(x-3)>0',
                            ARRAY['FDW columns'],true);
CREATE TEMP SEQUENCE batch_seq;
DO $$
DECLARE p json; seq bigint[];
BEGIN
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT x*2,nextval(''batch_seq'')
        FROM native_data WHERE k=4 LIMIT 9' INTO p;
    ASSERT p::text LIKE '%Ordered Foreign Evaluation%' AND p::text LIKE '%"Maximum Fetch Rows": 9,%',p::text;
    ASSERT currval('batch_seq')=9;
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT nextval(''batch_seq'') FROM batch_data LIMIT 4' INTO p;
    ASSERT p::text LIKE '%Ordered Foreign Reads%' AND p::text LIKE '%"Maximum Fetch Rows": 1,%',p::text;
    ASSERT currval('batch_seq')=13;
    PERFORM setval('batch_seq',1,false);
    EXECUTE 'SELECT x FROM native_data WHERE nextval(''batch_seq'')%2=0 LIMIT 5';
    ASSERT currval('batch_seq')=10;
    BEGIN
        EXECUTE 'SELECT 1/(x-2) FROM native_data WHERE 1/(x-4) IS NOT NULL';
        RAISE EXCEPTION 'missing error';
    EXCEPTION WHEN division_by_zero THEN NULL;
    END;
    EXECUTE 'SELECT 1/(x-2) FROM native_data LIMIT 1';
END $$;
CREATE EXTENSION IF NOT EXISTS vexec_file_fdw;
CREATE SERVER direct_file FOREIGN DATA WRAPPER vexec_file_fdw;
CREATE FOREIGN TABLE native_text(k int,x int,label text) SERVER direct_file OPTIONS(filename :'fn');
SELECT pg_temp.compare_scan('SELECT k,x,label FROM native_text WHERE k=2',
                            ARRAY['"Foreign Batch API": 2'],true);
SELECT :'fn'||'.csv' csv, :'fn'||'.bin' bin \gset
COPY (SELECT k,x,label||E',\n"quoted"' FROM batch_data) TO :'csv' (FORMAT csv,HEADER);
COPY (SELECT * FROM batch_data) TO :'bin' (FORMAT binary);
CREATE FOREIGN TABLE native_csv(k int,x int,label text) SERVER direct_file
 OPTIONS(filename :'csv',format 'csv',header 'true');
CREATE FOREIGN TABLE native_binary(k int,x int,label text) SERVER direct_file
 OPTIONS(filename :'bin',format 'binary');
SELECT pg_temp.compare_scan('SELECT k,x,label FROM native_csv WHERE k=4',ARRAY['FDW columns'],true);
SELECT pg_temp.compare_scan('SELECT k,x,label FROM native_binary',ARRAY['FDW columns'],true);
CREATE FOREIGN TABLE stock_binary(k int,x int,label text) SERVER batch_file
 OPTIONS(filename :'bin',format 'binary');
CREATE FOREIGN TABLE stock_csv(k int,x int,label text) SERVER batch_file
 OPTIONS(filename :'csv',format 'csv',header 'true');
SELECT pg_temp.compare_scan('SELECT k,x,label FROM stock_binary',ARRAY['"Foreign Adapter": "file_fdw"'],true);
SELECT pg_temp.compare_scan('SELECT label,x FROM stock_csv WHERE k=1',ARRAY['"Foreign Adapter": "file_fdw"'],true);
CREATE FOREIGN TABLE stock_soft(k int,x int,label text) SERVER batch_file
 OPTIONS(filename :'fn',on_error 'ignore');
SELECT pg_temp.compare_scan('SELECT label FROM stock_soft',
                            ARRAY['FDW slots','"Batch Reader Declines": 1'],true);
SELECT :'fn'||'.ranges' ranges \gset
CREATE TEMP TABLE physical_rows AS
SELECT i,CASE WHEN i=1111 THEN repeat('x',300000) ELSE repeat(md5(i::text),2) END label
FROM generate_series(1,25000) i;
COPY physical_rows TO :'ranges';
CREATE FOREIGN TABLE parallel_text(i int,label text) SERVER direct_file
 OPTIONS(filename :'ranges',parallel_workers '2');
SET LOCAL max_parallel_workers_per_gather=2;
SET LOCAL parallel_setup_cost=0;
SET LOCAL parallel_tuple_cost=0;
DO $$
DECLARE p json;
BEGIN
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT i,label FROM parallel_text WHERE i>0' INTO p;
    ASSERT p::text LIKE '%Gather%' AND p::text LIKE '%VecForeignScan%',p::text;
END $$;
CREATE TEMP TABLE read_ranges AS SELECT i,label FROM parallel_text WHERE i>0;
DO $$ BEGIN
    ASSERT (SELECT count(*) FROM read_ranges)=25000;
    ASSERT NOT EXISTS (TABLE physical_rows EXCEPT ALL TABLE read_ranges);
END $$;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET max_parallel_workers_per_gather;
SELECT pg_temp.compare_scan('SELECT k,x,lag(label,3,''none'') OVER w AS prev,
       lead(label,7) OVER w AS nxt, first_value(label) OVER w AS initial,
       last_value(x) OVER w AS final,nth_value(x,4) OVER w AS fourth
       FROM native_data WHERE x IS NOT NULL
       WINDOW w AS (PARTITION BY k ORDER BY x ROWS UNBOUNDED PRECEDING)',
       ARRAY['VecForeignWindow','"Navigation Buffer Rows": 11','"Window Partitions": 11'],true);
SELECT pg_temp.compare_scan('SELECT k,x,ntile(7) OVER w AS bucket,
       percent_rank() OVER w AS pct,cume_dist() OVER w AS cd,
       avg(x) OVER w AS mean,sum(x) OVER w AS total,count(label) OVER w AS n
       FROM native_data WHERE x IS NOT NULL
       WINDOW w AS (PARTITION BY k ORDER BY x ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING)',
       ARRAY['VecForeignWindow','Window Storage','"Window Partitions": 11'],true);
SELECT pg_temp.compare_scan('SELECT k,cume_dist() OVER (ORDER BY k) AS cd FROM batch_data',
                            ARRAY['VecForeignWindow','Window Batches'],true);
SET LOCAL work_mem='64kB';
-- Keep enough rows to spill on release builds too. With x<1500 the
-- partition can fit in 57 kB when memory context checks are disabled.
SELECT pg_temp.compare_scan('SELECT k,x,sum(x) OVER w AS total,count(*) OVER w AS n
       FROM native_data WHERE x<2000 WINDOW w AS (ORDER BY k GROUPS BETWEEN 2 PRECEDING AND 1 FOLLOWING EXCLUDE GROUP)',
       ARRAY['VecForeignWindow','GROUPS','"Spilled Partitions": 1']);
SELECT pg_temp.compare_scan('SELECT k,x,avg(x) OVER w AS mean,count(*) OVER w AS n
       FROM native_data WHERE x<1800 OR x IS NULL WINDOW w AS (ORDER BY x DESC NULLS FIRST RANGE BETWEEN 8 PRECEDING AND 3 FOLLOWING EXCLUDE CURRENT ROW)',
       ARRAY['VecForeignWindow','RANGE','"Spilled Partitions": 1']);
SELECT pg_temp.compare_scan('SELECT x,first_value(label) OVER w AS first,
       last_value(label) OVER w AS last,nth_value(label,100) OVER w AS nth
       FROM native_data WHERE x IS NOT NULL WINDOW w AS (ORDER BY x)',
       ARRAY['VecForeignWindow','"Spilled Partitions": 1'],true);
RESET work_mem;
SELECT pg_temp.compare_scan('SELECT k,x,sum(x) OVER w AS total FROM native_data WHERE x<150
       WINDOW w AS (ORDER BY k RANGE BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING EXCLUDE TIES)',
       ARRAY['VecForeignWindow','RANGE']);
SELECT pg_temp.compare_scan('SELECT k,x,min(x) OVER w AS lo,max(x) OVER w AS hi FROM native_data WHERE x<200
       WINDOW w AS (ORDER BY x ROWS BETWEEN 2 PRECEDING AND 2 FOLLOWING EXCLUDE CURRENT ROW)',
       ARRAY['VecForeignWindow','ROWS'],true);
SET LOCAL vexec.batch_format=arrow;
SELECT pg_temp.compare_scan('SELECT label,length(label) AS size FROM native_data',
                            ARRAY['Selection Batches','Borrowed Batches'],true);
RESET vexec.batch_format;
SELECT pg_temp.compare_scan('SELECT label FROM native_data',ARRAY['Selection Batches'],true);
SELECT pg_temp.compare_scan('SELECT x*2+1 AS y FROM native_data LIMIT 10',NULL,true,'auto');
SELECT pg_temp.compare_scan('SELECT k,x,first_value(label) OVER w AS a,
       last_value(label) OVER w AS b,nth_value(label,3) OVER w AS c
       FROM native_data WHERE x<300 WINDOW w AS
       (PARTITION BY k ORDER BY x RANGE BETWEEN 22 PRECEDING AND 22 FOLLOWING EXCLUDE CURRENT ROW)',
       ARRAY['VecForeignWindow','RANGE'],true);
SELECT pg_temp.compare_scan('SELECT x FROM native_data ORDER BY k FETCH FIRST 12 ROWS WITH TIES',
                            ARRAY['VecSort','FDW columns']);
\ir fdw_frames.sql
-- A later decoding error must not mask a projection error on the first row.
SELECT :'fn'||'.broken' bad \gset
COPY (VALUES ('1'),('broken')) TO :'bad';
CREATE FOREIGN TABLE native_bad(x int) SERVER direct_file OPTIONS(filename :'bad');
DO $$ BEGIN
    BEGIN
        EXECUTE 'SELECT 1/(x-1) FROM native_bad';
        RAISE EXCEPTION 'expected a division error';
    EXCEPTION WHEN division_by_zero THEN NULL;
    END;
    EXECUTE 'SELECT x FROM native_bad LIMIT 1';
END $$;
-- An adapter can be added by another module after the wrapper is in use.
CREATE FUNCTION row_handler() RETURNS fdw_handler
AS '$libdir/vexec_test','vexec_test_row_handler' LANGUAGE C STRICT;
CREATE FOREIGN DATA WRAPPER plain_test HANDLER row_handler;
CREATE SERVER plain_server FOREIGN DATA WRAPPER plain_test;
CREATE FOREIGN TABLE plain_data(k int,x int,label text) SERVER plain_server;
SELECT pg_temp.compare_scan('SELECT x,label FROM plain_data WHERE k=1',NULL,true);
CREATE FUNCTION attach_reader() RETURNS void
AS '$libdir/vexec_test','vexec_test_attach_reader' LANGUAGE C STRICT;
SELECT attach_reader();
SELECT pg_temp.compare_scan('SELECT x,label FROM plain_data WHERE k=1',
                            ARRAY['"Foreign Adapter": "test external reader"','FDW columns'],true);
SELECT pg_temp.compare_scan('SELECT k,x,lag(label,3,''none'') OVER w AS prev,
       lead(x,2,-1) OVER w AS nxt, rank() OVER w AS r, sum(x) OVER w AS total
       FROM native_data WHERE x IS NOT NULL WINDOW w AS
       (PARTITION BY k ORDER BY x ROWS BETWEEN 5 PRECEDING AND CURRENT ROW EXCLUDE CURRENT ROW)',
       ARRAY['VecForeignWindow','Window Storage','"Window Partitions": 11'],true);
SET LOCAL work_mem='64kB';
SELECT pg_temp.compare_scan('SELECT x,lag(x,3) OVER w AS a,lag(label,3) OVER w AS b,
       lead(label) OVER w AS c, sum(x) OVER w AS n FROM native_data WHERE x IS NOT NULL
       WINDOW w AS (ORDER BY x ROWS BETWEEN 5 PRECEDING AND 1 FOLLOWING)',
       ARRAY['"Window Value Cursors": 2','"Spilled Partitions": 1'],true);
RESET work_mem;
SELECT pg_temp.compare_scan('SELECT x,sum(x*2) FILTER (WHERE k>1) OVER w AS total,
       count(*) FILTER (WHERE x>40) OVER w AS n,
       sum(100/k) FILTER (WHERE k<>0) OVER w AS guarded FROM native_data WHERE x<300
       WINDOW w AS (ORDER BY x ROWS BETWEEN 7 PRECEDING AND 2 FOLLOWING)',
       ARRAY['VecForeignWindow','VecResult','Window Batches'],true);
SELECT pg_temp.compare_scan('SELECT x,avg(x::bigint) OVER w AS a,sum(x::bigint) OVER w AS b,
       sum(x::numeric/7) OVER w AS c,avg(x::numeric) OVER w AS d,
       sum(x::real) OVER w AS e,avg(x::float8) OVER w AS f,
       var_pop(x) OVER w AS v,stddev_samp(x::float8) OVER w AS dev,
       bool_and(k>3) OVER w AS all_ok,bool_or(k=0) OVER w AS any_ok
       FROM native_data WHERE x<220 WINDOW w AS
       (PARTITION BY k ORDER BY x ROWS BETWEEN 4 PRECEDING AND CURRENT ROW)',
       ARRAY['VecForeignWindow','VecResult'],true);
SET LOCAL work_mem='64kB';
SELECT pg_temp.compare_scan('SELECT k,x,lag(x,k%4,-k) IGNORE NULLS OVER w AS prev,
       lead(x,k%3,k) RESPECT NULLS OVER w AS nxt,
       nth_value(x,k%3+1) IGNORE NULLS OVER w AS nth,first_value(x) IGNORE NULLS OVER w AS first,
       last_value(x) IGNORE NULLS OVER w AS last FROM native_data WHERE x<2500 OR x IS NULL
       WINDOW w AS (ORDER BY k,x ROWS BETWEEN 5 PRECEDING AND 3 FOLLOWING)',
       ARRAY['VecForeignWindow','Spilled Partitions'],true);
RESET work_mem;
SET LOCAL plan_cache_mode=force_generic_plan;
PREPARE frame_page(bigint,int) AS SELECT x,sum(x) OVER w AS total,lag(x,$2) OVER w AS prev
    FROM native_data WHERE x<80 WINDOW w AS (ORDER BY x ROWS BETWEEN $1 PRECEDING AND CURRENT ROW);
DO $$
DECLARE p json; r record;
BEGIN
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) EXECUTE frame_page(2,3)' INTO p;
    ASSERT p::text LIKE '%VecForeignWindow%',p::text;
    FOR r IN EXECUTE 'EXECUTE frame_page(1,2)' LOOP
        IF r.x=4 THEN ASSERT r.total=7 AND r.prev=2; END IF;
    END LOOP;
    BEGIN
        EXECUTE 'EXECUTE frame_page(-1,2)';
        RAISE EXCEPTION 'negative frame offset accepted';
    EXCEPTION WHEN SQLSTATE '22013' THEN NULL;
    END;
END $$;
DEALLOCATE frame_page;
RESET plan_cache_mode;
SELECT pg_temp.compare_scan('SELECT x,lag(x) OVER w AS prev,
       sum(x*2) OVER w AS total,array_agg(label) OVER w AS labels FROM native_data
       WHERE x<300 WINDOW w AS (PARTITION BY k ORDER BY x ROWS BETWEEN 2 PRECEDING AND CURRENT ROW)',
       ARRAY['WindowAgg','VecForeignWindow','VecResult','"Native Window Functions": 2'],true);
-- Consumption order includes rows discarded by OFFSET. Short-circuited
-- branches and unread lanes must never advance a sequence.
DO $$
DECLARE r record; p json;
BEGIN
    PERFORM setval('batch_seq',1,false);
    EXECUTE 'SELECT nextval(''batch_seq'') AS a,
        CASE WHEN x=3 THEN nextval(''batch_seq'') ELSE 0 END AS b,
        nextval(''batch_seq'') AS c FROM native_data OFFSET 2 LIMIT 1' INTO r;
    ASSERT (r.a,r.b,r.c) = (5,6,7) AND currval('batch_seq')=7;
    PERFORM setval('batch_seq',1,false);
    EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT x FROM native_data
             WHERE x=1 OR nextval(''batch_seq'')>0 LIMIT 5' INTO p;
    ASSERT p::text LIKE '%volatile expression in row order%' AND currval('batch_seq')=4,p::text;
    PERFORM setval('batch_seq',1,false);
    BEGIN
        EXECUTE 'SELECT nextval(''batch_seq''),1/(x-3),nextval(''batch_seq'') FROM native_data';
        RAISE EXCEPTION 'missing projection error';
    EXCEPTION WHEN division_by_zero THEN ASSERT currval('batch_seq')=5;
    END;
END $$;
SELECT pg_temp.compare_scan('SELECT 100/(x+1) AS v FROM native_text LIMIT 64',
       ARRAY['Ordered Source Errors','"Maximum Fetch Rows": 64','"Foreign Batches": 1,'],true);
DO $$
DECLARE message text; detail text;
BEGIN
    PERFORM setval('batch_seq',1,false);
    BEGIN
        EXECUTE 'SELECT nextval(''batch_seq''),x+1 FROM native_bad';
        RAISE EXCEPTION 'missing COPY failure';
    EXCEPTION WHEN invalid_text_representation THEN
        GET STACKED DIAGNOSTICS message=MESSAGE_TEXT,detail=PG_EXCEPTION_CONTEXT;
        ASSERT currval('batch_seq')=1 AND message LIKE '%broken%' AND detail LIKE '%line 2%',detail;
    END;
END $$;
SELECT pg_temp.compare_scan('SELECT 100/(x+1) AS v FROM file_data LIMIT 64 OFFSET 5',
       ARRAY['"Deferred Decode": true','Exact Foreign Demand','"Maximum Fetch Rows": 69',
             '"Initial Foreign Demand": 69','"Ordered Multirow Batches": 1,',
             '"Foreign Batches": 1,'],true);
SELECT pg_temp.compare_scan('SELECT x*2 FROM native_data WHERE k=3 LIMIT 145 OFFSET 12',
       ARRAY['Safe Read Ahead','Exact Foreign Demand','"Maximum Fetch Rows": 157'],true);
CREATE FOREIGN TABLE stock_bad(x int) SERVER batch_file OPTIONS(filename :'bad');
DO $$ BEGIN
    BEGIN
        EXECUTE 'SELECT 1/(x-1) FROM stock_bad';
        RAISE EXCEPTION 'expected the first projection failure';
    EXCEPTION WHEN division_by_zero THEN NULL;
    END;
    BEGIN
        EXECUTE 'SELECT x+1 FROM stock_bad';
        RAISE EXCEPTION 'expected a deferred conversion failure';
    EXCEPTION WHEN invalid_text_representation THEN NULL;
    END;
END $$;
SELECT pg_temp.compare_scan('SELECT * FROM (SELECT x,row_number() OVER (PARTITION BY k ORDER BY x) AS rn
       FROM native_data WHERE x IS NOT NULL) q WHERE rn<=5',
       ARRAY['Window Row Limit','Native Window Functions'],true);
-- Compare pass-by-reference transitions, singleton statistics and
-- negative offsets on partitions that cross a batch boundary.
SELECT pg_temp.compare_scan('SELECT k,x,sum(9223372036854775807::bigint-x) OVER w AS wide,
       avg(x::float8) OVER w AS a,stddev_samp(x::numeric) OVER w AS s,
       bool_or(k=3) FILTER (WHERE x<100) OVER w AS b,
       lag(label,-2,''missing'') OVER w AS nxt,lead(label,-1) OVER w AS prev
       FROM native_data WHERE x IS NOT NULL WINDOW w AS
       (PARTITION BY k ORDER BY x ROWS UNBOUNDED PRECEDING)',
       ARRAY['"Native Window Functions": 6','"Window Value Cursors": 2'],true);
SELECT pg_temp.compare_scan('SELECT k,x,lag(label,CASE WHEN k=2 THEN NULL ELSE -1 END,label) OVER w AS nxt,
       lead(x,0,-1) IGNORE NULLS OVER w AS self,
       nth_value(x,2) IGNORE NULLS OVER w AS nth FROM native_data WHERE x<100 OR x IS NULL
       WINDOW w AS (PARTITION BY k ORDER BY x ROWS BETWEEN 1 PRECEDING AND 3 FOLLOWING EXCLUDE CURRENT ROW)',
       ARRAY['VecForeignWindow','Window Batches'],true);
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
