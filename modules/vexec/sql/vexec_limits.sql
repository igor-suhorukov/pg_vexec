-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=off;
CREATE TABLE limit_input AS SELECT i id,repeat('x',1000) payload FROM generate_series(1,12000) i;
ANALYZE limit_input;
CREATE FUNCTION limit_answer(q text,m text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
  PERFORM set_config('vexec.mode',m,true);
  EXECUTE 'SELECT string_agg(x::text,'','' ORDER BY x::text COLLATE "C") FROM ('||q||') x' INTO r;
  RETURN r;
END $$;
DO $$
DECLARE q text; f text; pages bool; p jsonb;
BEGIN
  FOREACH f IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',f,true);
    FOREACH pages IN ARRAY ARRAY[true,false] LOOP
      PERFORM set_config('vexec.heap_page_reader',pages::text,true);
      FOREACH q IN ARRAY ARRAY[
        'SELECT id FROM limit_input WHERE id>0 LIMIT 1',
        'SELECT id FROM limit_input WHERE id>11000 OFFSET 3 LIMIT 5',
        'SELECT id FROM limit_input WHERE id<0 LIMIT 1',
        'SELECT 1/(id-2) FROM limit_input WHERE id>0 LIMIT 1',
        'SELECT id FROM limit_input WHERE id>0 LIMIT 0',
        'SELECT count(*) FROM limit_input LIMIT 1',
        'SELECT id FROM limit_input ORDER BY id DESC LIMIT 1'] LOOP
        IF limit_answer(q,'off') IS DISTINCT FROM limit_answer(q,'force') THEN
          RAISE EXCEPTION 'limit mismatch: %, %, %',q,f,pages;
        END IF;
      END LOOP;
    END LOOP;
  END LOOP;
  SET LOCAL vexec.mode=force;
  SET LOCAL vexec.heap_page_reader=on;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) SELECT id FROM limit_input WHERE id>0 LIMIT 1' INTO p;
  IF p->0->'Plan'->'Plans'->0->>'Initial Batch Rows'<>'1' OR
     (p->0->'Plan'->'Plans'->0->>'Heap Pages')::int>2 THEN
    RAISE EXCEPTION 'unbounded first batch: %',p;
  END IF;
  -- A rare non-prefilterable predicate must recover batch throughput.
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) SELECT id FROM limit_input WHERE id%12000=0 LIMIT 1' INTO p;
  IF (p->0->'Plan'->'Plans'->0->>'Batches')::int>30 OR
     (p->0->'Plan'->'Plans'->0->>'Actual Rows')::numeric<>1 THEN
    RAISE EXCEPTION 'rare LIMIT filter stayed row-sized: %',p;
  END IF;
END $$;
-- Unknown runtime bounds keep the regular batch and remain correct.
SET vexec.mode=force;
SET plan_cache_mode=force_generic_plan;
PREPARE dynamic_limit(int) AS SELECT id FROM limit_input WHERE id>0 LIMIT $1;
EXECUTE dynamic_limit(1);
EXECUTE dynamic_limit(0);
DEALLOCATE dynamic_limit;
RESET plan_cache_mode;
DROP FUNCTION limit_answer(text,text);
DROP TABLE limit_input;
RESET vexec.mode;
