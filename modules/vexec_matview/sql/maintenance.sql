-- SPDX-License-Identifier: Apache-2.0
CREATE EXTENSION vexec_matview VERSION '1.10';
CREATE TABLE legacy(k int, x int);
CREATE MATERIALIZED VIEW prior AS
SELECT k, count(*) AS n, count(x) AS m, sum(x) AS s FROM legacy GROUP BY k;
DO $$ BEGIN PERFORM vexec_matview.register_incremental('prior','k'); END $$;
INSERT INTO legacy VALUES (1,10),(1,20);
ALTER EXTENSION vexec_matview UPDATE;
DO $$
BEGIN
    ASSERT vexec_matview.refresh_incremental('prior') = 1;
    ASSERT (SELECT s=30 FROM prior);
    UPDATE legacy SET k=2 WHERE x=10;
    ASSERT vexec_matview.refresh_incremental('prior') = 2;
    ASSERT (SELECT s=10 FROM prior WHERE k=2);
END $$;
DROP MATERIALIZED VIEW prior;
DROP TABLE legacy;
CREATE TABLE computed(id int, k int GENERATED ALWAYS AS (id%5) VIRTUAL);
CREATE MATERIALIZED VIEW bad_key AS SELECT k, count(*) AS n FROM computed GROUP BY k;
DO $$
BEGIN
    PERFORM vexec_matview.register_incremental('bad_key','k');
    RAISE EXCEPTION 'accepted a virtual maintenance key';
EXCEPTION WHEN feature_not_supported THEN NULL;
END $$;
DROP MATERIALIZED VIEW bad_key;
DROP TABLE computed;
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
CREATE TABLE ledger(day date, x bigint);
INSERT INTO ledger VALUES ('2020-01-01',1),('2020-01-01',1),('2020-01-01',2),(NULL,NULL);
CREATE MATERIALIZED VIEW stats AS
SELECT day AS d, count(*) AS n, sum(x) AS s, avg(x) AS a, count(x) AS nx,
       min(x) AS lo, max(x) AS hi, count(DISTINCT x) AS nd
FROM ledger GROUP BY day;
CREATE UNIQUE INDEX ON stats(d) NULLS NOT DISTINCT;
CREATE FUNCTION check_stats() RETURNS void LANGUAGE plpgsql SET vexec_matview.enabled=off AS $$
BEGIN
    ASSERT vexec_matview.refresh_incremental('stats') >= 0;
    ASSERT NOT EXISTS (
        WITH expected AS (
            SELECT day,count(*),sum(x),avg(x),count(x),min(x),max(x),count(DISTINCT x)
            FROM ledger GROUP BY day
        )
        (TABLE expected EXCEPT ALL TABLE stats) UNION ALL (TABLE stats EXCEPT ALL TABLE expected));
END $$;
DO $$
BEGIN
    PERFORM vexec_matview.register_incremental('stats','day');
    INSERT INTO ledger VALUES ('2020-01-01',3),(NULL,-1),('infinity',9),('-infinity',NULL);
    ASSERT (SELECT sum(row_delta) FROM vexec_matview.changes) = 4;
    PERFORM check_stats();
    UPDATE ledger SET x=5 WHERE x=1;
    UPDATE ledger SET day=NULL WHERE x=2;
    DELETE FROM ledger WHERE x=9;
    PERFORM check_stats();
    INSERT INTO ledger VALUES (NULL,'-9223372036854775808'),(NULL,'9223372036854775807');
    PERFORM check_stats();
    INSERT INTO ledger VALUES ('2024-01-01',1),('2024-01-01',2),('2024-01-01',NULL);
    DELETE FROM ledger WHERE day='2024-01-01' AND x IS NOT NULL;
    PERFORM check_stats();
    UPDATE ledger SET x=NULL;
    PERFORM check_stats();
    DELETE FROM ledger;
    PERFORM check_stats();
END $$;
DROP FUNCTION check_stats();
DROP MATERIALIZED VIEW stats;
DROP TABLE ledger;
CREATE TABLE inventory(k smallint, x int);
INSERT INTO inventory SELECT 2,1 FROM generate_series(1,10000);
CREATE MATERIALIZED VIEW stock AS
SELECT k, sum(x) AS s, count(*) AS n, count(x) AS m, avg(x) AS a FROM inventory GROUP BY k;
DO $$
DECLARE reads bigint;
BEGIN
    PERFORM vexec_matview.register_incremental('stock','k');
    INSERT INTO inventory VALUES (2,4),(2,NULL),(3,NULL);
    SELECT seq_tup_read INTO reads FROM pg_stat_xact_user_tables WHERE relname='inventory';
    ASSERT vexec_matview.refresh_incremental('stock') = 2;
    ASSERT (SELECT seq_tup_read FROM pg_stat_xact_user_tables WHERE relname='inventory') = reads;
    ASSERT (SELECT n=10002 AND m=10001 AND s=10004 AND a=10004::numeric/10001 FROM stock WHERE k=2);
    ASSERT (SELECT n=1 AND m=0 AND s IS NULL AND a IS NULL FROM stock WHERE k=3);
