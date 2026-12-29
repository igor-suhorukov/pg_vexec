-- SPDX-License-Identifier: Apache-2.0
-- Exercise upgrades with an existing registration and a pending write.
CREATE EXTENSION vexec_matview VERSION '1.0';
SHOW vexec_matview.enabled;
SET max_parallel_workers_per_gather = 0;
CREATE FUNCTION reads(text, text) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p json;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON, COSTS OFF) ' || $1 INTO p;
    RETURN position('"Relation Name": "' || $2 || '"' IN p::text) > 0;
END $$;

-- Compare ordered results in separate plans and require a real substitution.
CREATE FUNCTION matches(text, text) RETURNS boolean LANGUAGE plpgsql
SET vexec_matview.enabled = off AS $$
DECLARE
    rec record;
    baseline text[] := '{}';
    actual text[] := '{}';
BEGIN
    FOR rec IN EXECUTE $1 LOOP
        baseline := array_append(baseline, row_to_json(rec)::text);
    END LOOP;
    PERFORM set_config('vexec_matview.enabled','on',true);
    IF NOT reads($1,$2) THEN
        RAISE EXCEPTION 'expected a scan of % for %', $2, $1;
    END IF;
    FOR rec IN EXECUTE $1 LOOP
        actual := array_append(actual, row_to_json(rec)::text);
    END LOOP;
    IF baseline IS DISTINCT FROM actual THEN
        RAISE EXCEPTION 'result mismatch for % (% versus %)', $1, baseline, actual;
    END IF;
    RETURN true;
END $$;

-- The matrix installs optional extensions with pg_regress --load-extension.
DO $$
BEGIN
    IF EXISTS (SELECT FROM pg_extension WHERE extname='vexec_parquet') THEN
        CREATE TABLE sales (d int, r int, x int) USING vexec_parquet;
    ELSE
        CREATE TABLE sales (d int, r int, x int);
    END IF;
END $$;
INSERT INTO sales SELECT i%10, i%3, CASE WHEN i%7<>0 THEN i%13 END
FROM generate_series(1,30000) i;
CREATE MATERIALIZED VIEW daily AS
SELECT d, r, sum(x) AS revenue, count(*) AS n, count(x) AS valid,
       min(x) AS lo, max(x) AS hi FROM sales GROUP BY d, r;
-- Registration refreshes a view that was stale before tracking began.
INSERT INTO sales VALUES (1,1,800), (2,NULL,NULL);
SELECT vexec_matview.register('daily');
BEGIN;
INSERT INTO sales VALUES (1,1,42);
ALTER EXTENSION vexec_matview UPDATE;
SELECT fresh FROM vexec_matview.status;
ROLLBACK;
ALTER EXTENSION vexec_matview UPDATE;
CREATE UNIQUE INDEX daily_keys ON daily(d,r);
ANALYZE sales;
ANALYZE daily;
TABLE vexec_matview.status;
SELECT reads('SELECT count(*) FROM sales', 'sales') AS disabled;
CREATE TEMP TABLE baseline AS
SELECT r, sum(x) AS s, count(*) AS n, count(x) AS c, avg(x) AS a, min(x) AS lo, max(x) AS hi
FROM sales GROUP BY r;
SET vexec_matview.enabled = on;
SELECT reads('SELECT r, d, sum(x) AS s FROM sales GROUP BY r,d', 'daily') AS same_groups,
       reads('SELECT r, sum(x), count(*), count(x), avg(x), min(x), max(x) FROM sales GROUP BY r', 'daily') AS rollup,
       reads('SELECT r, sum(x) FROM sales WHERE d=2 GROUP BY r HAVING sum(x)>0 ORDER BY 2 LIMIT 1', 'daily') AS filtered,
       reads('SELECT sum(x) FROM sales WHERE x>0', 'sales') AS missing_input,
       reads('SELECT count(distinct x) FROM sales', 'sales') AS unsupported,
       reads('SELECT random(), count(*) FROM sales', 'sales') AS volatile;
