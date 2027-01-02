-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
-- The Spark fixture from pg_lake, unmodified, on Moto.
SET vexec_parquet.s3_endpoint = 'http://127.0.0.1:9000';
SET vexec_parquet.s3_access_key_id = 'test';
SET vexec_parquet.s3_secret_access_key = 'test';
SET vexec_parquet.s3_region = 'us-east-1';
SET timezone = 'UTC';
SET datestyle = 'ISO, YMD';
SET max_parallel_workers_per_gather = 0;
SET vexec.mode = force;
CREATE TABLE ice_spark (int_col int, text_col text, numeric_col numeric(10,2),
  int_array_col integer[], date_col date, boolean_col bool, timestamp_col timestamptz,
  bigint_col bigint, decimal_col numeric(20,6)) USING vexec_parquet
  WITH (iceberg_metadata = 's3://testbucketcdw/iceberg/public/test_types/metadata/00000-a4ad5170-ba27-42ef-96dc-db0c1d8d1967.metadata.json');
SELECT count(*) FROM ice_spark;
ALTER TABLE ice_spark SET (iceberg_metadata = 's3://testbucketcdw/iceberg/public/test_types/metadata/00001-c591dd86-3c92-4d94-8a07-3eda38167148.metadata.json');
SELECT * FROM ice_spark WHERE int_col = 1;
SET vexec.mode = off;
SELECT * FROM ice_spark;
DROP TABLE ice_spark;

-- A renamed field, a different field reusing the logical name, a new
-- nullable field, an existing file, added files and a deleted file.
\getenv data VPQ_TEST_DATA
SELECT :'data' || '/iceberg/metadata/' AS meta \gset
-- No column metrics. Decode day(date) in the manifest partition tuple.
SET vexec.mode = force;
SELECT :'meta' || 'byday.metadata.json' AS path \gset
CREATE TABLE ice_day (k bigint, d date) USING vexec_parquet WITH (iceberg_metadata = :'path');
SELECT count(*) FROM vexec_parquet.read_stats(true);
SELECT count(*), sum(k) FROM ice_day WHERE d = DATE '1970-01-01' + 19001;
SELECT footers_read FROM vexec_parquet.read_stats(true);
SET vexec_parquet.enable_pruning = off;
SELECT count(*), sum(k) FROM ice_day WHERE d = DATE '1970-01-01' + 19001;
RESET vexec_parquet.enable_pruning;
DROP TABLE ice_day;
SELECT :'meta' || 'table.metadata.json' AS path \gset
SET vexec.mode = force;
SELECT count(*) FROM vexec_parquet.read_stats(true);
CREATE TABLE ice (k bigint, d date, label text) USING vexec_parquet WITH (iceberg_metadata = :'path');
SELECT count(*) FROM ice;
SELECT sum(k) FROM ice WHERE k < -5000;
SELECT sum(k) FROM ice WHERE d < DATE '2000-01-01';
SELECT footers_read, facts_opened FROM vexec_parquet.read_stats(true);
SELECT count(*), sum(k) FROM ice WHERE k BETWEEN 0 AND 10;
SELECT footers_read FROM vexec_parquet.read_stats(true);
SELECT k, d, label FROM ice WHERE k IN (-4092, 7) ORDER BY k;
SELECT count(*), sum(k), min(k), max(k), count(label) FROM ice;
SELECT count(*), sum(rows), sum(row_groups) FROM vexec_parquet.files('ice');
SET vexec.batch_format = arrow;
SELECT count(*) FROM ice WHERE label IS NULL;
SELECT count(*) FROM (SELECT 1 FROM ice LIMIT 12000) t;
SELECT k, ctid FROM ice WHERE k = 7;
SELECT sum(k), count(label) FROM ice WHERE k < 10 OR k >= 28670;
SELECT k FROM ice WHERE k = 7 AND label = 'row-1';
SET vexec_parquet.enable_pruning = off;
SELECT sum(k) FROM ice WHERE k BETWEEN 0 AND 10;
RESET vexec_parquet.enable_pruning;
RESET vexec.batch_format;
SET vexec.mode = off;
SELECT count(*), sum(k), min(k), max(k), count(label) FROM ice;
SELECT k, ctid FROM ice WHERE k = 7;
SELECT ctid AS tid FROM ice WHERE k = 7 \gset
SELECT * FROM ice WHERE ctid = :'tid';
SET max_parallel_workers_per_gather = 2;
SET min_parallel_table_scan_size = 0;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SELECT count(*), sum(k) FROM ice WHERE k >= 0;
SET vexec.mode = force;
SELECT count(*), sum(k) FROM ice WHERE k >= 0;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET max_parallel_workers_per_gather;
BEGIN;
ALTER TABLE ice SET (iceberg_snapshot_id = 100);
SELECT count(*), sum(k), count(label) FROM ice;
ALTER TABLE ice RESET (iceberg_snapshot_id);
SELECT count(*) FROM ice;
ROLLBACK;
SELECT count(*) FROM ice;
ALTER TABLE ice SET (iceberg_snapshot_id = 999);
ALTER TABLE ice RESET (iceberg_metadata);
ALTER TABLE ice SET (location = :'data');
INSERT INTO ice VALUES (1, NULL, NULL);
SET ROLE regress_vpq_user;
ALTER TABLE ice SET (iceberg_snapshot_id = 100);
CREATE TABLE ice_denied (k bigint) USING vexec_parquet WITH (iceberg_metadata = :'path');
RESET ROLE;
CREATE TABLE ice_bad (typo int) USING vexec_parquet WITH (iceberg_metadata = :'path');
CREATE TABLE ice_bad (k bigint) USING vexec_parquet WITH (iceberg_snapshot_id = 100);
-- An older direct manifest list, and a file with no bounds.
SELECT :'meta' || 'legacy.metadata.json' AS legacy, :'meta' || 'unknown.metadata.json' AS unknown \gset
ALTER TABLE ice SET (iceberg_metadata = :'legacy');
SELECT count(*), sum(k) FROM ice;
ALTER TABLE ice SET (iceberg_metadata = :'unknown');
SELECT sum(k) FROM ice WHERE k IN (-7, 123);
-- Fail closed on malformed delete entries, invalid paths, damaged Avro and unsupported formats.
SELECT name, vpq_error(format('ALTER TABLE ice SET (iceberg_metadata = %L)', :'meta' || name || '.metadata.json'))
FROM unnest(ARRAY['deletes','equality','outside','corrupt','orc','future']) AS name ORDER BY name;
SELECT count(*) FROM ice;
DROP TABLE ice;

