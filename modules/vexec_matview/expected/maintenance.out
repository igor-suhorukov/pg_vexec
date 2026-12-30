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
DO $$
BEGIN
    INSERT INTO mv_events SELECT 4, i FROM generate_series(1,10000) i;
    ASSERT (SELECT count(*) FROM vexec_matview.changes WHERE kind=1) = 1;
    ASSERT vexec_matview.refresh_incremental('mv_days') = 1;
    UPDATE mv_events SET "day key"=NULL WHERE "day key"=4;
    ASSERT (SELECT count(*) FROM vexec_matview.changes WHERE kind=1) = 2;
    ASSERT vexec_matview.refresh_incremental('mv_days') = 1;
    ASSERT (SELECT s FROM mv_days WHERE d IS NULL) = 50005001;
END $$;
DO $$
DECLARE
    trigger_name name;
BEGIN
    SELECT t.tgname INTO STRICT trigger_name FROM pg_trigger t
    JOIN vexec_matview.registry r ON r.capture_insert=t.oid WHERE r.mv='mv_days'::regclass;
    EXECUTE format('ALTER TABLE mv_events DISABLE TRIGGER %I', trigger_name);
    INSERT INTO mv_events VALUES (0,42);
    EXECUTE format('ALTER TABLE mv_events ENABLE ALWAYS TRIGGER %I', trigger_name);
    ASSERT vexec_matview.refresh_incremental('mv_days') = -1;
    ASSERT (SELECT s FROM mv_days WHERE d=0) = 42;
END $$;
DROP MATERIALIZED VIEW mv_days;
DROP TABLE mv_events;
CREATE TABLE history(k int, x int);
INSERT INTO history SELECT i%100,1 FROM generate_series(1,50000) i;
CREATE MATERIALIZED VIEW daily_history AS SELECT k,sum(x) AS s FROM history GROUP BY k;
DO $$ BEGIN PERFORM vexec_matview.register_incremental('daily_history','k'); END $$;
ANALYZE history;
ANALYZE daily_history;
SET vexec_matview.enabled=on;
CREATE FUNCTION uses_history(q text) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p json;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON, COSTS OFF) '||q INTO p;
    RETURN p::text LIKE '%"Relation Name": "daily_history"%';
END $$;
PREPARE past AS SELECT sum(x) FROM history WHERE k BETWEEN 0 AND 9;
DO $$
DECLARE answer bigint;
BEGIN
    ASSERT uses_history('EXECUTE past');
    INSERT INTO history VALUES (10,8),(NULL,9);
    ASSERT uses_history('EXECUTE past');
    ASSERT uses_history('SELECT sum(x) FROM history WHERE 9 >= k');
    ASSERT NOT uses_history('SELECT sum(x) FROM history WHERE k IS NULL');
    ASSERT NOT uses_history('SELECT sum(x) FROM history WHERE k >= 10');
    UPDATE history SET k=9 WHERE k=10 AND x=8;
    ASSERT NOT uses_history('EXECUTE past');
    EXECUTE 'EXECUTE past' INTO answer;
    ASSERT answer=5008;
    PERFORM vexec_matview.refresh_incremental('daily_history');
    ASSERT uses_history('EXECUTE past');
    TRUNCATE history;
    ASSERT NOT uses_history('EXECUTE past');
END $$;
DEALLOCATE past;
CREATE INDEX history_k ON history(k);
SET vexec_matview.hybrid=on;
DO $$
BEGIN
    PERFORM vexec_matview.refresh_incremental('daily_history');
    INSERT INTO history SELECT i%100,1 FROM generate_series(1,50000) i;
    INSERT INTO history VALUES (NULL,7);
    PERFORM vexec_matview.refresh_incremental('daily_history');
    ANALYZE history;
    ANALYZE daily_history;
    INSERT INTO history VALUES (8,3);
END $$;
PREPARE combined AS SELECT sum(x) FROM history;
DO $$
DECLARE answer bigint;
BEGIN
    ASSERT uses_history('EXECUTE combined');
    EXECUTE 'EXECUTE combined' INTO answer;
    ASSERT answer=50010;
    INSERT INTO history VALUES (8,4);
    EXECUTE 'EXECUTE combined' INTO answer;
    ASSERT answer=50014;
    INSERT INTO history VALUES (NULL,2);
    ASSERT NOT uses_history('EXECUTE combined');
    EXECUTE 'EXECUTE combined' INTO answer;
    ASSERT answer=50016;
    ASSERT uses_history('SELECT sum(x) FROM history');
    SELECT sum(x) INTO answer FROM history;
    ASSERT answer=50016;
    PERFORM vexec_matview.refresh_incremental('daily_history');
    EXECUTE 'EXECUTE combined' INTO answer;
    ASSERT answer=50016;
END $$;
DEALLOCATE combined;
RESET vexec_matview.hybrid;
DROP FUNCTION uses_history(text);
DROP MATERIALIZED VIEW daily_history;
DROP TABLE history;
DROP EXTENSION vexec_matview;
