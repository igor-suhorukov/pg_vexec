-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
SET vexec_parquet.iceberg_catalog_url = :'catalog';
SET vexec_parquet.iceberg_warehouse = :'root';
SET vexec_parquet.iceberg_catalog_token = 'test-token';
CREATE TABLE publish_input(k bigint,d date,label text);
INSERT INTO publish_input VALUES(3,'2026-01-02','three'),(9,NULL,NULL);
CREATE MATERIALIZED VIEW publish_view AS SELECT k,d,label FROM publish_input WITH NO DATA;
SELECT vexec_matview.register('publish_view');
CREATE TABLE publish_output(k bigint,d date,label text) USING vexec_parquet
  WITH (iceberg_table='org.sales.write',iceberg_writable=true);
SELECT vexec_matview.publish_iceberg('publish_view','publish_output');
SELECT vexec_matview.publish_iceberg('publish_view','publish_output');
DO $$ BEGIN
    ASSERT NOT EXISTS ((TABLE publish_view EXCEPT ALL TABLE publish_output)
                   UNION ALL (TABLE publish_output EXCEPT ALL TABLE publish_view));
END $$;

CREATE TABLE publish_conflict(k bigint,d date,label text) USING vexec_parquet
  WITH (iceberg_table='org.sales.conflict',iceberg_writable=true);
BEGIN;
SELECT vexec_matview.publish_iceberg('publish_view','publish_conflict');
-- The mock catalog rejects the optimistic commit with HTTP 409.
\set ON_ERROR_STOP off
COMMIT;
\set conflict :SQLSTATE
\set ON_ERROR_STOP on
SELECT :'conflict'='40001' AS retryable \gset
\if :retryable
\else
    DO $$ BEGIN RAISE EXCEPTION 'expected a retryable catalog conflict'; END $$;
\endif
DO $$ BEGIN
    ASSERT NOT EXISTS ((TABLE publish_view EXCEPT ALL TABLE publish_output)
                   UNION ALL (TABLE publish_output EXCEPT ALL TABLE publish_view));
END $$;
INSERT INTO publish_input VALUES(4,NULL,'pending');
DO $$ BEGIN
    PERFORM vexec_matview.publish_iceberg('publish_view','publish_output');
    RAISE EXCEPTION 'stale materialization was published';
EXCEPTION WHEN object_not_in_prerequisite_state THEN NULL;
END $$;
