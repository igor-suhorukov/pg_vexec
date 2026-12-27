-- SPDX-License-Identifier: Apache-2.0
-- Run with -v target_root=... against a fresh database with all three
-- extensions loaded and an unused local directory or S3 prefix.
\set ON_ERROR_STOP on
\if :{?rows}
\else
    \set rows 1000000
\endif
CREATE TABLE bench_events(k int, amount int);
INSERT INTO bench_events SELECT n%1000, n%997 FROM generate_series(1,:rows) n;
CREATE MATERIALIZED VIEW bench_totals USING vexec_parquet
  WITH (iceberg_create=:'target_root',iceberg_partition_by='truncate(100, k)') AS
  SELECT k,sum(amount) AS total FROM bench_events GROUP BY k WITH NO DATA;
ANALYZE bench_events;

\timing on
SELECT vexec_matview.register_incremental('bench_totals','k');
ANALYZE bench_totals;
SET vexec_matview.enabled=off;
EXPLAIN (ANALYZE, BUFFERS, TIMING OFF) SELECT sum(amount) FROM bench_events;
SET vexec_matview.enabled=on;
EXPLAIN (ANALYZE, BUFFERS, TIMING OFF) SELECT sum(amount) FROM bench_events;
SET vexec_matview.enabled=off;
INSERT INTO bench_events VALUES(23,41);
SELECT vexec_matview.refresh_incremental('bench_totals') AS rows_replaced;
SELECT files_pruned FROM vexec_matview.destination_versions WHERE mv='bench_totals'::regclass;
\timing off
DO $$ BEGIN
    ASSERT NOT EXISTS (
        (SELECT k,sum(amount) FROM bench_events GROUP BY k EXCEPT ALL TABLE bench_totals)
        UNION ALL (TABLE bench_totals EXCEPT ALL SELECT k,sum(amount) FROM bench_events GROUP BY k)
    );
END $$;
\timing on
SELECT vexec_matview.refresh_destination('bench_totals') AS rows_rebuilt;
\timing off
DO $$ BEGIN
    ASSERT (SELECT sum(total) FROM bench_totals)=(SELECT sum(amount) FROM bench_events);
END $$;
RESET vexec_matview.enabled;