-- Gzip is detected from content. Preserve it across local publication.
SELECT :'meta' || 'compressed.metadata.json' AS compressed \gset
CREATE TABLE ice_gzip (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_metadata = :'compressed', iceberg_writable = true);
INSERT INTO ice_gzip (k) VALUES (42);
SELECT option_value LIKE '%.gz.metadata.json' AS gzip,
       encode(pg_read_binary_file(regexp_replace(option_value, '^file://', ''), 0, 2), 'hex') AS magic
FROM pg_options_to_table((SELECT reloptions FROM pg_class WHERE oid = 'ice_gzip'::regclass))
WHERE option_name = 'iceberg_metadata';
SELECT k FROM ice_gzip;
SELECT name, vpq_error(format('ALTER TABLE ice_gzip SET (iceberg_metadata = %L)', :'meta' || name || '.metadata.json'))
FROM unnest(ARRAY['truncated','trailing']) AS name ORDER BY name;
DROP TABLE ice_gzip;

-- Hadoop version discovery follows the contiguous versions past a stale hint.
SELECT :'data' || '/iceberg' AS root \gset
CREATE TABLE ice_root (k bigint) USING vexec_parquet WITH (iceberg_location = :'root');
SELECT count(*), sum(k) FROM ice_root;
ALTER TABLE ice_root SET (iceberg_snapshot_id = 100);
SELECT count(*) FROM ice_root;
DROP TABLE ice_root;

