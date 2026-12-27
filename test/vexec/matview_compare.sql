-- SPDX-License-Identifier: Apache-2.0
-- Additional differential coverage for the three clusters of matview.sh.
CREATE EXTENSION vexec_matview;
CREATE TABLE facts (id int, k int, d int, val bigint) USING :am;
INSERT INTO facts
SELECT i, CASE WHEN i%19<>0 THEN i%5 END, i%9, CASE WHEN i%7<>0 THEN (i%101)-50 END
FROM generate_series(1,40000) i;
CREATE MATERIALIZED VIEW detail AS
SELECT d,k,sum(val) s,count(*) n,count(val) m,min(val) low,max(val) high
FROM facts GROUP BY d,k WITH NO DATA;
CREATE MATERIALIZED VIEW sub AS
SELECT k,d,val+1 incr,val FROM facts WHERE k=2 WITH NO DATA;
SELECT vexec_matview.register('sub');
SELECT vexec_matview.register('detail');
ANALYZE facts;
ANALYZE sub;
ANALYZE detail;

DO $$
DECLARE
    keys text;
    cond text;
    measures text;
    sql text;
    original text[];
    candidate text[];
    plan json;
    result record;
    matched int := 0;
    checked int := 0;
BEGIN
    FOREACH keys IN ARRAY ARRAY['','d','k','k,d','d,k'] LOOP
        FOREACH cond IN ARRAY ARRAY[
            '','k=2','k IS NULL','d<5','k=2 AND d>2','k=2 AND val>0',
            'k=2 AND val+1>1','d=-1','d=3 OR k=3'
        ] LOOP
            FOREACH measures IN ARRAY ARRAY[
                'count(*)','sum(val),avg(val),count(val),min(val),max(val)',
                'max(val)-min(val),sum(val)+count(*)',
                'count(*)+1, count(val)-count(*)','sum(val+1)'
            ] LOOP
                sql := 'SELECT ' || CASE WHEN keys='' THEN '' ELSE keys||',' END
                    || measures || ' FROM facts'
                    || CASE WHEN cond='' THEN '' ELSE ' WHERE '||cond END
                    || CASE WHEN keys='' THEN '' ELSE ' GROUP BY '||keys||' ORDER BY '||keys END;

                -- Preserve column order and repeated column names.
                PERFORM set_config('vexec_matview.enabled','off',true);
                original := '{}';
                FOR result IN EXECUTE sql LOOP
                    original := array_append(original, row_to_json(result)::text);
                END LOOP;
                PERFORM set_config('vexec_matview.enabled','on',true);
                EXECUTE 'EXPLAIN (FORMAT JSON,COSTS OFF) ' || sql INTO plan;
                IF plan::text LIKE '%"Relation Name": "detail"%' OR
                   plan::text LIKE '%"Relation Name": "sub"%' THEN
                    matched := matched+1;
                END IF;
                candidate := '{}';
                FOR result IN EXECUTE sql LOOP
                    candidate := array_append(candidate, row_to_json(result)::text);
                END LOOP;
                IF original IS DISTINCT FROM candidate THEN
                    RAISE EXCEPTION 'Result mismatch for % (% versus %)', sql, original, candidate;
                END IF;
                checked := checked+1;
            END LOOP;
        END LOOP;
    END LOOP;
    IF matched = 0 THEN
        RAISE EXCEPTION 'No query used a materialized view';
    END IF;
    RAISE NOTICE 'Compared % query results, % used a materialized view', checked, matched;
END $$;
