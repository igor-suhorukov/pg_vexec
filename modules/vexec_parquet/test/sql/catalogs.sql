\pset format unaligned
\getenv catalog VPQ_TEST_REST
\getenv data VPQ_TEST_DATA
SELECT replace(:'catalog', '/v1/warehouse', '') AS base \gset
SET vexec_parquet.iceberg_warehouse = :'data';
SET vexec_parquet.iceberg_catalog_token = 'test-token';
-- Lakekeeper resolves the logical warehouse to a UUID prefix.
SELECT :'base' || '/catalog/v1' AS lakekeeper \gset
SET vexec_parquet.iceberg_catalog_url = :'lakekeeper';
SET vexec_parquet.iceberg_catalog_name = 'project/my warehouse';
CREATE TABLE discovered (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table = 'org.sales.discovered', iceberg_writable = true);
INSERT INTO discovered (k) VALUES (11);
SELECT k FROM discovered;
BEGIN;
SELECT k FROM discovered;
SET LOCAL vexec_parquet.iceberg_catalog_name = 'different';
SELECT k FROM discovered;
ROLLBACK;
SET vexec_parquet.iceberg_catalog_name = 'bad';
SELECT k FROM discovered;
SET vexec_parquet.iceberg_catalog_name = 'project/my warehouse';
CREATE TABLE restricted (k bigint) USING vexec_parquet WITH (iceberg_table='org.sales.restricted');
DROP TABLE discovered;

-- Polaris realm is required on every request. Preserve the encoded override.
SELECT :'base' || '/api/catalog/v1' AS polaris \gset
SET vexec_parquet.iceberg_catalog_url = :'polaris';
SET vexec_parquet.iceberg_catalog_name = 'team sales';
CREATE TABLE polaris (k bigint) USING vexec_parquet WITH (iceberg_table='org.sales.discovered');
SET vexec_parquet.iceberg_catalog_realm = 'POLARIS';
CREATE TABLE polaris (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table='org.sales.discovered', iceberg_writable=true);
INSERT INTO polaris (k) VALUES (12);
SELECT sum(k) FROM polaris;
BEGIN;
SELECT sum(k) FROM polaris;
SET LOCAL vexec_parquet.iceberg_catalog_realm = 'ANOTHER';
SELECT sum(k) FROM polaris;
ROLLBACK;
SET vexec_parquet.iceberg_catalog_name = 'invalid';
SELECT sum(k) FROM polaris;
RESET vexec_parquet.iceberg_catalog_realm;
DROP TABLE polaris;

-- Gravitino's default catalog has no prefix. It advertises no atomic batch.
SELECT :'base' || '/iceberg/v1' AS gravitino \gset
SET vexec_parquet.iceberg_catalog_url = :'gravitino';
RESET vexec_parquet.iceberg_catalog_name;
SET vexec_parquet.iceberg_discovery = on;
CREATE TABLE grav (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table='org.sales.discovered', iceberg_writable=true);
CREATE TABLE grav_other (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table='org.sales.other', iceberg_writable=true);
BEGIN;
INSERT INTO grav (k) VALUES (999);
INSERT INTO grav_other (k) VALUES (1000);
ROLLBACK;
SELECT sum(k) FROM grav;
SET vexec_parquet.iceberg_catalog_name = 'reports';
INSERT INTO grav (k) VALUES (13);
SELECT sum(k) FROM grav;
CREATE TABLE grav_policy (k bigint) USING vexec_parquet WITH (iceberg_table='org.sales.restricted');
DROP TABLE grav, grav_other;

-- Iceberg refs share a catalog pin but resolve their own snapshot and schema.
CREATE TABLE release (k bigint) USING vexec_parquet
  WITH (iceberg_table='org.sales.versions', iceberg_ref='release');
CREATE TABLE review (new_key bigint) USING vexec_parquet
  WITH (iceberg_table='org.sales.versions', iceberg_ref='review');
SELECT (SELECT sum(k) FROM release), (SELECT sum(new_key) FROM review);
ALTER TABLE review SET (iceberg_ref='missing');
ALTER TABLE review SET (iceberg_snapshot_id=100);
ALTER TABLE review SET (iceberg_writable=true);
ALTER TABLE review RESET (iceberg_ref);
SELECT count(*) FROM review;
DROP TABLE release, review;