-- REST refresh follows LoadTable across transactions, preserving prepared plans.
\getenv catalog VPQ_TEST_REST
SET vexec_parquet.iceberg_catalog_url = :'catalog';
SET vexec_parquet.iceberg_warehouse = :'data';
CREATE TABLE ice_denied (k bigint) USING vexec_parquet WITH (iceberg_table = 'org.sales.events');
SET vexec_parquet.iceberg_catalog_token = 'test-token';
CREATE TABLE ice_unknown (k bigint) USING vexec_parquet WITH (iceberg_table = 'org.sales.missing');
BEGIN;
CREATE TABLE ice_rest (k bigint) USING vexec_parquet WITH (iceberg_table = 'org.sales.events');
PREPARE totals AS SELECT count(*), sum(k) FROM ice_rest;
EXECUTE totals;
EXECUTE totals;
COMMIT;
EXECUTE totals;
DEALLOCATE totals;
DROP TABLE ice_rest;

-- Matching position and equality deletes, same-sequence applicability,
-- NULL keys in older files, projection and duplicate physical offsets.
SELECT :'meta' || 'mixed.metadata.json' AS mixed \gset
CREATE TABLE ice_mor (k bigint) USING vexec_parquet WITH (iceberg_metadata = :'mixed');
SET max_parallel_workers_per_gather = 0;
SELECT count(*) FROM ice_mor;
SELECT count(*), sum(k), min(k) FROM ice_mor;
SELECT k FROM ice_mor WHERE k IN (-4096, 7, 8, 42, 1030, 4096) ORDER BY k;
SELECT * FROM ice_mor WHERE ctid = '(14,30)';
SET vexec.batch_format = arrow;
SELECT count(*) FROM (SELECT 1 FROM ice_mor LIMIT 13000) t;
SELECT count(*) FROM ice_mor WHERE k >= 0 AND k < 4096;
RESET vexec.batch_format;
SET vexec.mode = off;
SELECT count(*), sum(k), min(k) FROM ice_mor;
SELECT * FROM ice_mor WHERE ctid = '(14,30)';
SET max_parallel_workers_per_gather = 2;
SET min_parallel_table_scan_size = 0;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SELECT count(*), sum(k) FROM ice_mor;
SET vexec.mode = force;
SELECT count(*), sum(k) FROM ice_mor;
DROP TABLE ice_mor;

-- PostgreSQL catalog commits, COPY, read after write, savepoints and rollback.
RESET max_parallel_workers_per_gather;
RESET min_parallel_table_scan_size;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
SELECT :'meta' || 'empty.metadata.json' AS initial \gset
CREATE TABLE ice_write (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_metadata = :'initial', iceberg_writable = true);
INSERT INTO ice_write VALUES (1, '2026-01-02', 'one'), (2, '2026-01-03', NULL);
SELECT * FROM ice_write ORDER BY k;
BEGIN;
COPY ice_write FROM STDIN;
3	2026-03-01	three
4	2026-03-02	four
\.
SAVEPOINT sub;
INSERT INTO ice_write VALUES (5, now(), 'savepoint');
SELECT count(*), sum(k) FROM ice_write;
ROLLBACK TO sub;
SELECT count(*), sum(k) FROM ice_write;
COMMIT;
BEGIN;
INSERT INTO ice_write VALUES (6, now(), 'rollback');
ROLLBACK;
SELECT count(*), sum(k) FROM ice_write;
INSERT INTO ice_write SELECT g, '2026-05-06'::date, 'new' FROM generate_series(10, 3000) g;
SELECT count(*), sum(k), count(label) FROM ice_write;
SELECT k FROM ice_write WHERE d = '2026-03-02' ORDER BY k;
-- Updates append new versions and position deletes in the same snapshot.
UPDATE ice_write SET k = k + 10000 WHERE k IN (1, 4, 2999);
SELECT count(*), sum(k), min(k), max(k) FROM ice_write;
DELETE FROM ice_write WHERE k IN (2, 3, 2998, 10001);
SELECT count(*), sum(k), min(k), max(k) FROM ice_write;
BEGIN;
DELETE FROM ice_write;
SELECT count(*) FROM ice_write;
ROLLBACK;
SET vexec.mode = off;
SELECT count(*), sum(k), min(k), max(k) FROM ice_write;
ALTER TABLE ice_write SET (iceberg_snapshot_id = 100);
CREATE TABLE ice_orig (k bigint) USING vexec_parquet WITH (iceberg_metadata = :'initial');
SELECT count(*) FROM ice_orig;
DROP TABLE ice_orig, ice_write;

