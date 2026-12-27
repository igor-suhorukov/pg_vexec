-- SPDX-License-Identifier: Apache-2.0
-- Run in a disposable database supporting a local loopback connection.
\set ON_ERROR_STOP 1
CREATE EXTENSION IF NOT EXISTS postgres_fdw;
SELECT current_database() db, current_setting('port') port,
       split_part(current_setting('unix_socket_directories'),',',1) sock \gset
CREATE TABLE loopback_source AS
SELECT i k, NULLIF(i%10,0) x, i*1.5::float8 f, i%3=1 b, 'key-'||i t
FROM generate_series(1,3011) i;
BEGIN;
CREATE SERVER local_source FOREIGN DATA WRAPPER postgres_fdw
 OPTIONS (host :'sock', port :'port', dbname :'db', fetch_size '37');
CREATE USER MAPPING FOR CURRENT_USER SERVER local_source;
CREATE FOREIGN TABLE foreign_values(k int,x int,f float8,b bool,t text)
 SERVER local_source OPTIONS (table_name 'loopback_source');
SET LOCAL vexec.mode=force;
DO $$
DECLARE p json;
BEGIN
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
        SELECT k,x,f,b FROM foreign_values WHERE k>10' INTO p;
    ASSERT p::text LIKE '%"Foreign Batch API": 2%', p::text;
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT k,x FROM foreign_values
        ORDER BY x FETCH FIRST 9 ROWS WITH TIES' INTO p;
    ASSERT p::text LIKE '%"Foreign Batch API": 2%', p::text;
    ASSERT (p->0->'Plan'->>'Actual Rows')::numeric=302,p::text;
END $$;
CREATE TEMP TABLE numbers AS SELECT k,x,f,b FROM foreign_values WHERE k>10;
CREATE TEMP TABLE strings AS SELECT k,t,x FROM foreign_values;
DO $$ BEGIN
    ASSERT (SELECT count(*) FROM numbers)=3001;
    ASSERT (SELECT count(*) FROM strings)=3011;
    ASSERT (SELECT array_agg((SELECT sum(k) FILTER (WHERE x=i) FROM foreign_values)
                             ORDER BY i) FROM generate_series(1,3) i)
         = (SELECT array_agg((SELECT sum(k) FILTER (WHERE x=i) FROM loopback_source)
                             ORDER BY i) FROM generate_series(1,3) i);
    ASSERT NOT EXISTS (SELECT k,x,f,b FROM loopback_source WHERE k>10 EXCEPT ALL TABLE numbers);
    ASSERT NOT EXISTS (SELECT k,t,x FROM loopback_source EXCEPT ALL TABLE strings);
END $$;
ROLLBACK;
DROP TABLE loopback_source;
