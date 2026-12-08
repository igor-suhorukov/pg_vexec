-- SPDX-License-Identifier: Apache-2.0
-- Reuse the reader corpus: NULL, empty, rounded boxes, curves, SRIDs,
-- toast, and nonfinite coordinates all retain the native XY semantics.
CREATE TABLE xy_a AS SELECT id,g FROM geoms;
CREATE TABLE xy_b AS SELECT id,g FROM geoms;
ANALYZE xy_a; ANALYZE xy_b;
CREATE FUNCTION xy_answer(q text,m text,f text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
 PERFORM set_config('vexec.mode',m,true);
 PERFORM set_config('vexec.batch_format',f,true);
 EXECUTE q INTO r;
 RETURN r;
END $$;
DO $$
DECLARE op text; q text; f text; m text; p jsonb;
BEGIN
 FOREACH op IN ARRAY ARRAY['&&','~=','~','@','<<','&<','<<|','&<|','&>','>>','|&>','|>>'] LOOP
  FOREACH q IN ARRAY ARRAY[
   format('SELECT count(*) FROM xy_a a,xy_b b WHERE a.g %s b.g',op),
   format('SELECT count(*) FROM xy_b b,xy_a a WHERE b.g %s a.g',op)] LOOP
   FOREACH f IN ARRAY ARRAY['postgres','arrow'] LOOP
    FOREACH m IN ARRAY ARRAY['auto','force'] LOOP
     IF xy_answer(q,'off',f) IS DISTINCT FROM xy_answer(q,m,f) THEN
      RAISE EXCEPTION 'XY count mismatch: %, %, %',q,m,f;
     END IF;
    END LOOP;
   END LOOP;
   SET LOCAL vexec.mode=auto;
   EXECUTE 'EXPLAIN (ANALYZE,TIMING OFF,FORMAT JSON) '||q INTO p;
   IF p::text NOT LIKE '%SpatialPairCount%' OR p::text NOT LIKE '%packed masks%' THEN
    RAISE EXCEPTION 'XY pairs not fused/packed: %',p;
   END IF;
  END LOOP;
 END LOOP;
END $$;
SET work_mem='64kB';
SELECT xy_answer('SELECT count(*) FROM xy_a a,xy_b b WHERE a.g && b.g','off','postgres')=
       xy_answer('SELECT count(*) FROM xy_a a,xy_b b WHERE a.g && b.g','force','arrow') AS spill_same;
TRUNCATE xy_a;
SELECT xy_answer('SELECT count(*) FROM xy_a a,xy_b b WHERE a.g && b.g','off','postgres')=
       xy_answer('SELECT count(*) FROM xy_a a,xy_b b WHERE a.g && b.g','force','arrow') AS empty_same;
DROP FUNCTION xy_answer(text,text,text);
DROP TABLE xy_a,xy_b;
RESET work_mem;
RESET vexec.mode;
RESET vexec.batch_format;