-- A single REST commit publishes only the surviving statement snapshots.
CREATE TABLE ice_rw (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table = 'org.sales.write', iceberg_writable = true);
BEGIN;
INSERT INTO ice_rw VALUES (1, NULL, 'one'), (2, NULL, 'two');
SAVEPOINT s;
DELETE FROM ice_rw;
SELECT count(*) FROM ice_rw;
ROLLBACK TO s;
UPDATE ice_rw SET k = 3 WHERE k = 1;
SELECT k, label FROM ice_rw ORDER BY k;
COMMIT;
SELECT k, label FROM ice_rw ORDER BY k;
BEGIN;
DELETE FROM ice_rw;
ROLLBACK;
SELECT count(*) FROM ice_rw;
CREATE TABLE ice_conflict (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table = 'org.sales.conflict', iceberg_writable = true);
BEGIN;
INSERT INTO ice_conflict VALUES (99, NULL, 'conflict');
COMMIT;
SELECT count(*) FROM ice_conflict;
BEGIN;
DELETE FROM ice_rw;
PREPARE TRANSACTION 'ice_should_not_prepare';
SELECT count(*) FROM ice_rw;
-- A failed response after publication must not unlink committed files.
CREATE TABLE ice_uncertain (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table = 'org.sales.uncertain', iceberg_writable = true);
BEGIN;
INSERT INTO ice_uncertain VALUES (101, NULL, 'uncertain');
COMMIT;
SELECT k, label FROM ice_rw ORDER BY k;
-- Interleave writes and roll a savepoint back across both tables.
CREATE TABLE ice_other (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table = 'org.sales.other', iceberg_writable = true);
BEGIN;
INSERT INTO ice_rw (k) VALUES (10);
INSERT INTO ice_other (k) VALUES (20);
SAVEPOINT pair;
DELETE FROM ice_rw;
DELETE FROM ice_other;
ROLLBACK TO pair;
INSERT INTO ice_rw (k) VALUES (11);
SELECT (SELECT sum(k) FROM ice_rw), (SELECT sum(k) FROM ice_other);
COMMIT;
SELECT (SELECT sum(k) FROM ice_rw), (SELECT sum(k) FROM ice_other);
BEGIN;
INSERT INTO ice_conflict (k) VALUES (1);
INSERT INTO ice_other (k) VALUES (999);
COMMIT;
SELECT (SELECT sum(k) FROM ice_rw), (SELECT sum(k) FROM ice_other);
-- Neither ordering may let one transaction commit to two authorities.
CREATE TABLE local_guard (k int);
BEGIN;
INSERT INTO local_guard VALUES (1);
DELETE FROM ice_other;
COMMIT;
BEGIN;
INSERT INTO ice_other (k) VALUES (33);
INSERT INTO local_guard VALUES (2);
COMMIT;
SELECT (SELECT count(*) FROM local_guard), (SELECT sum(k) FROM ice_other);
-- A read must pin the catalog identity before staging any writes.
BEGIN;
SELECT sum(k) FROM ice_other;
SET LOCAL vexec_parquet.iceberg_catalog_token = 'different';
INSERT INTO ice_other (k) VALUES (100);
ROLLBACK;
BEGIN;
INSERT INTO ice_other (k) VALUES (101);
SET LOCAL vexec_parquet.iceberg_warehouse = '/different';
SELECT sum(k) FROM ice_other;
ROLLBACK;
BEGIN;
INSERT INTO ice_other (k,label) VALUES (100,'first'),
  (101,set_config('vexec_parquet.iceberg_catalog_url', 'http://127.0.0.1:1/v1', true));