CREATE TEMP TABLE actual AS
SELECT r, sum(x) AS s, count(*) AS n, count(x) AS c, avg(x) AS a, min(x) AS lo, max(x) AS hi
FROM sales GROUP BY r;
SELECT * FROM actual ORDER BY r;
SELECT count(*) AS mismatches FROM (
    (TABLE actual EXCEPT ALL TABLE baseline)
    UNION ALL
    (TABLE baseline EXCEPT ALL TABLE actual)
) diff;
SELECT r, sum(x) FROM sales WHERE d=2 GROUP BY r HAVING sum(x)>0 ORDER BY 2 LIMIT 1;
SELECT sum(x), count(*), count(x), avg(x), min(x), max(x) FROM sales WHERE d = -1;
SELECT pg_typeof(sum(x)), pg_typeof(count(*)), pg_typeof(avg(x)) FROM sales;

-- Verify that the optional executor participates when the matrix forces it.
DO $$
DECLARE p json;
BEGIN
    IF current_setting('vexec.mode', true)='force' THEN
        EXECUTE 'EXPLAIN (FORMAT JSON) SELECT r, sum(x) FROM sales GROUP BY r' INTO p;
        IF position('"Custom Plan Provider": "VecScan"' IN p::text) = 0 OR
           position('"Relation Name": "daily"' IN p::text) = 0 THEN
            RAISE EXCEPTION 'expected a vector scan of daily, got %', p;
        END IF;
    END IF;
END $$;

-- A raw projection can answer extra conditions that use available fields.
CREATE MATERIALIZED VIEW small AS SELECT d, r, x AS price FROM sales WHERE d=1;
SELECT vexec_matview.register('small');
ANALYZE small;
SELECT reads('SELECT x FROM sales WHERE d=1 AND r=2 ORDER BY x LIMIT 4', 'small') AS narrower,
       reads('SELECT x FROM sales WHERE d=3', 'sales') AS wrong_filter,
       reads('SELECT r, count(*) FROM sales WHERE d=1 AND x>10 GROUP BY r', 'small') AS grouped_raw,
       reads('SELECT count(*) FROM sales WHERE d=1', 'daily') AS cheaper;
