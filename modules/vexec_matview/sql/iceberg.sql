-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
BEGIN;
SELECT :'root'||'/iceberg/metadata/table.metadata.json' AS metadata \gset
CREATE TABLE snap_data(k bigint,d date) USING vexec_parquet WITH(iceberg_metadata=:'metadata');
CREATE MATERIALIZED VIEW snap_groups AS SELECT d,sum(k) FROM snap_data GROUP BY d;
SELECT vexec_matview.register_external('snap_groups','snapshot');
ANALYZE snap_groups;
SET LOCAL vexec_matview.enabled=on;
PREPARE snap_report AS SELECT sum(k) FROM snap_data;
CREATE FUNCTION pg_temp.check_snapshot(expected boolean) RETURNS void LANGUAGE plpgsql AS $$
DECLARE p json; baseline numeric; actual numeric;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE snap_report' INTO p;
    ASSERT (p::text LIKE '%"Relation Name": "snap_groups"%')=expected, p::text;
    EXECUTE 'EXECUTE snap_report' INTO actual;
    PERFORM set_config('vexec_matview.enabled','off',true);
    EXECUTE 'SELECT sum(k) FROM snap_data' INTO baseline;
    PERFORM set_config('vexec_matview.enabled','on',true);
    ASSERT actual IS NOT DISTINCT FROM baseline;
END $$;
SELECT pg_temp.check_snapshot(true);
ALTER TABLE snap_data SET (iceberg_snapshot_id='100');
SELECT pg_temp.check_snapshot(false);
SELECT vexec_matview.refresh_external('snap_groups');
ANALYZE snap_groups;
DISCARD PLANS;
SELECT pg_temp.check_snapshot(true);
DEALLOCATE snap_report;
ROLLBACK;