ROLLBACK;
SELECT sum(k) FROM ice_other;
DROP TABLE local_guard, ice_rw, ice_conflict, ice_uncertain, ice_other;

-- An aborted CREATE leaves no table metadata. Reusing a live root fails.
SELECT :'data' || '/new-table' AS fresh \gset
BEGIN;
CREATE TABLE ice_new (k int) USING vexec_parquet WITH (iceberg_create = :'fresh');
ROLLBACK;
CREATE TABLE ice_new (k bigint NOT NULL, amount numeric(10,2), label text) USING vexec_parquet
  WITH (iceberg_create = :'fresh');
SELECT count(*) FROM ice_new;
INSERT INTO ice_new VALUES (1, 9.50, 'first'), (2, 10.25, NULL);
UPDATE ice_new SET amount = amount + 1 WHERE k = 1;
CREATE TABLE ice_again (k bigint) USING vexec_parquet WITH (iceberg_create = :'fresh');
SELECT * FROM ice_new ORDER BY k;
DROP TABLE ice_new;
CREATE TABLE ice_init_s3 (k int) USING vexec_parquet
  WITH (iceberg_create = 's3://testbucketcdw/new-iceberg/');
INSERT INTO ice_init_s3 SELECT generate_series(1, 2048);
SELECT count(*), sum(k) FROM ice_init_s3;
DROP TABLE ice_init_s3;

-- Projected appends omit nullable fields. Never lose hidden values on UPDATE.
CREATE TABLE ice_part (k bigint) USING vexec_parquet
  WITH (iceberg_metadata = :'initial', iceberg_writable = true);
INSERT INTO ice_part VALUES (11), (12);
UPDATE ice_part SET k = 1;
DELETE FROM ice_part WHERE k = 12;
SELECT option_value AS partial FROM pg_options_to_table(
  (SELECT reloptions FROM pg_class WHERE oid = 'ice_part'::regclass))
  WHERE option_name = 'iceberg_metadata' \gset
CREATE TABLE ice_full (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_metadata = :'partial');
SELECT k, d IS NULL, label IS NULL FROM ice_full;
DROP TABLE ice_full, ice_part;

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS hstore;
RESET client_min_messages;
SELECT :'data' || '/nested-table' AS nested \gset
CREATE TABLE ice_nest (k int, a integer[], b bigint[], m hstore) USING vexec_parquet
  WITH (iceberg_create = :'nested');
INSERT INTO ice_nest VALUES (1, '{1,NULL,3}', '{}', 'a=>one,b=>NULL'),
  (2, NULL, '{12345678910}', ''), (3, '{}', NULL, NULL);
INSERT INTO ice_nest VALUES (4, '{{1},{2}}');
UPDATE ice_nest SET a = '{9}' WHERE k = 2;
SELECT * FROM ice_nest ORDER BY k;
DROP TABLE ice_nest;

SELECT :'meta' || 'partitioned.metadata.json' AS partitioned \gset
CREATE TABLE ice_split (d date, k bigint, label text) USING vexec_parquet
  WITH (iceberg_metadata = :'partitioned', iceberg_writable = true);
INSERT INTO ice_split VALUES
  ('1969-12-31', -1, 'éñA'), (NULL, NULL, NULL), ('2001-01-01', 4, 'B'),
  ('1969-12-01', -1, 'éñC'), ('2001-01-10', 4, 'B'), (NULL, NULL, NULL);
SELECT count(*), sum(rows) FROM vexec_parquet.files('ice_split');
SELECT * FROM ice_split WHERE k < 0 ORDER BY d;
UPDATE ice_split SET d = '2026-01-01', k = 3 WHERE k = -1 OR label IS NULL;
DELETE FROM ice_split WHERE label IS NULL OR d = '2001-01-01';
SELECT * FROM ice_split ORDER BY k, label;
DROP TABLE ice_split;

