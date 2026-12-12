-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=off;
CREATE TEMP TABLE dense_minmax AS SELECT i,
  CASE WHEN i%67=0 THEN NULL ELSE (i%65536-32768)::smallint END AS s,
  CASE WHEN i%67=0 THEN NULL ELSE i%8193-4096 END AS a,
  CASE WHEN i%67=0 THEN NULL ELSE i::bigint*2147483647 END AS b,
  (i::bigint*2147483647%4294967296)::oid AS o,
  CASE WHEN i%67=0 THEN NULL WHEN i%109=0 THEN 'NaN'::real ELSE (i%97-48)::real END AS f4,
  CASE WHEN i%67=0 THEN NULL WHEN i%109=0 THEN 'NaN'::float8 ELSE i::float8/7 END AS f8,
  DATE '2000-01-01'+i AS d,
  TIMESTAMP '2000-01-01'+i*INTERVAL '1 hour' AS ts
  FROM generate_series(1,8193)i;
-- All signed endpoints are real PostgreSQL values; oid compares unsigned.
INSERT INTO dense_minmax(i,s,a,b,o,d,ts,f4,f8) VALUES
  (8194,-32768,-2147483648,'-9223372036854775808',0,'-infinity','-infinity','-infinity','-infinity'),
  (8195,32767,2147483647,'9223372036854775807','4294967295','infinity','infinity','infinity','infinity');
ANALYZE dense_minmax;
DO $$
DECLARE fmt text; batch text; col text; predicate text; q text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH batch IN ARRAY ARRAY['1024','4096'] LOOP
      PERFORM set_config('vexec.batch_rows',batch,true);
      FOREACH col IN ARRAY ARRAY['s','a','b','o','d','ts','f4','f8'] LOOP
        FOREACH predicate IN ARRAY ARRAY['true','i<=1','i<=63','i<=64','i<=65',
          'i<=1023','i<=1024','i<=1025','i%7=0','i%67=0','i%109=0','false'] LOOP
          q:=format('SELECT min(%1$s) AS lo,max(%1$s) AS hi,
            min(%1$s) FILTER(WHERE i%%2=0) AS flo,max(%1$s) FILTER(WHERE i%%3=0) AS fhi
            FROM dense_minmax WHERE %2$s',col,predicate);
          SET LOCAL vexec.mode=off;
          EXECUTE 'CREATE TEMP TABLE mm_ref AS '||q;
          SET LOCAL vexec.mode=force;
          EXECUTE 'CREATE TEMP TABLE mm_got AS '||q;
          IF EXISTS ((TABLE mm_ref EXCEPT ALL TABLE mm_got) UNION ALL
                     (TABLE mm_got EXCEPT ALL TABLE mm_ref)) THEN
            RAISE EXCEPTION 'minmax mismatch in % at % rows: %',fmt,batch,q;
          END IF;
          DROP TABLE mm_ref,mm_got;
        END LOOP;
      END LOOP;
    END LOOP;
  END LOOP;
  -- Ties must keep the last sign of zero, even across batches.
  SET LOCAL vexec.mode=off;
  CREATE TEMP TABLE mm_zero AS SELECT i,
    CASE WHEN i%2=0 THEN '0'::real ELSE '-0'::real END AS f4,
    CASE WHEN i%2=0 THEN '-0'::float8 ELSE '0'::float8 END AS f8
    FROM generate_series(1,8193) i;
  SET LOCAL vexec.mode=force;
  CREATE TEMP TABLE mm_signs AS
    SELECT min(f4) AS a,max(f4) AS b,min(f8) AS c,max(f8) AS d,
      min(f4) FILTER (WHERE i<=8192) AS e,max(f8) FILTER (WHERE i<=8192) AS f
    FROM mm_zero;
  IF EXISTS (SELECT FROM mm_signs
    WHERE float4send(a) IS DISTINCT FROM float4send('-0')
       OR float4send(b) IS DISTINCT FROM float4send('-0')
       OR float8send(c) IS DISTINCT FROM float8send('0')
       OR float8send(d) IS DISTINCT FROM float8send('0')
       OR float4send(e) IS DISTINCT FROM float4send('0')
       OR float8send(f) IS DISTINCT FROM float8send('-0')) THEN
    RAISE EXCEPTION 'minmax changed sign of zero';
  END IF;
  DROP TABLE mm_signs,mm_zero;
  -- Compute arguments lazily on only the FILTER's selected rows.
  SET LOCAL vexec.mode=off;
  CREATE TEMP TABLE mm_ref AS SELECT min(a+1) FILTER(WHERE a<2147483647),
    max(b-1) FILTER(WHERE b>'-9223372036854775808') FROM dense_minmax;
  SET LOCAL vexec.mode=force;
  CREATE TEMP TABLE mm_got AS SELECT min(a+1) FILTER(WHERE a<2147483647),
    max(b-1) FILTER(WHERE b>'-9223372036854775808') FROM dense_minmax;
  IF EXISTS ((TABLE mm_ref EXCEPT ALL TABLE mm_got) UNION ALL
             (TABLE mm_got EXCEPT ALL TABLE mm_ref)) THEN
    RAISE EXCEPTION 'filtered expression minmax mismatch';
  END IF;
  DROP TABLE mm_ref,mm_got;
  EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT min(a),max(b),min(f4),max(f8) FROM dense_minmax' INTO p;
  IF p#>>'{0,Plan,Custom Plan Provider}' IS DISTINCT FROM 'VecAgg' THEN
    RAISE EXCEPTION 'plain vector aggregation was not exercised: %',p;
  END IF;
END $$;
DROP TABLE dense_minmax;
RESET vexec.mode;
