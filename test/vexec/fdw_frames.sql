-- SPDX-License-Identifier: Apache-2.0
-- Loaded in the transaction of fdw.sql. Sweep distinct and repeated keys,
-- empty end frames and each exclusion. Test 84 distinct-key frames and
-- 56 more peer-sensitive frames. ROWS requires a deterministic order.
DO $$
DECLARE
    unit text;
    bounds text;
    exclusion text;
    order_key text;
    q text;
BEGIN
    FOREACH unit IN ARRAY ARRAY['RANGE','GROUPS','ROWS'] LOOP
        FOREACH order_key IN ARRAY ARRAY['x','x%4'] LOOP
            CONTINUE WHEN unit='ROWS' AND order_key<>'x';
            FOREACH bounds IN ARRAY ARRAY[
                '3 PRECEDING AND 1 PRECEDING','1 PRECEDING AND CURRENT ROW',
                'CURRENT ROW AND 3 FOLLOWING','1 FOLLOWING AND 4 FOLLOWING',
                'UNBOUNDED PRECEDING AND 5 FOLLOWING','2 PRECEDING AND UNBOUNDED FOLLOWING',
                '2 PRECEDING AND 2 FOLLOWING'
            ] LOOP
                FOREACH exclusion IN ARRAY ARRAY[
                    '','EXCLUDE TIES','EXCLUDE GROUP','EXCLUDE CURRENT ROW'
                ] LOOP
                    q := format('SELECT k,x,label,count(*) OVER w AS cnt,
                                  avg(x) OVER w AS mean,sum(x) OVER w AS total,
                                  first_value(k) OVER w AS first,last_value(k) OVER w AS last,
                                  nth_value(k,2) OVER w AS second
                                  FROM native_data WHERE x<160 WINDOW w AS
                                  (PARTITION BY k ORDER BY %s DESC %s BETWEEN %s %s)',
                                order_key,unit,bounds,exclusion);
                    PERFORM pg_temp.compare_scan(q,ARRAY['VecForeignWindow',unit]);
                END LOOP;
            END LOOP;
        END LOOP;
    END LOOP;
END $$;