END $$;
DROP MATERIALIZED VIEW stock;
DROP TABLE inventory;
CREATE TABLE dim(id int, region text);
CREATE TABLE orders(d int, shop int, x int);
INSERT INTO dim VALUES (1,'west'),(2,'east');
INSERT INTO orders VALUES (1,1,5),(2,2,9);
CREATE MATERIALIZED VIEW regional AS
SELECT f.d AS day, b.region, sum(f.x) AS s
FROM orders f JOIN dim b ON f.shop=b.id GROUP BY f.d,b.region WITH NO DATA;
DO $$
DECLARE old_tid tid;
BEGIN
    PERFORM vexec_matview.register_incremental('regional','d');
    SELECT ctid INTO old_tid FROM regional WHERE day=2;
    UPDATE orders SET shop=2,d=3 WHERE shop=1;
    ASSERT vexec_matview.refresh_incremental('regional') = 1;
    ASSERT (SELECT ctid=old_tid FROM regional WHERE day=2);
    ASSERT (SELECT s=5 AND region='east' FROM regional WHERE day=3);
    ASSERT NOT EXISTS (SELECT FROM regional WHERE day=1);
    INSERT INTO orders VALUES (3,1,15);
    UPDATE dim SET region='north' WHERE id=1;
    ASSERT vexec_matview.refresh_incremental('regional') = -1;
    ASSERT (SELECT s=15 FROM regional WHERE day=3 AND region='north');
    ASSERT (SELECT bool_and(fresh) FROM vexec_matview.status);
END $$;
DO $$
DECLARE cmd text;
BEGIN
    SELECT * INTO STRICT cmd FROM vexec_matview.registration_commands();
    ASSERT cmd LIKE 'SELECT vexec_matview.register_incremental(%';
    PERFORM vexec_matview.unregister('regional');
    EXECUTE cmd;
    ASSERT (SELECT count(*) FROM vexec_matview.registry WHERE mv='regional'::regclass)=2;
END $$;
DROP MATERIALIZED VIEW regional;
DROP TABLE orders, dim;
CREATE TABLE feed(id int PRIMARY KEY,k int,x int);
CREATE MATERIALIZED VIEW live AS
SELECT k,count(*) AS n,count(x) AS m,sum(x) AS s FROM feed GROUP BY k WITH NO DATA;
CREATE ROLE regress_mv_writer;
GRANT INSERT ON feed TO regress_mv_writer;
DO $$ BEGIN PERFORM vexec_matview.register_immediate('live','k'); END $$;
SET ROLE regress_mv_writer;
INSERT INTO feed VALUES (1,1,7),(2,1,NULL);
RESET ROLE;
DO $$
BEGIN
    ASSERT (SELECT n=2 AND m=1 AND s=7 FROM live WHERE k=1);
    INSERT INTO feed VALUES (1,2,9),(3,NULL,8)
        ON CONFLICT (id) DO UPDATE SET k=excluded.k,x=excluded.x;
    ASSERT (SELECT count(*)=3 AND sum(s)=17 FROM live);
    ASSERT (SELECT fresh FROM vexec_matview.status WHERE matview='live'::regclass);
    BEGIN
        DELETE FROM feed;
        ASSERT NOT EXISTS (TABLE live);
        RAISE EXCEPTION 'rollback';
    EXCEPTION WHEN raise_exception THEN NULL;
    END;
    ASSERT (SELECT sum(s)=17 FROM live);
    TRUNCATE feed;
    ASSERT NOT EXISTS (TABLE live);
    INSERT INTO feed VALUES (10,2,11);
    ASSERT (SELECT s=11 FROM live);
    ASSERT NOT EXISTS (TABLE vexec_matview.changes);
END $$;
REFRESH MATERIALIZED VIEW live WITH NO DATA;
INSERT INTO feed VALUES (11,2,3);
REFRESH MATERIALIZED VIEW live;
DO $$
BEGIN
    ASSERT (SELECT n=2 AND s=14 FROM live);
    UPDATE feed SET x=x+1;
    ASSERT (SELECT s=16 FROM live);
END $$;
DO $$
DECLARE cmd text;
BEGIN
    ALTER MATERIALIZED VIEW live RENAME TO "live's figures";
    ALTER TABLE feed RENAME k TO "shop's key";
    SELECT * INTO STRICT cmd FROM vexec_matview.registration_commands();
    ASSERT cmd LIKE 'SELECT vexec_matview.register_immediate(%';
    PERFORM vexec_matview.unregister('"live''s figures"');
    EXECUTE cmd;
    INSERT INTO feed VALUES (12,2,3);
    ASSERT (SELECT s=19 FROM "live's figures");
    ALTER MATERIALIZED VIEW "live's figures" RENAME TO live;
END $$;
DROP MATERIALIZED VIEW live;
DROP TABLE feed;
DROP ROLE regress_mv_writer;
DROP EXTENSION vexec_matview;
