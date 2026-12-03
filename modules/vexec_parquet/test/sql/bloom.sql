-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
-- Integer membership in files with overlapping ranges and no min/max metadata.
\getenv data VPQ_TEST_DATA
SELECT :'data' || '/bloom.parquet' AS with_filter, :'data' || '/no_bloom.parquet' AS without_filter \gset
CREATE TABLE bloom_keys (i int4, b int8) USING vexec_parquet WITH (location = :'with_filter');
CREATE TABLE plain_keys (i int4, b int8) USING vexec_parquet WITH (location = :'without_filter');
SET vexec.mode = force;
SET max_parallel_workers_per_gather = 0;
SELECT sum(i) FROM bloom_keys WHERE i IN (1, 3, NULL);
SELECT count(*) FROM bloom_keys WHERE b = -1000 OR i = 3;
SELECT count(*) FROM bloom_keys WHERE b IN (2147483648, -999);
SELECT key, value FROM vexec_test.otel_report('SELECT sum(b) FROM bloom_keys WHERE i = 99')
WHERE name = 'VecScan' AND key IN ('vexec_parquet.units_read', 'vexec_parquet.units_pruned') ORDER BY key;
SELECT key, value FROM vexec_test.otel_report('SELECT sum(i) FROM bloom_keys WHERE b IN (1, 3)')
WHERE name = 'VecScan' AND key IN ('vexec_parquet.units_read', 'vexec_parquet.units_pruned') ORDER BY key;
SELECT key, value FROM vexec_test.otel_report('SELECT sum(b) FROM plain_keys WHERE i = 99')
WHERE name = 'VecScan' AND key IN ('vexec_parquet.units_read', 'vexec_parquet.units_pruned') ORDER BY key;
DROP TABLE bloom_keys, plain_keys;
-- The same filter read through Arrow's S3 random access file.
SET vexec_parquet.s3_endpoint = 'http://127.0.0.1:9000';
SET vexec_parquet.s3_access_key_id = 'test';
SET vexec_parquet.s3_secret_access_key = 'test';
SET vexec_parquet.s3_region = 'us-east-1';
CREATE TABLE remote_keys (i int4, b int8) USING vexec_parquet
  WITH (location = 's3://vpq-test/bloom.parquet');
SELECT sum(i) FROM remote_keys WHERE b = 3;
SELECT key, value FROM vexec_test.otel_report('SELECT sum(i) FROM remote_keys WHERE b = 3')
WHERE name = 'VecScan' AND key IN ('vexec_parquet.units_read', 'vexec_parquet.units_pruned') ORDER BY key;
SELECT EXISTS (SELECT FROM vexec_test.otel_report(
  'SELECT sum(i) FROM remote_keys WHERE b IN (1,3) AND b IN (3,5)')
  WHERE key = 'vexec_parquet.bloom_cache_hits' AND value::bigint > 0) AS reused;
DROP TABLE remote_keys;
