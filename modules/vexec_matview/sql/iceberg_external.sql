-- SPDX-License-Identifier: Apache-2.0
-- Refresh a local Iceberg destination from a versioned external source.
\set ON_ERROR_STOP on
SELECT :'root'||'/iceberg/metadata/table.metadata.json' AS metadata,
       :'root'||'/published-days' AS local_days,
       :'root'||'/published-diff' AS local_diff \gset
CREATE TABLE ice_input(k bigint,d date) USING vexec_parquet
    WITH (iceberg_metadata=:'metadata',iceberg_snapshot_id='100');
CREATE MATERIALIZED VIEW ice_counts USING vexec_parquet
    WITH (iceberg_create=:'local_days',iceberg_partition_by='d') AS
    SELECT d,count(*) AS n FROM ice_input GROUP BY d WITH NO DATA;
SELECT vexec_matview.register_external_incremental('ice_counts','snapshot','d');
DO $$ BEGIN ASSERT (SELECT count(*) FROM ice_counts)=1; END $$;
ALTER TABLE ice_input RESET (iceberg_snapshot_id);
DO $$ BEGIN
    ASSERT vexec_matview.refresh_external_incremental('ice_counts')=7;
    ASSERT (SELECT sum(n) FROM ice_counts)=32768;
END $$;
ALTER TABLE ice_input SET (iceberg_snapshot_id='100');
SELECT vexec_matview.refresh_external('ice_counts');
DO $$ BEGIN ASSERT (SELECT sum(n) FROM ice_counts)=4096; END $$;
CREATE MATERIALIZED VIEW ice_diff USING vexec_parquet
    WITH (iceberg_create=:'local_diff') AS
    SELECT d,count(*) AS n FROM ice_input GROUP BY d WITH NO DATA;
SELECT vexec_matview.register_external_incremental('ice_diff','snapshot');
ALTER TABLE ice_input RESET (iceberg_snapshot_id);
DO $$ BEGIN
    ASSERT vexec_matview.refresh_external_incremental('ice_diff')=7;
    ASSERT (SELECT sum(n) FROM ice_diff)=32768;
END $$;
ALTER TABLE ice_input SET (iceberg_snapshot_id='100');
DO $$ BEGIN
    ASSERT vexec_matview.refresh_external_incremental('ice_diff')=0;
    ASSERT (SELECT sum(n) FROM ice_diff)=4096;
END $$;
SELECT vexec_matview.unregister('ice_diff');
DO $$ BEGIN
    ASSERT NOT EXISTS (SELECT FROM vexec_matview.destination_versions WHERE mv='ice_diff'::regclass);
    ASSERT NOT EXISTS (SELECT FROM vexec_matview.destination_objects WHERE mv='ice_diff'::regclass);
END $$;
