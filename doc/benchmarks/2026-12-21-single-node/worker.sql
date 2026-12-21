-- SPDX-License-Identifier: Apache-2.0
-- Run in the Parquet test database with the local Iceberg REST fixture.
-- VPQ_TEST_DATA and VPQ_TEST_REST come from test/vexec/parquet.sh.
\set ON_ERROR_STOP on
\getenv catalog VPQ_TEST_REST
\getenv data VPQ_TEST_DATA
SET vexec_parquet.iceberg_catalog_url = :'catalog';
SET vexec_parquet.iceberg_warehouse = :'data';
SET vexec_parquet.iceberg_catalog_token = 'test-token';
SET vexec.mode = force;
SET min_parallel_table_scan_size = 0;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET max_parallel_workers_per_gather = 2;
CREATE TABLE parallel_policy (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table='org.sales.policy');
ALTER TABLE parallel_policy SET (parallel_workers=2);
-- Run each statement at top level with its own parallel workers.
-- Every line should give 23, 253, 0, XXXXXXXX.
SELECT 'SELECT count(*),sum(k),count(d),max(label) FROM parallel_policy'
FROM generate_series(1,300) \gexec
DROP TABLE parallel_policy;
