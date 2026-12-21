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
