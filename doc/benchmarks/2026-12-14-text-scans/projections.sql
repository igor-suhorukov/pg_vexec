-- SPDX-License-Identifier: Apache-2.0
-- Check each actual projected row against the native scan on the same heap.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL vexec.batch_rows=1024;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL synchronize_seqscans=off;
CREATE TEMP TABLE widths (
  a smallint, b integer, c bigint, d real, e float8, f date, g smallint
);
INSERT INTO widths
  SELECT i, -i, i::bigint * 1000000, i / 3.0, i / 7.0, date '2000-01-01'+i, i
  FROM generate_series(1,1111) i;
ALTER TABLE widths ADD COLUMN h integer DEFAULT 42;
ALTER TABLE widths ADD COLUMN t text DEFAULT 'before';
ALTER TABLE widths ADD COLUMN u text DEFAULT 'second';
ALTER TABLE widths ALTER COLUMN t SET STORAGE EXTERNAL;
INSERT INTO widths
  SELECT CASE WHEN i%257<>64 THEN i END, -i, i::bigint * 1000000,
         i / 3.0, i / 7.0, date '2000-01-01'+i, i, nullif(i%97,1),
         CASE WHEN i%131=0 THEN repeat(md5(i::text),128)
              WHEN i%31>0 THEN repeat('x',i%141) END,
         CASE WHEN i%79<>3 THEN repeat('y',i%197) END
  FROM generate_series(1112,3201) i;
INSERT INTO widths
  SELECT i, -i, i::bigint * 1000000, i / 3.0, i / 7.0, date '2000-01-01'+i,
         i, i, 'after'||i, repeat('z',i%147)
  FROM generate_series(3202,5401) i;
ANALYZE widths;
DO $$
DECLARE
  cols text[] := ARRAY['a','b','c','d','e','f','g','h'];
  tests text[] := ARRAY['a,b','b,c','c,d','d,e','e,f','f,g','g,h',
                        'a,h','h,t','h,u','t','u','t,u','a,u','a,t'];
  projection text;
  q text;
  fmt text;
  expected text[];
  result text[];
  item record;
  plan text;
BEGIN
  FOR n IN 1..8 LOOP
    tests := array_append(tests, array_to_string(cols[1:n], ','));
    IF n > 1 THEN
      tests := array_append(tests, cols[n]);
    END IF;
  END LOOP;
  FOREACH projection IN ARRAY tests LOOP
    q := 'SELECT ' || projection || ' FROM widths';
    SET LOCAL vexec.mode=off;
    expected := ARRAY[]::text[];
    FOR item IN EXECUTE q LOOP
      expected := array_append(expected, item::text);
    END LOOP;
    SET LOCAL vexec.mode=force;
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      PERFORM set_config('vexec.batch_format',fmt,true);
      EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO plan;
      IF plan NOT LIKE '%VecScan%' AND plan NOT LIKE '%Vec Seq Scan%' THEN
        RAISE EXCEPTION 'no vector scan for % in %', q, fmt;
      END IF;
      result := ARRAY[]::text[];
      FOR item IN EXECUTE q LOOP
        result := array_append(result, item::text);
      END LOOP;
      IF result IS DISTINCT FROM expected THEN
        RAISE EXCEPTION 'result mismatch for % in %', q, fmt;
      END IF;
    END LOOP;
  END LOOP;
  RAISE NOTICE '% projections matched in both layouts', cardinality(tests);
END $$;
ROLLBACK;
