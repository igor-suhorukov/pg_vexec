-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL vexec_parquet.s3_endpoint = 'http://127.0.0.1:9000';
SET LOCAL vexec_parquet.s3_access_key_id = 'test';
SET LOCAL vexec_parquet.s3_secret_access_key = 'test';
SET LOCAL vexec_parquet.s3_region = 'us-east-1';
SELECT :'root'||'/*.parquet' AS glob \gset
CREATE TABLE file_data(old_key bigint) USING vexec_parquet WITH(location=:'glob');
CREATE TABLE s3_data(old_key bigint) USING vexec_parquet WITH(location='s3://vpq-test/data/*.parquet');
CREATE MATERIALIZED VIEW file_sum AS SELECT sum(old_key) FROM file_data;
CREATE MATERIALIZED VIEW s3_sum AS SELECT sum(old_key) FROM s3_data;
SELECT vexec_matview.register_external('file_sum','manifest');
SELECT vexec_matview.register_external('s3_sum','manifest');
ANALYZE file_sum;
ANALYZE s3_sum;
SET LOCAL vexec_matview.enabled=on;
PREPARE local_sum AS SELECT sum(old_key) FROM file_data;
CREATE FUNCTION pg_temp.check_file(expected boolean, total bigint) RETURNS void LANGUAGE plpgsql AS $$
DECLARE p json; n bigint;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE local_sum' INTO p;
    ASSERT (p::text LIKE '%"Relation Name": "file_sum"%')=expected, p::text;
    EXECUTE 'EXECUTE local_sum' INTO n;
    ASSERT n=total;
END $$;
SELECT pg_temp.check_file(true,8386560);
DO $$
DECLARE p json;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON) SELECT sum(old_key) FROM s3_data' INTO p;
    ASSERT p::text LIKE '%"Relation Name": "s3_sum"%', p::text;
END $$;
\! cp "$MV_FILES/iceberg/data/part-2.parquet" "$MV_FILES/second.parquet"
SELECT pg_temp.check_file(false,33550336);
SELECT vexec_matview.refresh_external('file_sum');
ANALYZE file_sum;
SELECT pg_temp.check_file(true,33550336);
SELECT vexec_matview.unregister('file_sum');
SELECT vexec_matview.register_external('file_sum','immutable_manifest');
ANALYZE file_sum;
SELECT pg_temp.check_file(true,33550336);
\! mv "$MV_FILES/second.parquet" "$MV_FILES/archived"
SELECT pg_temp.check_file(false,8386560);
DEALLOCATE local_sum;
ROLLBACK;
