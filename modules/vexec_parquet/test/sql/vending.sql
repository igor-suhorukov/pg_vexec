-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
\getenv catalog VPQ_TEST_REST
SET vexec_parquet.iceberg_catalog_url = :'catalog';
SET vexec_parquet.iceberg_catalog_token = 'test-token';
SET vexec_parquet.iceberg_warehouse = 's3://vpq-test';
SET vexec_parquet.iceberg_vending = on;
SET vexec_parquet.s3_endpoint = 'http://127.0.0.1:9000';
SET vexec_parquet.s3_region = 'us-east-1';
-- Server-side anonymous access cannot read or write these objects.
SET vexec_parquet.s3_anonymous = on;
CREATE TABLE vend (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table='org.sales.vend', iceberg_writable=true);
BEGIN;
INSERT INTO vend (k) VALUES (41), (42);
UPDATE vend SET k = 43 WHERE k = 41;
SELECT sum(k) FROM vend;
ROLLBACK;
SELECT count(*) FROM vend;
CREATE TABLE legacy_vend (k bigint) USING vexec_parquet WITH (iceberg_table='org.sales.vendlegacy');
SELECT count(*) FROM legacy_vend;
CREATE TABLE bad (k bigint) USING vexec_parquet WITH (iceberg_table='org.sales.vendwrong');
CREATE TABLE bad (k bigint) USING vexec_parquet WITH (iceberg_table='org.sales.vendexpired');
CREATE TABLE bad (k bigint) USING vexec_parquet WITH (iceberg_table='org.sales.vendmissing');
DROP TABLE vend, legacy_vend;
