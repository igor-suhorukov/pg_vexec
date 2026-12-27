-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL vexec_matview.enabled=off;
SELECT :'root'||'/*.parquet' AS glob, :'root'||'/iceberg/metadata/table.metadata.json' AS metadata \gset
CREATE TABLE delta_files(old_key bigint,d date) USING vexec_parquet WITH(location=:'glob');
CREATE MATERIALIZED VIEW file_days AS SELECT d,sum(old_key) AS total FROM delta_files GROUP BY d;
CREATE UNIQUE INDEX ON file_days(d);
SELECT vexec_matview.register_external_incremental('file_days','manifest','d');
CREATE TEMP TABLE original AS SELECT ctid AS tid,d FROM file_days;
DO $$ BEGIN ASSERT vexec_matview.refresh_external_incremental('file_days')=0; END $$;
\! cp "$MV_FILES/iceberg/data/part-2.parquet" "$MV_FILES/second.parquet"
SAVEPOINT retry;
DO $$ BEGIN ASSERT vexec_matview.refresh_external_incremental('file_days')=1; END $$;
ROLLBACK TO retry;
DO $$ BEGIN ASSERT vexec_matview.refresh_external_incremental('file_days')=1; END $$;
DO $$ BEGIN
    ASSERT (SELECT sum(total) FROM file_days)=33550336;
    ASSERT (SELECT file_days.ctid=tid FROM file_days JOIN original USING(d));
END $$;
\! mv "$MV_FILES/second.parquet" "$MV_FILES/archived"
DO $$ BEGIN ASSERT vexec_matview.refresh_external_incremental('file_days')=0; END $$;
DO $$ BEGIN ASSERT (SELECT sum(total) FROM file_days)=8386560; END $$;
SELECT vexec_matview.mark_stale('file_days');
DO $$ BEGIN ASSERT vexec_matview.refresh_external_incremental('file_days')=0; END $$;
DO $$ BEGIN ASSERT vexec_matview.refresh_external_incremental('file_days')=0; END $$;

CREATE TABLE delta_ice(k bigint,d date) USING vexec_parquet
WITH(iceberg_metadata=:'metadata',iceberg_snapshot_id='100');
CREATE MATERIALIZED VIEW ice_days AS SELECT d,sum(k) FROM delta_ice GROUP BY d;
SELECT vexec_matview.register_external_incremental('ice_days','snapshot','d');
ALTER TABLE delta_ice RESET (iceberg_snapshot_id);
DO $$ BEGIN ASSERT vexec_matview.refresh_external_incremental('ice_days')=7; END $$;
DO $$ BEGIN
    ASSERT (SELECT count(*) FROM ice_days)=8;
    ASSERT NOT EXISTS(TABLE ice_days EXCEPT SELECT d,sum(k) FROM delta_ice GROUP BY d);
END $$;
ALTER TABLE delta_ice SET (iceberg_snapshot_id='100');
DO $$ BEGIN ASSERT vexec_matview.refresh_external_incremental('ice_days')=0; END $$;
DO $$ BEGIN ASSERT (SELECT count(*) FROM ice_days)=1; END $$;
-- Wide ranges keep their bounds and do not require a table swap.
CREATE MATERIALIZED VIEW ice_keys AS SELECT k,count(*) FROM delta_ice GROUP BY k;
SELECT vexec_matview.register_external_incremental('ice_keys','snapshot','k');
ALTER TABLE delta_ice RESET (iceberg_snapshot_id);
DO $$
DECLARE oldfile oid := pg_relation_filenode('ice_keys');
BEGIN
    ASSERT vexec_matview.refresh_external_incremental('ice_keys')=28672;
    ASSERT pg_relation_filenode('ice_keys')=oldfile;
END $$;
DO $$ BEGIN ASSERT (SELECT count(*) FROM ice_keys)=32768; END $$;
SELECT vexec_matview.unregister('ice_keys');
DO $$ BEGIN ASSERT NOT EXISTS (SELECT FROM vexec_matview.external_keys WHERE mv='ice_keys'::regclass); END $$;
ROLLBACK;
