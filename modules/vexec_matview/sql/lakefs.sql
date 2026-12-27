-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
SELECT replace(:'catalog','/v1/warehouse','/api/v1') AS api \gset
SET vexec_parquet.lakefs_api_url = :'api';
SET vexec_parquet.lakefs_token = 'lakefs-test';
SET vexec_parquet.s3_endpoint = 'http://127.0.0.1:9000';
SET vexec_parquet.s3_access_key_id = 'test';
SET vexec_parquet.s3_secret_access_key = 'test';
SET vexec_parquet.s3_region = 'us-east-1';
SET vexec_matview.enabled=on;
BEGIN;
CREATE TABLE branch_data(old_key bigint) USING vexec_parquet
WITH (location='s3://vpq-repo/events/*.parquet', lakefs_ref='branch:main');
CREATE MATERIALIZED VIEW branch_sum AS SELECT sum(old_key) FROM branch_data WITH NO DATA;
SELECT vexec_matview.register_external('branch_sum','commit');
ANALYZE branch_sum;
PREPARE branch_total AS SELECT sum(old_key) FROM branch_data;
CREATE FUNCTION pg_temp.check_commit(expected boolean, amount bigint) RETURNS void LANGUAGE plpgsql AS $$
DECLARE p json; actual bigint;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE branch_total' INTO p;
    ASSERT (p::text LIKE '%"Relation Name": "branch_sum"%')=expected, p::text;
    EXECUTE 'EXECUTE branch_total' INTO actual;
    ASSERT actual=amount;
END $$;
-- The catalog moves the branch after the first lookup.
SELECT pg_temp.check_commit(true,8386560);
COMMIT;
SELECT pg_temp.check_commit(false,25163776);
SELECT vexec_matview.refresh_external('branch_sum');
ANALYZE branch_sum;
DISCARD PLANS;
SELECT pg_temp.check_commit(true,25163776);
DEALLOCATE branch_total;
DROP MATERIALIZED VIEW branch_sum;
DROP TABLE branch_data;
