-- SPDX-License-Identifier: Apache-2.0
-- Run with a private, empty local directory or S3 prefix as target_root.
\set ON_ERROR_STOP on
CREATE TABLE ice_sales(k int, x int);
INSERT INTO ice_sales SELECT i%10,i FROM generate_series(1,10000) i;
CREATE MATERIALIZED VIEW ice_totals USING vexec_parquet
  WITH (iceberg_create=:'target_root', iceberg_partition_by='k') AS
  SELECT k,sum(x) AS total FROM ice_sales GROUP BY k WITH NO DATA;
DO $$ BEGIN
    ASSERT vexec_matview.destination('ice_totals')='iceberg';
    ASSERT NOT (SELECT relispopulated FROM pg_class WHERE oid='ice_totals'::regclass);
END $$;

SELECT vexec_matview.register_incremental('ice_totals','k');
DO $$ BEGIN ASSERT (SELECT sum(total) FROM ice_totals)=50005000; END $$;
BEGIN;
DELETE FROM ice_sales;
SELECT vexec_matview.refresh_destination('ice_totals');
DO $$ BEGIN ASSERT NOT EXISTS (SELECT FROM ice_totals); END $$;
ROLLBACK;
INSERT INTO ice_sales VALUES(1,10);
SELECT vexec_matview.refresh_destination('ice_totals');
DO $$ BEGIN ASSERT (SELECT sum(total) FROM ice_totals)=50005010; END $$;
