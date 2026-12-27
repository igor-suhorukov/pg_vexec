-- SPDX-License-Identifier: Apache-2.0
-- Assert adapter counters advance during reads, independently of writes.
\if :parquet
CREATE EXTENSION vexec_parquet;
CREATE TABLE pq USING vexec_parquet AS TABLE sales;
ANALYZE pq;
CREATE TABLE ice (k bigint, d date, label text) USING vexec_parquet WITH (iceberg_metadata=:'meta');
DO $$
DECLARE before_bytes bigint;
BEGIN
    SELECT parquet_bytes INTO before_bytes FROM vexec_resource.memory() WHERE pool='batch';
    ASSERT (SELECT sum(i)=800020000 AND sum(length(val))=1280000 FROM pq);
    ASSERT (SELECT parquet_bytes>before_bytes FROM vexec_resource.memory() WHERE pool='batch');
    SELECT parquet_bytes INTO before_bytes FROM vexec_resource.memory() WHERE pool='batch';
    ASSERT (SELECT sum(k)=4106844 AND count(label)=5000 FROM ice WHERE k<5000);
    ASSERT (SELECT parquet_bytes>before_bytes FROM vexec_resource.memory() WHERE pool='batch');
END $$;
\echo 'PASS Parquet and Iceberg'
\endif
\if :duckdb
CREATE EXTENSION vexec_duckdb;
CREATE TABLE native USING vexec_duckdb AS TABLE sales;
ANALYZE native;
DO $$
DECLARE before_bytes bigint;
BEGIN
    SELECT duckdb_bytes INTO before_bytes FROM vexec_resource.memory() WHERE pool='batch';
    ASSERT (SELECT sum(i)=800020000 AND sum(length(val))=1280000 FROM native);
    ASSERT (SELECT duckdb_bytes>before_bytes FROM vexec_resource.memory() WHERE pool='batch');
END $$;
\echo 'PASS DuckDB'
\endif
-- Isolate ML allocations from vector scan overhead.
SET vexec.mode=off;
\if :cluster
CREATE EXTENSION vexec_cluster;
CREATE TABLE points AS SELECT i, ARRAY[(i%2)*100,i%5] AS a FROM generate_series(1,600) i;
SET vexec_resource.max_memory_kb=8;
SELECT pg_temp.expect_limit(
    'SELECT count(*) FROM vexec_cluster.kmeans(''points'',''i'',''a'',2,1)', 'query memory limit');
SELECT pg_temp.idle();
RESET vexec_resource.max_memory_kb;
DO $$
BEGIN
    ASSERT (SELECT count(*)=600 FROM vexec_cluster.kmeans('points','i','a',2,1));
    ASSERT (SELECT count(*)=600 FROM vexec_cluster.hdbscan('points','i','a',3,2));
    ASSERT (SELECT ml_bytes>0 FROM vexec_resource.memory() WHERE pool='batch');
END $$;
\echo 'PASS K-means and HDBSCAN'
\endif
\if :pgvector
CREATE EXTENSION vector;
CREATE EXTENSION vexec_pgvector;
CREATE TABLE candidates(id integer, v vector(2));
INSERT INTO candidates VALUES (1,'[1,0]'),(2,'[0,1]'),(3,'[0,0]');
SET vexec_resource.max_memory_kb=1;
SELECT pg_temp.expect_limit(
    $q$SELECT * FROM vexec_pgvector.batch_topk('candidates','id','v',ARRAY['[0,0]'::vector],65)$q$,
    'query memory limit');
RESET vexec_resource.max_memory_kb;
DO $$
BEGIN
    ASSERT (SELECT id=3 FROM vexec_pgvector.batch_topk('candidates','id','v',ARRAY['[0,0]'::vector],1));
END $$;
\echo 'PASS pgvector batch top-k'
\endif