SELECT r, count(*) FROM sales WHERE d=1 AND x>10 GROUP BY r ORDER BY r;
SELECT matches('SELECT r,count(DISTINCT x),sum(x) FILTER (WHERE x>7)
                FROM sales WHERE d=1 GROUP BY r ORDER BY r','small');
SELECT matches('SELECT DISTINCT ON (r) r,x FROM sales WHERE d=1 ORDER BY r,x','small');
-- Window functions run over rows, exact groups and rolled-up groups.
SELECT matches('SELECT r,x,rank() OVER (PARTITION BY r ORDER BY x)
                FROM sales WHERE d=1 AND x>10 ORDER BY r,x LIMIT 5','small');
SELECT matches('SELECT r,d,lag(sum(x)) OVER w,
                  sum(count(*)) OVER (PARTITION BY r ORDER BY d ROWS 2 PRECEDING)
                FROM sales GROUP BY d,r HAVING sum(x)>0
                WINDOW w AS (PARTITION BY r ORDER BY d) ORDER BY r,d','daily');
SELECT matches('SELECT r,row_number() OVER (ORDER BY count(*) DESC,r),
                  sum(sum(x)) OVER (ORDER BY r)
                FROM sales GROUP BY r ORDER BY r','daily');
SELECT reads('SELECT lag(x) OVER (ORDER BY d) FROM sales','sales') AS missing_window_input;
CREATE MATERIALIZED VIEW ranked AS SELECT r,rank() OVER (ORDER BY d) FROM sales WITH NO DATA;
SELECT vexec_matview.register('ranked');
DROP MATERIALIZED VIEW ranked;

-- Candidates must see the same original filters. The smaller r=1
-- candidate still needs the d=1 predicate after small matched it.
CREATE MATERIALIZED VIEW tiny AS SELECT d,r,x FROM sales WHERE r=1 AND x=12;
SELECT vexec_matview.register('tiny');
ANALYZE tiny;
SELECT reads('SELECT x FROM sales WHERE d=1 AND r=1 AND x=12','tiny') AS selective;
SELECT count(*) FROM sales WHERE d=1 AND r=1 AND x=12;
DROP MATERIALIZED VIEW tiny;
SELECT vexec_matview.unregister('small');
SELECT reads('SELECT x FROM sales WHERE d=1', 'sales') AS removed;
DROP MATERIALIZED VIEW small;

SELECT matches('SELECT DISTINCT r FROM sales ORDER BY r','daily');
SELECT matches('SELECT r,count(DISTINCT d),sum(DISTINCT d) FILTER (WHERE d>0),
                  avg(x) FILTER (WHERE d<3), count(*) FILTER (WHERE d<0)
                FROM sales GROUP BY r ORDER BY r','daily');
CREATE MATERIALIZED VIEW filtered AS
SELECT r,d,sum(x) FILTER (WHERE x>7) AS s, count(x) FILTER (WHERE x>7) AS n,
       count(DISTINCT x) AS uniques FROM sales GROUP BY r,d;
SELECT vexec_matview.register('filtered');
ANALYZE filtered;
SELECT matches('SELECT d,r,count(DISTINCT x),sum(x) FILTER (WHERE x>7)
                FROM sales GROUP BY d,r ORDER BY d,r','filtered');
SELECT matches('SELECT r,avg(x) FILTER (WHERE x>7),sum(x) FILTER (WHERE x>7)
                FROM sales GROUP BY r ORDER BY r','filtered');
SELECT reads('SELECT r,count(DISTINCT x) FROM sales GROUP BY r','sales') AS overlapping,
       reads('SELECT sum(x) FILTER (WHERE x>8) FROM sales','sales') AS wrong_filter;
DROP MATERIALIZED VIEW filtered;

-- Variance needs all three exact moments. Include uneven groups and NULLs.
SELECT reads('SELECT var_pop(x) FROM sales','sales') AS no_squares;
CREATE MATERIALIZED VIEW moments AS
SELECT r,d,sum(x),count(x),sum(x::numeric*x::numeric) AS ss FROM sales GROUP BY r,d;
SELECT vexec_matview.register('moments');
ANALYZE moments;
SELECT matches('SELECT r,var_pop(x),var_samp(x),variance(x),stddev_pop(x),
                  stddev_samp(x),stddev(x) FROM sales GROUP BY r ORDER BY r','moments');
SELECT matches('SELECT variance(x),stddev_pop(x) FROM sales WHERE d+1<0','moments');
DROP MATERIALIZED VIEW moments;

-- Match the analyzed inner join, including every ON clause and input.
CREATE TABLE regions(id int, label text);
INSERT INTO regions VALUES (0,'A'),(1,'B'),(1,'C'),(2,'D');
CREATE MATERIALIZED VIEW by_region AS
SELECT s.d, g.label, sum(s.x),count(*) FROM sales s JOIN regions g ON s.r=g.id
GROUP BY s.d,g.label;
SELECT vexec_matview.register('by_region');
ANALYZE by_region;
ANALYZE regions;
SELECT matches('SELECT label,sum(x),count(*) FROM sales a INNER JOIN regions b ON a.r=b.id
                GROUP BY label ORDER BY label','by_region');
SELECT matches('SELECT d,label,sum(x) FROM sales a JOIN regions b ON a.r=b.id
                WHERE d<2 GROUP BY label,d ORDER BY d,label','by_region');
SELECT matches('SELECT label,d,grouping(label,d),sum(x)
                FROM sales a JOIN regions b ON a.r=b.id GROUP BY ROLLUP(label,d)
                ORDER BY grouping(label,d),label,d','by_region');
SELECT reads('SELECT sum(x) FROM sales a JOIN regions b ON a.d=b.id','sales') AS changed_join,
       reads('SELECT sum(x) FROM sales a LEFT JOIN regions b ON a.r=b.id','sales') AS outer_join;
PREPARE joined AS SELECT label,sum(x) FROM sales a JOIN regions b ON a.r=b.id GROUP BY label;
SELECT reads('EXECUTE joined','by_region') AS fresh_join;
INSERT INTO regions VALUES (2,'E');
SELECT source,fresh FROM vexec_matview.status WHERE matview='by_region'::regclass ORDER BY source::text;
SELECT reads('EXECUTE joined','sales') AS stale_dimension;
REFRESH MATERIALIZED VIEW by_region;
SELECT reads('EXECUTE joined','by_region') AS refreshed_join;
DEALLOCATE joined;
BEGIN;
INSERT INTO sales VALUES (1,2,3);
SELECT reads('SELECT label,sum(x) FROM sales a JOIN regions b ON a.r=b.id GROUP BY label',
             'sales') AS stale_fact;
ROLLBACK;
CREATE ROLE regress_matview_join;
GRANT SELECT ON sales,by_region TO regress_matview_join;
SET ROLE regress_matview_join;
SELECT label,sum(x) FROM sales a JOIN regions b ON a.r=b.id GROUP BY label;
RESET ROLE;
DROP OWNED BY regress_matview_join;
DROP ROLE regress_matview_join;
SELECT vexec_matview.unregister('by_region');
SELECT count(*) FROM pg_trigger WHERE tgrelid='regions'::regclass AND tgname LIKE 'vexec_matview_%';
DROP MATERIALIZED VIEW by_region;
DROP TABLE regions;

-- Cost complete queries while substituting one independent block.
SELECT matches('SELECT r,s+1 FROM (SELECT r,sum(x) AS s FROM sales GROUP BY r) a
                WHERE s>100 ORDER BY r','daily');
SELECT matches('SELECT (SELECT sum(x) FROM sales WHERE d>5) AS subtotal','daily');
SELECT matches('WITH a AS MATERIALIZED (SELECT r,sum(x) AS s FROM sales GROUP BY r)
                SELECT a.r,a.s,b.s FROM a JOIN a b ON a.r=b.r ORDER BY a.r','daily');
SELECT matches('WITH a AS NOT MATERIALIZED (SELECT d,count(*) n FROM sales GROUP BY d)
                SELECT n FROM (SELECT * FROM a ORDER BY d LIMIT 4) b ORDER BY d','daily');
SELECT reads('SELECT (SELECT sum(x) FROM sales WHERE d=o.i)
              FROM generate_series(1,3) o(i)','sales') AS correlated;
PREPARE nested AS WITH a AS (SELECT sum(x) FROM sales) TABLE a;
SELECT reads('EXECUTE nested','daily') AS nested_fresh;
BEGIN;
INSERT INTO sales VALUES (1,2,3);
SELECT reads('EXECUTE nested','sales') AS nested_stale;
ROLLBACK;
DEALLOCATE nested;

-- Keep subtotal markers distinct from NULL keys, including on empty input.
SELECT matches('SELECT d,r,grouping(d,r),count(*),avg(x),sum(x)
                FROM sales GROUP BY CUBE(d,r) ORDER BY grouping(d,r),d,r','daily');
SELECT matches('SELECT r,d,grouping(r,d),count(x),min(x),max(x)
                FROM sales WHERE d<5 GROUP BY GROUPING SETS ((r,d),(d),(d),())
                HAVING count(*)>2 ORDER BY grouping(r,d),r,d','daily');
SELECT matches('SELECT r,grouping(r),count(*),sum(x),avg(x) FROM sales WHERE d+1<0
                GROUP BY ROLLUP(r) ORDER BY grouping(r),r','daily');
SELECT reads('SELECT r,x,sum(x) FROM sales GROUP BY CUBE(r,x)','sales') AS missing_key;
CREATE MATERIALIZED VIEW subtotals AS
SELECT r,d,sum(x) FROM sales GROUP BY ROLLUP(r,d) WITH NO DATA;
SELECT vexec_matview.register('subtotals');
DROP MATERIALIZED VIEW subtotals;

-- The cached plan must check its execution snapshot, even when no DDL
-- occurred, and preserve the original column permissions.
SET plan_cache_mode=force_generic_plan;
PREPARE totals AS SELECT sum(x), count(*) FROM sales;
SELECT reads('EXECUTE totals', 'daily') AS prepared;
EXECUTE totals;
SET vexec_matview.enabled=off;
SELECT reads('EXECUTE totals', 'sales') AS switched_off;
SET vexec_matview.enabled=on;
BEGIN;
SAVEPOINT before_write;
UPDATE sales SET x=901 WHERE x=800;
SELECT reads('EXECUTE totals', 'sales') AS modified;
EXECUTE totals;
ROLLBACK TO before_write;
SELECT reads('EXECUTE totals', 'daily') AS rolled_back;
EXECUTE totals;
COMMIT;
INSERT INTO sales VALUES (0,0,300);
SELECT reads('EXECUTE totals', 'sales') AS stale;
EXECUTE totals;
REFRESH MATERIALIZED VIEW CONCURRENTLY daily;
SELECT reads('EXECUTE totals', 'daily') AS refreshed;
EXECUTE totals;
DEALLOCATE totals;
RESET plan_cache_mode;
BEGIN;
DELETE FROM sales WHERE x=300;
SELECT fresh FROM vexec_matview.status;
REFRESH MATERIALIZED VIEW daily WITH NO DATA;
SELECT reads('SELECT count(*) FROM sales', 'sales') AS unpopulated;
ROLLBACK;
BEGIN;
TRUNCATE sales;
SELECT count(*) FROM sales;
ROLLBACK;
BEGIN;
COPY sales FROM STDIN;
3	2	44
\.
SELECT fresh FROM vexec_matview.status;
ROLLBACK;
BEGIN;
ALTER TABLE sales DISABLE TRIGGER ALL;
INSERT INTO sales VALUES (4,5,6);
DO $$
BEGIN
    EXECUTE (SELECT format('ALTER TABLE sales ENABLE ALWAYS TRIGGER %I', tgname)
             FROM pg_trigger WHERE tgrelid = 'sales'::regclass AND tgname LIKE 'vexec_matview_%');
END $$;
SELECT reads('SELECT sum(x) FROM sales', 'sales') AS missed_writes;
ROLLBACK;
BEGIN;
ALTER TABLE sales ENABLE ROW LEVEL SECURITY;
SELECT reads('SELECT count(*) FROM sales', 'sales') AS row_security;
ROLLBACK;

CREATE ROLE regress_matview_reader;
GRANT SELECT ON daily TO regress_matview_reader;
SET ROLE regress_matview_reader;
SELECT count(*) FROM sales;
RESET ROLE;
GRANT SELECT (x) ON sales TO regress_matview_reader;
SET ROLE regress_matview_reader;
SELECT sum(x) FROM sales;
SELECT sum(d) FROM sales;
RESET ROLE;
REVOKE SELECT ON daily FROM regress_matview_reader;
SET ROLE regress_matview_reader;
SELECT reads('SELECT sum(x) FROM sales', 'sales') AS no_view_privilege;
RESET ROLE;
BEGIN;
GRANT INSERT ON sales TO regress_matview_reader;
SET ROLE regress_matview_reader;
INSERT INTO sales VALUES (1,2,3);
RESET ROLE;
SELECT fresh FROM vexec_matview.status;
ROLLBACK;
DROP OWNED BY regress_matview_reader;
DROP ROLE regress_matview_reader;

-- A native REFRESH clears only committed changes visible to the refresh.
INSERT INTO sales VALUES (1,2,3);
REFRESH MATERIALIZED VIEW daily;
SELECT fresh FROM vexec_matview.status;
DROP MATERIALIZED VIEW daily;
SELECT count(*) FROM vexec_matview.registry;
SELECT count(*) FROM vexec_matview.changes;
-- Incremental refresh tracks moves, deletes, null keys and repeated keys.
BEGIN;
CREATE MATERIALIZED VIEW keyed AS
SELECT d AS day,sum(x),count(*),min(x),max(x) FROM sales GROUP BY d WITH NO DATA;
SELECT vexec_matview.register_incremental('keyed','x');
ROLLBACK;
BEGIN;
CREATE MATERIALIZED VIEW keyed AS
SELECT d AS day,sum(x),count(*),min(x),max(x) FROM sales GROUP BY d WITH NO DATA;
SELECT vexec_matview.register_incremental('keyed','d');
CREATE UNIQUE INDEX keyed_day ON keyed(day) NULLS NOT DISTINCT;
ANALYZE keyed;
CREATE TEMP TABLE unchanged AS SELECT ctid AS tid FROM keyed WHERE day=4;
SELECT vexec_matview.refresh_incremental('keyed') AS no_changes;
INSERT INTO sales VALUES (NULL,1,17),(NULL,2,21),(10,1,NULL);
UPDATE sales SET d=11 WHERE x=800;
DELETE FROM sales WHERE d=2;
SELECT fresh FROM vexec_matview.status;
SAVEPOINT pending;
SELECT vexec_matview.refresh_incremental('keyed') AS inserted;
SELECT fresh FROM vexec_matview.status;
SELECT ctid=(SELECT tid FROM unchanged) AS same_tuple FROM keyed WHERE day=4;
SELECT matches('SELECT d,sum(x),count(*),min(x),max(x) FROM sales GROUP BY d ORDER BY d','keyed');
ROLLBACK TO pending;
SELECT fresh FROM vexec_matview.status;
SELECT vexec_matview.refresh_incremental('keyed') AS retried;
DELETE FROM sales WHERE d IS NULL;
SELECT vexec_matview.refresh_incremental('keyed') AS removed_null;
SELECT count(*) FROM keyed WHERE day IS NULL;
COPY sales FROM STDIN;
7	1	43
7	1	44
\.
SELECT vexec_matview.refresh_incremental('keyed') AS copied;
SELECT matches('SELECT d,sum(x),count(*),min(x),max(x) FROM sales GROUP BY d ORDER BY d','keyed');
TRUNCATE sales;
SELECT vexec_matview.refresh_incremental('keyed') AS full_refresh;
SELECT count(*) FROM keyed;
INSERT INTO sales VALUES (1,1,10);
REFRESH MATERIALIZED VIEW keyed;
SELECT vexec_matview.refresh_incremental('keyed') AS native_cleared_log;
ALTER TABLE sales DISABLE TRIGGER ALL;
INSERT INTO sales VALUES (2,2,20);
DO $$
DECLARE t record;
BEGIN
    FOR t IN SELECT tgname FROM pg_trigger WHERE tgrelid='sales'::regclass LOOP
        EXECUTE format('ALTER TABLE sales ENABLE ALWAYS TRIGGER %I', t.tgname);
    END LOOP;
END $$;
SELECT vexec_matview.refresh_incremental('keyed') AS missed_changes;
SELECT count(*) FROM keyed;
SELECT vexec_matview.unregister('keyed');
SELECT count(*) FROM pg_trigger WHERE tgrelid='sales'::regclass AND tgname LIKE 'vexec_matview_%';
ROLLBACK;
CREATE MATERIALIZED VIEW invalid AS SELECT x FROM sales LIMIT 1;
SELECT vexec_matview.register('invalid');
DROP MATERIALIZED VIEW invalid;
CREATE TABLE prices(d date, region text, x numeric(12,2));
INSERT INTO prices SELECT date '2026-01-01' + i%7, 'region-' || i%2, i%13+0.25
FROM generate_series(1,10000) i;
CREATE MATERIALIZED VIEW by_day AS
SELECT d, region, sum(x) AS revenue, count(x) AS n FROM prices GROUP BY 1,2 WITH NO DATA;
SELECT vexec_matview.register('by_day');
ANALYZE prices;
ANALYZE by_day;
SELECT reads('SELECT region, sum(x), avg(x) FROM prices GROUP BY region','by_day') AS numeric_rollup;
SELECT region, sum(x), round(avg(x),4) FROM prices WHERE d>=date '2026-01-03'
GROUP BY region ORDER BY region;
DROP MATERIALIZED VIEW by_day;
INSERT INTO prices VALUES ('2026-01-09','only',9.00),('2026-01-09','only',NULL),
    ('2026-01-09','same',3.00),('2026-01-10','same',3.00),
    ('2026-01-10','large',999999998.01),('2026-01-11','large',999999999.03),
    ('2026-01-12','nan','NaN'),('2026-01-12','nan',0.00);
CREATE MATERIALIZED VIEW stats AS
SELECT d,region,count(x),sum(x),sum(x*x) AS ss FROM prices GROUP BY d,region;
SELECT vexec_matview.register('stats');
ANALYZE stats;
SELECT matches('SELECT region,variance(x),var_pop(x),stddev(x),stddev_pop(x)
                FROM prices GROUP BY region ORDER BY region','stats');
DROP MATERIALIZED VIEW stats;
CREATE MATERIALIZED VIEW raw_prices AS SELECT d,x FROM prices WHERE x>2 WITH NO DATA;
SELECT vexec_matview.register_incremental('raw_prices','d');
INSERT INTO prices VALUES ('2027-01-01','new',1),('2027-01-01','new',4);
SELECT vexec_matview.refresh_incremental('raw_prices');
SELECT * FROM raw_prices WHERE d='2027-01-01';
-- Index maintenance is atomic with log cleanup, even on a failed refresh.
CREATE UNIQUE INDEX one_price ON raw_prices(d) WHERE d>=date '2027-01-01';
INSERT INTO prices VALUES ('2027-01-01','duplicate',8);
DO $$
BEGIN
    PERFORM vexec_matview.refresh_incremental('raw_prices');
    RAISE EXCEPTION 'expected unique violation';
EXCEPTION WHEN unique_violation THEN NULL;
END $$;
SELECT fresh FROM vexec_matview.status;
SELECT * FROM raw_prices WHERE d='2027-01-01';
DELETE FROM prices WHERE region='duplicate';
SELECT vexec_matview.refresh_incremental('raw_prices') AS retry;
INSERT INTO prices SELECT date '2028-01-01'+i,'bulk',3 FROM generate_series(1,10001) i;
SELECT vexec_matview.refresh_incremental('raw_prices') AS large_batch;
SELECT count(*) FROM raw_prices WHERE d>=date '2028-01-01';
DROP MATERIALIZED VIEW raw_prices;
DROP TABLE prices;
CREATE MATERIALIZED VIEW total AS SELECT sum(x) AS s FROM sales;
SELECT vexec_matview.register('total');
ANALYZE total;
SELECT reads('SELECT sum(x) FROM sales', 'total') AS scalar,
       reads('SELECT sum(x) FROM sales GROUP BY r', 'sales') AS different_groups;
-- Immediate providers replace complete buckets through ordinary indexes.
CREATE TABLE updated_groups("g key" int, id int, payload text);
INSERT INTO updated_groups SELECT i%3,i,repeat(md5(i::text),9) FROM generate_series(1,2400) i;
INSERT INTO updated_groups VALUES (NULL,0,'empty');
CREATE MATERIALIZED VIEW immediate_mv AS TABLE updated_groups;
CREATE UNIQUE INDEX ON immediate_mv(id);
DO $$
DECLARE
    untouched tid;
    result record;
    changes bigint[] := ARRAY[hash_record_extended(ROW(2),0),hash_record_extended(ROW(NULL::int),0)];
BEGIN
    SELECT ctid INTO untouched FROM immediate_mv WHERE id=1;
    UPDATE updated_groups SET payload='changed' WHERE "g key"=2;
    DELETE FROM updated_groups WHERE id=0;
    SELECT * INTO result FROM vexec_matview.replace_groups('immediate_mv','updated_groups',ARRAY['g key'],changes);
    ASSERT result.removed=801 AND result.added=800;
    ASSERT NOT EXISTS ((TABLE updated_groups EXCEPT ALL TABLE immediate_mv)
                       UNION ALL (TABLE immediate_mv EXCEPT ALL TABLE updated_groups));
    ASSERT (SELECT ctid=untouched FROM immediate_mv WHERE id=1);
    INSERT INTO updated_groups VALUES(2,2,'duplicate');
    BEGIN
        PERFORM vexec_matview.replace_groups('immediate_mv','updated_groups',ARRAY['g key'],changes);
        RAISE EXCEPTION 'expected unique violation';
    EXCEPTION WHEN unique_violation THEN NULL;
    END;
    ASSERT (SELECT count(*)=2400 FROM immediate_mv);
    ASSERT (SELECT payload='changed' FROM immediate_mv WHERE id=2);
    DELETE FROM updated_groups WHERE payload='duplicate';
    BEGIN
        PERFORM vexec_matview.replace_groups('immediate_mv','updated_groups',ARRAY['bad'],changes);
        RAISE EXCEPTION 'expected invalid column';
    EXCEPTION WHEN OTHERS THEN ASSERT SQLERRM='invalid materialized grouping column';
    END;
    TRUNCATE updated_groups;
    SELECT * INTO result FROM vexec_matview.replace_groups('immediate_mv','updated_groups','{}',ARRAY[0::bigint]);
    ASSERT result.removed=2400 AND result.added=0;
    ASSERT NOT EXISTS(TABLE immediate_mv);
END $$;
-- The bucket cursor is consumed once and can spill under a low work_mem.
SET work_mem = '64kB';
DO $$
DECLARE
    c refcursor := 'odd '' cursor';
    result record;
BEGIN
    INSERT INTO updated_groups SELECT i,i,'old' FROM generate_series(1,20000)i;
    REFRESH MATERIALIZED VIEW immediate_mv;
    UPDATE updated_groups SET id=20001-id,payload='new';
    OPEN c NO SCROLL FOR SELECT hash_record_extended(ROW(i),0) FROM generate_series(1,20000)i
        UNION ALL SELECT hash_record_extended(ROW(1),0);
    SELECT * INTO result FROM vexec_matview.replace_group_set('immediate_mv','updated_groups',
                                                             ARRAY['g key'],c);
    ASSERT result.removed=20000 AND result.added=20000;
    ASSERT NOT EXISTS ((TABLE updated_groups EXCEPT ALL TABLE immediate_mv)
                       UNION ALL (TABLE immediate_mv EXCEPT ALL TABLE updated_groups));
    CLOSE c;
    OPEN c FOR SELECT 1::bigint WHERE false;
    SELECT * INTO result FROM vexec_matview.replace_group_set('immediate_mv','updated_groups',
                                                             ARRAY['g key'],c);
    ASSERT result.removed=0 AND result.added=0;
    CLOSE c;
    OPEN c FOR SELECT 1::integer;
    BEGIN
        PERFORM vexec_matview.replace_group_set('immediate_mv','updated_groups',ARRAY['g key'],c);
        RAISE EXCEPTION 'expected invalid cursor type';
    EXCEPTION WHEN invalid_cursor_state THEN NULL;
    END;
    CLOSE c;
    OPEN c FOR SELECT NULL::bigint;
    BEGIN
        PERFORM vexec_matview.replace_group_set('immediate_mv','updated_groups',ARRAY['g key'],c);
        RAISE EXCEPTION 'expected null hash rejection';
    EXCEPTION WHEN null_value_not_allowed THEN NULL;
    END;
    CLOSE c;
END $$;
RESET work_mem;
DROP MATERIALIZED VIEW immediate_mv;
DROP TABLE updated_groups;
-- Count and sum have independent signs. In particular, subtracting a
-- minimum bigint must not negate it before widening the accumulator.
DO $$
DECLARE
    d vexec_matview.int_totals;
    initial vexec_matview.int_totals;
BEGIN
    SELECT (vexec_matview.signed_totals(x,s)).* INTO d
    FROM (VALUES (NULL::bigint,1),('-9223372036854775808'::bigint,-1),
                 ('9223372036854775807'::bigint,1)) t(x,s);
    ASSERT d.n=0 AND d.total=18446744073709551615;
    initial := ROW(1,-9223372036854775808)::vexec_matview.int_totals;
    ASSERT vexec_matview.merge_totals(initial,d)=ROW(1::bigint,9223372036854775807::numeric);
    ASSERT (SELECT (vexec_matview.signed_totals(x,-1)).total=-18446744073709551614
            FROM (VALUES ('9223372036854775807'::bigint),('9223372036854775807'::bigint)) t(x));
    ASSERT (SELECT vexec_matview.signed_totals(x,1) FILTER (WHERE false)=ROW(0::bigint,0::numeric)
            FROM (VALUES (1)) t(x));
    ASSERT (SELECT vexec_matview.signed_totals(NULL::bigint,1)=ROW(0::bigint,0::numeric));
    BEGIN
        PERFORM vexec_matview.signed_totals(1,0);
        RAISE EXCEPTION 'invalid direction accepted';
    EXCEPTION WHEN invalid_parameter_value THEN NULL;
    END;
    BEGIN
        PERFORM vexec_matview.signed_totals(1,NULL);
        RAISE EXCEPTION 'missing direction accepted';
    EXCEPTION WHEN invalid_parameter_value THEN NULL;
    END;
END $$;
DROP EXTENSION vexec_matview;
SELECT count(*) FROM pg_trigger WHERE tgrelid='sales'::regclass AND tgname LIKE 'vexec_matview_%';
DROP MATERIALIZED VIEW total;
DROP TABLE sales;
DROP FUNCTION matches(text, text);
DROP FUNCTION reads(text, text);
