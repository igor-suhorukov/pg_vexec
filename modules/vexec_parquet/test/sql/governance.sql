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
