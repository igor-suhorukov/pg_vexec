-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=off;
CREATE TEMP TABLE dense_bigint AS SELECT i,
  CASE WHEN i%2=0 THEN '9223372036854775807'::bigint
       ELSE '-9223372036854775808'::bigint END AS edge,
  CASE WHEN i%67=0 THEN NULL ELSE i::bigint*2147483647-4294967296 END AS a,
  CASE WHEN i%3=0 THEN NULL ELSE 4294967295::bigint END AS lo,
  CASE WHEN i%5=0 THEN NULL ELSE '-4294967296'::bigint END AS hi,
  '9223372036854775807'::bigint-i%3 AS pos,
  '-9223372036854775808'::bigint+i%3 AS neg,
  i::bigint*7919%4294967296 AS low,
  (hashint8(i)::bigint<<32) | (hashint8(i+8193)::bigint & 4294967295) AS r
  FROM generate_series(1,8193)i;
ANALYZE dense_bigint;
DO $$
DECLARE fmt text; batch text; col text; predicate text; q text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH batch IN ARRAY ARRAY['1024','4096'] LOOP
      PERFORM set_config('vexec.batch_rows',batch,true);
      FOREACH col IN ARRAY ARRAY['edge','a','lo','hi','pos','neg','low','r'] LOOP
        FOREACH predicate IN ARRAY ARRAY['true','i<=1','i<=63','i<=64','i<=65',
          'i<=1023','i<=1024','i<=1025','i%7=0','i%67=0','false'] LOOP
          q:=format('SELECT sum(%1$s) AS s,avg(%1$s) AS a,
            sum(%1$s) FILTER(WHERE i%%2=0) AS fs,avg(%1$s) FILTER(WHERE i%%3=0) AS fa
            FROM dense_bigint WHERE %2$s',col,predicate);
          SET LOCAL vexec.mode=off;
          EXECUTE 'CREATE TEMP TABLE bi_ref AS '||q;
          SET LOCAL vexec.mode=force;
          EXECUTE 'CREATE TEMP TABLE bi_got AS '||q;
          IF EXISTS ((TABLE bi_ref EXCEPT ALL TABLE bi_got) UNION ALL
                     (TABLE bi_got EXCEPT ALL TABLE bi_ref)) THEN
            RAISE EXCEPTION 'bigint aggregate mismatch in % at % rows: %',fmt,batch,q;
          END IF;
          DROP TABLE bi_ref,bi_got;
        END LOOP;
      END LOOP;
    END LOOP;
  END LOOP;
  -- Totals exceeding int64 must be exact, including cancellation across batches.
  FOREACH q IN ARRAY ARRAY[
    'SELECT sum(edge),avg(edge) FROM dense_bigint WHERE i%2=0',
    'SELECT sum(edge),avg(edge) FROM dense_bigint WHERE i%2=1',
    'SELECT sum(a),avg(a) FROM dense_bigint WHERE a IS NULL',
    'SELECT sum(NULL::bigint),avg(NULL::bigint) FROM dense_bigint',
    'SELECT sum(edge),avg(edge) FROM dense_bigint WHERE false',
    'SELECT sum(a+1) FILTER(WHERE i%7=0) FROM dense_bigint',
    'SELECT i%7 AS k,sum(edge),avg(edge) FROM dense_bigint GROUP BY 1',
    'SELECT o.n,g.* FROM (VALUES(63),(64),(65),(4097))o(n) CROSS JOIN LATERAL
     (SELECT sum(edge),avg(a) FROM dense_bigint WHERE i<=o.n OFFSET 0)g'
  ] LOOP
    SET LOCAL vexec.mode=off;
    EXECUTE 'CREATE TEMP TABLE bi_ref AS '||q;
    SET LOCAL vexec.mode=force;
    EXECUTE 'CREATE TEMP TABLE bi_got AS '||q;
    IF EXISTS ((TABLE bi_ref EXCEPT ALL TABLE bi_got) UNION ALL
               (TABLE bi_got EXCEPT ALL TABLE bi_ref)) THEN
      RAISE EXCEPTION 'bigint aggregate state mismatch: %',q;
    END IF;
    DROP TABLE bi_ref,bi_got;
  END LOOP;
  EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT sum(edge),avg(a) FROM dense_bigint' INTO p;
  IF p#>>'{0,Plan,Custom Plan Provider}' IS DISTINCT FROM 'VecAgg' THEN
    RAISE EXCEPTION 'plain vector aggregation was not exercised: %',p;
  END IF;
END $$;
-- Parallel partial states must serialize and combine into the same exact sum.
CREATE TABLE dense_bigint_parallel AS SELECT d.* FROM dense_bigint d,
  generate_series(1,8)g;
ANALYZE dense_bigint_parallel;
DO $$
DECLARE fmt text; p jsonb;
BEGIN
  SET LOCAL min_parallel_table_scan_size=0;
  SET LOCAL parallel_setup_cost=0;
  SET LOCAL parallel_tuple_cost=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    SET LOCAL max_parallel_workers_per_gather=0;
    SET LOCAL vexec.mode=off;
    CREATE TEMP TABLE bi_ref AS SELECT sum(pos) AS pos,sum(neg) AS neg,
      sum(edge) AS edge,avg(r) AS r FROM dense_bigint_parallel;
    SET LOCAL max_parallel_workers_per_gather=2;
    SET LOCAL vexec.mode=force;
    CREATE TEMP TABLE bi_got AS SELECT sum(pos) AS pos,sum(neg) AS neg,
      sum(edge) AS edge,avg(r) AS r FROM dense_bigint_parallel;
    IF EXISTS ((TABLE bi_ref EXCEPT ALL TABLE bi_got) UNION ALL
               (TABLE bi_got EXCEPT ALL TABLE bi_ref)) THEN
      RAISE EXCEPTION 'parallel bigint aggregate mismatch in %',fmt;
    END IF;
    DROP TABLE bi_ref,bi_got;
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON)
      SELECT sum(pos),sum(neg),sum(edge),avg(r) FROM dense_bigint_parallel' INTO p;
    IF NOT jsonb_path_exists(p,'$.**."Workers Launched" ? (@ > 0)') THEN
      RAISE EXCEPTION 'parallel aggregation was not exercised: %',p;
    END IF;
  END LOOP;
END $$;
DROP TABLE dense_bigint_parallel;
DROP TABLE dense_bigint;
RESET vexec.mode;
