-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=off;
CREATE TEMP TABLE fused_input AS SELECT i AS id,
  CASE WHEN i%17=0 THEN NULL ELSE i%29-14 END AS a, i%7 AS k,
  CASE WHEN i%257=0 THEN NULL ELSE i END AS occasional_null
  FROM generate_series(1,8193) i;
ANALYZE fused_input;
-- Compare rows, NULLs and the original error text. In particular cancellation
-- must not hide an overflow of an intermediate int4 expression.
DO $$
DECLARE fmt text; q text; mode text; expected text; actual text;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT sum((a+7)*3) FROM fused_input',
      -- Full 64-row words followed by a partial one. Check both endpoints
      -- and intermediate overflow even when the last operation cancels it.
      'SELECT sum((7-id)*(-13)) FROM fused_input',
      'SELECT sum((occasional_null+5)*3) FROM fused_input',
      'SELECT sum((id+5)*3) FROM fused_input WHERE id%509<>0',
      'SELECT sum((id+2147483647)*0) FROM fused_input',
      'SELECT sum(((-2147483647)-id)*0) FROM fused_input',
      'SELECT sum((id+2147475455)*0) FROM fused_input',
      'SELECT sum((id+2147475455)*0) FROM fused_input WHERE id<=8192',
      'SELECT sum(3*(7-a)) FROM fused_input',
      'SELECT sum(((a*(-3))+7)*(-2)) FROM fused_input',
      'SELECT sum((4-(3*(a+7)))-9) FROM fused_input',
      'SELECT sum((a+7)*3) FROM fused_input WHERE id%3<>0',
      'SELECT sum((a+7)*3) FROM fused_input WHERE a IS NULL',
      'SELECT sum((a+7)*3) FROM fused_input WHERE false',
      'SELECT sum((a+2147483647)-2147483647) FROM fused_input',
      'SELECT sum((a*(-2147483647))*0) FROM fused_input',
      'SELECT sum((a+2147483647)*3) FROM fused_input LIMIT 0',
      'SELECT sum((a+7)*3) FROM fused_input WHERE id%3<>0 AND 10/(id%3)>0',
      'SELECT sum((a+7)*3) FROM fused_input WHERE 10/(id%3)>0',
      'SELECT sum((a+7)*3) FILTER (WHERE id%2=0) FROM fused_input',
      'SELECT count(*) FILTER (WHERE a<>1),sum(id) FILTER (WHERE a<3),sum(a) FILTER (WHERE id>64) FROM fused_input WHERE id%3<>0',
      'SELECT k,count(*) FILTER (WHERE a>=0),sum(id) FILTER (WHERE a<0),count(*) FILTER (WHERE a IS NULL) FROM fused_input GROUP BY k ORDER BY k',
      'SELECT sum((-32768)::int2),avg(2147483647),sum(1),avg(4::int2) FROM fused_input',
      'SELECT sum(9223372036854775807::bigint),avg((-9223372036854775808)::bigint) FROM fused_input',
      'SELECT sum(-17) FILTER (WHERE a<0),avg(9::bigint) FILTER (WHERE a>0),sum(1) FILTER (WHERE id<0) FROM fused_input WHERE id%3<>0',
      'SELECT sum(NULL::int),avg(NULL::bigint),min(NULL::text),bool_or(NULL::bool) FROM fused_input',
      'SELECT min(-3),max(''abc''::text),bool_and(true),bool_or(false) FROM fused_input WHERE a IS NULL',
      'SELECT k,sum(2),avg(-3::bigint),min(4) FROM fused_input GROUP BY k ORDER BY k',
      'SELECT sum(a+7),sum(a*3) FROM fused_input',
      'SELECT sum(a*a) FROM fused_input',
      'SELECT sum(a+NULL) FROM fused_input',
      'SELECT sum(((((a+1)+2)+3)+4)+5) FROM fused_input',
      'SELECT sum((a+7)*3) FROM fused_input GROUP BY k ORDER BY k'
    ] LOOP
      FOREACH mode IN ARRAY ARRAY['off','force'] LOOP
        PERFORM set_config('vexec.mode',mode,true);
        BEGIN
          EXECUTE 'SELECT array_agg(row_to_json(s)::text)::text FROM ('||q||') s' INTO actual;
        EXCEPTION WHEN OTHERS THEN actual := SQLSTATE||':'||SQLERRM;
        END;
        IF mode='off' THEN expected := actual;
        ELSIF actual IS DISTINCT FROM expected THEN
          RAISE EXCEPTION 'fused sum mismatch in % for %: % <> %',fmt,q,expected,actual;
        END IF;
      END LOOP;
    END LOOP;
  END LOOP;
END $$;
-- Verify the fast path actually runs and its switch retains the ordinary
-- vector program. A rescan gets a fresh aggregate state and parameter.
DO $$
DECLARE p jsonb; answer bigint;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL vexec.mode=force;
  SET LOCAL vexec.enable_fused_agg=on;
  EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT sum((a+7)*3) FROM fused_input' INTO p;
  IF coalesce((p#>>'{0,Plan,Fused Expression Batches}')::int,0)=0 THEN
    RAISE EXCEPTION 'fused sum was not used: %',p;
  END IF;
  SET LOCAL vexec.enable_fused_agg=off;
  EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT sum((a+7)*3) FROM fused_input' INTO p;
  IF p::text LIKE '%Fused Expression Batches%' THEN RAISE EXCEPTION 'ignored fusion switch'; END IF;
  SET LOCAL vexec.enable_fused_agg=on;
  SET LOCAL plan_cache_mode=force_generic_plan;
  EXECUTE 'PREPARE fused_param(int) AS SELECT sum((a+$1)*3) FROM fused_input';
  EXECUTE 'EXECUTE fused_param(7)' INTO answer;
  IF answer IS DISTINCT FROM (SELECT sum((a+7)*3) FROM fused_input) THEN
    RAISE EXCEPTION 'wrong first parameter';
  END IF;
  EXECUTE 'EXECUTE fused_param(-2)' INTO answer;
  IF answer IS DISTINCT FROM (SELECT sum((a-2)*3) FROM fused_input) THEN
    RAISE EXCEPTION 'stale parameter';
  END IF;
  EXECUTE 'DEALLOCATE fused_param';
END $$;
DROP TABLE fused_input;
RESET vexec.mode;
