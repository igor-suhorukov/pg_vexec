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

BEGIN;
INSERT INTO ice_sales VALUES(3,100);
DO $$ BEGIN
    ASSERT vexec_matview.refresh_incremental('ice_totals')=1;
    ASSERT (SELECT sum(total) FROM ice_totals)=50005110;
END $$;
ROLLBACK;
DO $$ BEGIN ASSERT (SELECT sum(total) FROM ice_totals)=50005010; END $$;
UPDATE ice_sales SET k=12 WHERE k=2;
INSERT INTO ice_sales VALUES(NULL,34);
DO $$ BEGIN
    ASSERT vexec_matview.refresh_incremental('ice_totals')=2;
    ASSERT NOT EXISTS ((SELECT k,sum(x) FROM ice_sales GROUP BY k EXCEPT ALL TABLE ice_totals)
           UNION ALL (TABLE ice_totals EXCEPT ALL SELECT k,sum(x) FROM ice_sales GROUP BY k));
END $$;
DELETE FROM ice_sales WHERE k IS NULL;
DO $$ BEGIN
    ASSERT vexec_matview.refresh_incremental('ice_totals')=0;
    ASSERT NOT EXISTS (SELECT FROM ice_totals WHERE k IS NULL);
END $$;

ANALYZE ice_sales;
ANALYZE ice_totals;
SET vexec_matview.enabled=on;
PREPARE ice_report AS SELECT sum(x) FROM ice_sales;
DO $$
DECLARE p json;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE ice_report' INTO p;
    ASSERT p::text LIKE '%"Relation Name": "ice_totals"%',p::text;
    UPDATE vexec_matview.destination_versions SET version='stale' WHERE mv='ice_totals'::regclass;
    EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE ice_report' INTO p;
    ASSERT p::text NOT LIKE '%"Relation Name": "ice_totals"%',p::text;
    ASSERT vexec_matview.refresh_incremental('ice_totals')=-1;
    ASSERT (SELECT version<>'stale' FROM vexec_matview.destination_versions WHERE mv='ice_totals'::regclass);
END $$;
DEALLOCATE ice_report;
RESET vexec_matview.enabled;

INSERT INTO ice_sales VALUES (3,150);
DO $$ BEGIN
    ASSERT vexec_matview.refresh_incremental('ice_totals')=1;
    ASSERT (SELECT files_pruned=9 FROM vexec_matview.destination_versions WHERE mv='ice_totals'::regclass);
    ASSERT (SELECT sum(total) FROM ice_totals)=50005160;
END $$;

DO $$
DECLARE old_version text;
BEGIN
    SELECT version INTO STRICT old_version FROM vexec_matview.destination_versions
        WHERE mv='ice_totals'::regclass;
    ASSERT vexec_matview.refresh_destination('ice_totals',true,old_version)=10;
    BEGIN
        PERFORM vexec_matview.refresh_destination('ice_totals',true,old_version);
        RAISE EXCEPTION 'stale refresh succeeded';
    EXCEPTION WHEN serialization_failure THEN NULL;
    END;
END $$;
REFRESH MATERIALIZED VIEW ice_totals;
REFRESH MATERIALIZED VIEW CONCURRENTLY ice_totals;
DO $$ BEGIN ASSERT (SELECT sum(total) FROM ice_totals)=50005160; END $$;

-- Compaction preserves pending changes and never consumes unseen source rows.
INSERT INTO ice_sales VALUES(3,40);
DO $$ BEGIN
    ASSERT vexec_matview.compact_iceberg('ice_totals')=10;
    ASSERT (SELECT sum(total) FROM ice_totals)=50005160;
    ASSERT vexec_matview.cleanup_iceberg('ice_totals')=0;
    ASSERT vexec_matview.refresh_incremental('ice_totals')=1;
    ASSERT (SELECT sum(total) FROM ice_totals)=50005200;
END $$;
BEGIN;
SELECT vexec_matview.compact_iceberg('ice_totals',true);
DO $$ BEGIN ASSERT vexec_matview.cleanup_iceberg('ice_totals')>0; END $$;
ROLLBACK;
DO $$ BEGIN
    ASSERT vexec_matview.cleanup_iceberg('ice_totals')=0;
    ASSERT (SELECT sum(total) FROM ice_totals)=50005200;
END $$;
SELECT vexec_matview.compact_iceberg('ice_totals',true);
BEGIN;
DO $$ BEGIN ASSERT vexec_matview.cleanup_iceberg('ice_totals')>0; END $$;
ROLLBACK;
DO $$ BEGIN ASSERT vexec_matview.cleanup_iceberg('ice_totals')>0; END $$;
DO $$ BEGIN
    ASSERT vexec_matview.cleanup_iceberg('ice_totals')=0;
    ASSERT (SELECT sum(total) FROM ice_totals)=50005200;
END $$;
