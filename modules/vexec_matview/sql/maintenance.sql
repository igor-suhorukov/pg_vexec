-- SPDX-License-Identifier: Apache-2.0
CREATE EXTENSION vexec_matview;
CREATE TABLE mv_events ("day key" integer, x bigint);
INSERT INTO mv_events SELECT i, 1 FROM generate_series(1,30000) i;
CREATE MATERIALIZED VIEW mv_days AS
SELECT "day key" AS d, sum(x) AS s FROM mv_events GROUP BY "day key" WITH NO DATA;
DO $$
DECLARE
    ddl text;
    scans bigint;
BEGIN
    PERFORM vexec_matview.register_incremental('mv_days','day key');
    ASSERT (SELECT count(*) FROM vexec_matview.index_advice('mv_days')) = 2;
    FOR ddl IN SELECT * FROM vexec_matview.index_advice('mv_days') LOOP
        EXECUTE ddl;
    END LOOP;
    ASSERT NOT EXISTS (SELECT FROM vexec_matview.index_advice('mv_days'));
    ANALYZE mv_days;
    SELECT seq_tup_read INTO scans FROM pg_stat_xact_user_tables WHERE relname='mv_days';
    INSERT INTO mv_events VALUES (33,3),(NULL,7);
    ASSERT vexec_matview.refresh_incremental('mv_days') = 2;
    ASSERT (SELECT seq_tup_read FROM pg_stat_xact_user_tables WHERE relname='mv_days') = scans;
    ASSERT (SELECT s FROM mv_days WHERE d=33) = 4;
    DELETE FROM mv_events WHERE "day key" IS NULL;
    ASSERT vexec_matview.refresh_incremental('mv_days') = 0;
    ASSERT NOT EXISTS (SELECT FROM mv_days WHERE d IS NULL);
END $$;
DROP MATERIALIZED VIEW mv_days;
DROP TABLE mv_events;
DROP EXTENSION vexec_matview;
