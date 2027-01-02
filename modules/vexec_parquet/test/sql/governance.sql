-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
\getenv catalog VPQ_TEST_REST
\getenv data VPQ_TEST_DATA
SET compute_query_id = on;
SET vexec_parquet.iceberg_audit = on;
SET vexec_parquet.iceberg_catalog_url = :'catalog';
SET vexec_parquet.iceberg_warehouse = :'data';
SET vexec_parquet.iceberg_token_directory = :'data';
SELECT :'data' || '/' || current_user::regrole::oid AS login_path,
       :'data' || '/' || 'regress_vpq_user'::regrole::oid AS other_path \gset
COPY (SELECT 'personal-token') TO :'login_path';
COPY (SELECT 'denied-token') TO :'other_path';
\setenv TOKEN_ONE :login_path
\setenv TOKEN_TWO :other_path
\! chmod 600 "$TOKEN_ONE" "$TOKEN_TWO"
CREATE TABLE personal (new_key bigint) USING vexec_parquet WITH (iceberg_table='org.sales.personal');
GRANT SELECT ON personal TO regress_vpq_user;
BEGIN;
SET LOCAL ROLE regress_vpq_user;
SELECT count(*) FROM personal;
RESET ROLE;
SET SESSION AUTHORIZATION regress_vpq_user;
SELECT count(*) FROM personal;
ROLLBACK;
SET SESSION AUTHORIZATION regress_vpq_user;
SELECT count(*) FROM personal;
RESET SESSION AUTHORIZATION;
DROP TABLE personal;
RESET vexec_parquet.iceberg_token_directory;
SET vexec_parquet.iceberg_catalog_token = 'test-token';
CREATE TABLE secured (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table='org.sales.policy');
SET vexec.mode = off;
SELECT count(*), sum(k), count(d), min(label) FROM secured;
SELECT count(*) FROM secured WHERE label = 'row-1' OR d IS NOT NULL;
SELECT count(*) FROM secured WHERE ctid = '(0,24)';
SELECT count(*) FROM vexec_parquet.files('secured');
SET vexec.mode = force;
SELECT count(*), sum(k), count(d), min(label) FROM secured;
SELECT count(*) FROM secured WHERE label = 'XXXXXXXX' AND d IS NULL;
SET min_parallel_table_scan_size = 0;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET max_parallel_workers_per_gather = 2;
ALTER TABLE secured SET (parallel_workers=2);
SELECT count(*), sum(k), count(d), max(label) FROM secured;
-- Reuse the same plans and physical files after credential rotation.
-- Only a new transaction may observe the updated policy.
RESET vexec_parquet.iceberg_catalog_token;
SET vexec_parquet.iceberg_token_directory = :'data';
PREPARE totals AS SELECT count(*), min(label), max(k) FROM secured;
PREPARE point AS SELECT k, label FROM secured WHERE ctid = '(0,24)';
BEGIN;
EXECUTE totals;
EXECUTE point;
COPY (SELECT 'test-token') TO :'login_path';
EXECUTE totals;
COMMIT;
EXECUTE totals;
EXECUTE point;
COPY (SELECT 'personal-token') TO :'login_path';
EXECUTE totals;
EXECUTE point;
DEALLOCATE totals;
DEALLOCATE point;
RESET vexec_parquet.iceberg_token_directory;
SET vexec_parquet.iceberg_catalog_token = 'test-token';
CREATE TABLE none_visible (k bigint) USING vexec_parquet WITH (iceberg_table='org.sales.policynone');
SELECT count(*) FROM none_visible;
CREATE TABLE duplicate_mask (k bigint) USING vexec_parquet WITH (iceberg_table='org.sales.policyduplicate');
DROP TABLE secured, none_visible;
CREATE TABLE partial_policy (k bigint) USING vexec_parquet WITH (iceberg_table='org.sales.policy');
SELECT count(*), max(k) FROM partial_policy;
DROP TABLE partial_policy;
SELECT vexec_parquet.iceberg_column_list('org.sales.versions');
SELECT vexec_parquet.import_iceberg('org.sales.policy', 'public', 'Imported Events');
SELECT count(*), min(label), max(k) FROM "Imported Events";
CREATE TABLE "report""daily" (n bigint);
SET vexec_parquet.lineage_namespace = 'postgres://demo';
INSERT INTO "report""daily" SELECT count(*) FROM "Imported Events";
RESET vexec_parquet.lineage_namespace;
DROP TABLE "report""daily";
DROP TABLE "Imported Events";
SET ROLE regress_vpq_user;
SELECT vexec_parquet.iceberg_column_list('org.sales.versions');
RESET ROLE;
SELECT replace(:'catalog', '/v1/warehouse', '/catalog/v1') AS root \gset
SET vexec_parquet.iceberg_catalog_url = :'root';
SET vexec_parquet.iceberg_catalog_name = 'project/my warehouse';
SET vexec_parquet.iceberg_warehouse = 's3://vpq-test/warehouse';
SET vexec_parquet.s3_endpoint = 'http://127.0.0.1:9000';
SET vexec_parquet.s3_region = 'us-east-1';
SET vexec_parquet.s3_anonymous = on;
CREATE TABLE generic (old_key bigint) USING vexec_parquet WITH (lakekeeper_table='org.sales.parquet');
SET vexec_parquet.iceberg_vending = on;
CREATE TABLE generic (old_key bigint) USING vexec_parquet WITH (lakekeeper_table='org.sales.parquet');
ALTER TABLE generic SET (parallel_workers=2);
SELECT count(*), sum(old_key) FROM generic;
CREATE TABLE wrong_format (old_key bigint) USING vexec_parquet WITH (lakekeeper_table='org.sales.lance');
DROP TABLE generic;