-- Carry the v1 direct manifest array into a list, then reuse the list.
CREATE TABLE ice_v1 (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_metadata = :'legacy', iceberg_writable = true);
INSERT INTO ice_v1 VALUES (100000, '2026-01-01', 'v1');
INSERT INTO ice_v1 VALUES (100001, '2026-01-02', 'v1');
SELECT count(*), max(k), count(label) FROM ice_v1;
DELETE FROM ice_v1 WHERE k = 100001;
SELECT k FROM ice_v1 WHERE k >= 100000 ORDER BY k;
DROP TABLE ice_v1;

-- Widen smallint to Iceberg int, and write a range-checked bigint into that int.
SELECT :'data' || '/integers' AS integers \gset
CREATE TABLE ice_small (k smallint) USING vexec_parquet WITH (iceberg_create = :'integers');
INSERT INTO ice_small VALUES (-32768), (NULL), (32767);
SELECT option_value AS intmeta FROM pg_options_to_table(
  (SELECT reloptions FROM pg_class WHERE oid = 'ice_small'::regclass))
  WHERE option_name = 'iceberg_metadata' \gset
DROP TABLE ice_small;
CREATE TABLE ice_large (k bigint) USING vexec_parquet
  WITH (iceberg_metadata = :'intmeta', iceberg_writable = true);
INSERT INTO ice_large VALUES (2147483647);
INSERT INTO ice_large VALUES (1), (2147483648);
SELECT count(*), sum(k), max(k) FROM ice_large;
DROP TABLE ice_large;
CREATE TABLE ice_promote (k int) USING vexec_parquet
  WITH (iceberg_metadata = :'initial', iceberg_writable = true);
INSERT INTO ice_promote VALUES (-2147483648), (2147483647);
SELECT * FROM ice_promote ORDER BY k;
DROP TABLE ice_promote;

-- Creation uses pg_lake's transform syntax, with Iceberg field IDs assigned here.
SELECT :'data' || '/new-partitions' AS parts \gset
CREATE TABLE ice_invalid (k bigint) USING vexec_parquet
  WITH (iceberg_partition_by = 'bucket(0, k)', iceberg_create = :'parts');
CREATE TABLE ice_partitioned (k bigint, ts timestamptz, region text) USING vexec_parquet
  WITH (iceberg_partition_by = 'region, hour(ts), truncate(10, k)', iceberg_create = :'parts');
INSERT INTO ice_partitioned VALUES
  (-10, '1969-12-31 23:08:01+00', 'west'), (0, '1970-01-01 00:00:00+00', 'east'),
  (-1, '1969-12-31 23:59:59+00', 'west'), (-2, '1970-01-01 00:00:00+00', 'west');
SELECT count(*), sum(rows) FROM vexec_parquet.files('ice_partitioned');
DELETE FROM ice_partitioned WHERE k < -1;
SELECT k, region FROM ice_partitioned ORDER BY k;
DROP TABLE ice_partitioned;

-- Per-file bounds must describe the selected partition, even when rows
-- are interleaved. Read a range before files() can warm the footer cache.
SET max_parallel_workers_per_gather = 0;
SET vexec.mode = force;
SET vexec_parquet.enable_pruning = on;
SELECT :'data' || '/interleaved' AS interleaved \gset
CREATE TABLE ice_interleaved (k bigint, d date, payload text) USING vexec_parquet
  WITH (iceberg_create = :'interleaved', iceberg_partition_by = 'truncate(10000, k)');
INSERT INTO ice_interleaved
  SELECT (i%16)*10000 + (i/16), DATE '2022-01-01'+i%31, 'test-' || i
  FROM generate_series(0,159999) i;
SELECT count(*) FROM vexec_parquet.read_stats(true);
SELECT count(*), sum(k) FROM ice_interleaved WHERE k BETWEEN 29001 AND 29010;
SELECT footers_read FROM vexec_parquet.read_stats(true);
SELECT count(*), sum(rows) FROM vexec_parquet.files('ice_interleaved');
UPDATE ice_interleaved SET k = k + 1000000 WHERE k%1000 = 42;
DELETE FROM ice_interleaved WHERE k%1000 = 99;
SELECT count(*), sum(k), count(DISTINCT k) FROM ice_interleaved;
DROP TABLE ice_interleaved;
