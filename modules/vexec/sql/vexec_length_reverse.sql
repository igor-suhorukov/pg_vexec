-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
CREATE TABLE reverse_input AS SELECT i AS id,
  CASE i%6 WHEN 0 THEN NULL WHEN 1 THEN '' WHEN 2 THEN 'abcdef'
    WHEN 3 THEN U&'\041F\0440\0438\0432\0435\0442'
    WHEN 4 THEN U&'e\0301\+01F642' ELSE repeat(md5(i::text),128) END AS t
  FROM generate_series(1,16385)i;
ANALYZE reverse_input;
CREATE FUNCTION pg_temp.reverse_answer(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
  EXECUTE 'SELECT md5(coalesce(string_agg(q::text,'','' ORDER BY q::text COLLATE "C"),''''))
    FROM ('||q||') q' INTO r;
  RETURN r;
EXCEPTION WHEN OTHERS THEN RETURN SQLSTATE||':'||SQLERRM;
END $$;
DO $$
DECLARE fmt text; layout text; q text; expected text; actual text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH layout IN ARRAY ARRAY['format','datum','offsets'] LOOP
      PERFORM set_config('vexec.batch_varlena_layout',layout,true);
      FOREACH q IN ARRAY ARRAY[
        'SELECT id,length(reverse(t)) FROM reverse_input',
        'SELECT id,char_length(reverse(t)),character_length(reverse(t)) FROM reverse_input',
        'SELECT sum(length(reverse(t))) FROM reverse_input WHERE id%7=0',
        'SELECT id,CASE WHEN id%3=0 THEN length(reverse(t)) ELSE length(reverse(t||''x'')) END
         FROM reverse_input',
        'SELECT id,coalesce(length(reverse(t)),7),length(reverse(coalesce(t,''xyz''))) FROM reverse_input',
        'SELECT length(reverse((id+2147483647)::text)) FROM reverse_input',
        'SELECT length(reverse(CASE WHEN id<0 THEN (id+2147483647)::text ELSE t END)) FROM reverse_input',
        'SELECT length(reverse(t)) FROM reverse_input WHERE false',
        'SELECT length(reverse(convert_to(t,''UTF8''))) FROM reverse_input',
        'SELECT octet_length(reverse(t)) FROM reverse_input'
      ] LOOP
        SET LOCAL vexec.mode=off;
        expected:=pg_temp.reverse_answer(q);
        SET LOCAL vexec.mode=force;
        actual:=pg_temp.reverse_answer(q);
        IF expected IS DISTINCT FROM actual THEN
          RAISE EXCEPTION 'reverse length mismatch in %/% for %: % <> %',fmt,layout,q,expected,actual;
        END IF;
      END LOOP;
    END LOOP;
    SET LOCAL vexec.batch_varlena_layout=format;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT length(reverse(t)) FROM reverse_input' INTO p;
    IF (p#>>'{0,Plan,Kernel Steps}')::int IS DISTINCT FROM 1 OR
       p::text LIKE '%Row-by-Row Targets%' THEN
      RAISE EXCEPTION 'reverse length not fused: %',p; END IF;
  END LOOP;
  SET LOCAL plan_cache_mode=force_generic_plan;
  EXECUTE 'PREPARE reverse_param(text) AS SELECT sum(length(reverse($1||t))) FROM reverse_input';
  EXECUTE 'EXECUTE reverse_param(''abc'')' INTO actual;
  SET LOCAL vexec.mode=off;
  SELECT sum(length(reverse('abc'||t)))::text INTO expected FROM reverse_input;
  IF actual IS DISTINCT FROM expected THEN RAISE EXCEPTION 'reverse parameter mismatch'; END IF;
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXECUTE reverse_param(NULL)' INTO actual;
  IF actual IS NOT NULL THEN RAISE EXCEPTION 'NULL reverse parameter changed'; END IF;
  EXECUTE 'DEALLOCATE reverse_param';
END $$;
-- ASCII prefixes on either side of the word and vector boundaries.
CREATE TEMP TABLE reverse_edges AS
  SELECT n,repeat('a',n)||U&'\041F\+01F642'||repeat('z',130-n) AS mixed,
         repeat('b',n) AS ascii_text FROM generate_series(0,130) n;
DO $$
DECLARE layout text; expected text; q text := 'SELECT n,length(mixed),length(reverse(mixed)),
  length(ascii_text),length(reverse(ascii_text)) FROM reverse_edges';
BEGIN
  SET LOCAL vexec.mode=off;
  expected:=pg_temp.reverse_answer(q);
  SET LOCAL vexec.mode=force;
  FOREACH layout IN ARRAY ARRAY['datum','offsets','view'] LOOP
    PERFORM set_config('vexec.batch_varlena_layout',layout,true);
    IF expected IS DISTINCT FROM pg_temp.reverse_answer(q) THEN
      RAISE EXCEPTION 'length after ASCII prefix changed in %',layout; END IF;
  END LOOP;
END $$;
DROP TABLE reverse_edges;
-- Internal test alias: byteasend copies the varlena bytes unchanged. This
-- admits malformed text an extension could supply, without client decoding.
CREATE FUNCTION pg_temp.raw_text(bytea) RETURNS text
  LANGUAGE internal IMMUTABLE STRICT AS 'byteasend';
SET vexec.mode=off;
CREATE TABLE reverse_bad AS SELECT i AS id,
  pg_temp.raw_text(decode(repeat('61',(i/4)%131)||CASE i%4 WHEN 0 THEN '61006263' WHEN 1 THEN '61c3'
    WHEN 2 THEN '618062' ELSE '61c32862' END,'hex')) AS t
  FROM generate_series(1,10001)i;
DO $$
DECLARE fmt text; layout text; i int; q text; expected text;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH layout IN ARRAY ARRAY['datum','offsets'] LOOP
      PERFORM set_config('vexec.batch_varlena_layout',layout,true);
      FOR i IN 0..3 LOOP
        q:=format('SELECT id,length(reverse(t)) FROM reverse_bad WHERE id%%4=%s',i);
        SET LOCAL vexec.mode=off;
        expected:=pg_temp.reverse_answer(q);
        SET LOCAL vexec.mode=force;
        IF expected IS DISTINCT FROM pg_temp.reverse_answer(q) THEN
          RAISE EXCEPTION 'malformed reverse text changed: %/%/%',fmt,layout,i; END IF;
      END LOOP;
    END LOOP;
  END LOOP;
END $$;
DROP TABLE reverse_bad;
DROP FUNCTION pg_temp.raw_text(bytea);
-- A different function named reverse must retain its calls and result.
CREATE FUNCTION pg_temp.reverse(text) RETURNS text LANGUAGE plpgsql IMMUTABLE STRICT
  AS $$ BEGIN RETURN $1||'x'; END $$;
DO $$
DECLARE expected text;
BEGIN
  SET LOCAL vexec.mode=off;
  expected:=pg_temp.reverse_answer('SELECT length(pg_temp.reverse(t)) FROM reverse_input');
  SET LOCAL vexec.mode=force;
  IF expected IS DISTINCT FROM pg_temp.reverse_answer('SELECT length(pg_temp.reverse(t)) FROM reverse_input') THEN
    RAISE EXCEPTION 'non-builtin reverse call changed'; END IF;
END $$;
BEGIN;
ALTER FUNCTION pg_catalog.reverse(text) SET search_path=pg_catalog;
SET LOCAL vexec.mode=force;
DO $$
DECLARE p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT length(pg_catalog.reverse(t)) FROM reverse_input' INTO p;
  IF p::text NOT LIKE '%Row-by-Row Targets%' THEN RAISE EXCEPTION 'reverse settings bypassed: %',p; END IF;
END $$;
ROLLBACK;
BEGIN;
CREATE ROLE vexec_reverse_guard;
GRANT SELECT ON reverse_input TO vexec_reverse_guard;
REVOKE EXECUTE ON FUNCTION pg_catalog.reverse(text) FROM PUBLIC;
SET LOCAL ROLE vexec_reverse_guard;
SET LOCAL vexec.mode=force;
DO $$
BEGIN
  BEGIN
    PERFORM length(pg_catalog.reverse(t)) FROM reverse_input;
    RAISE EXCEPTION 'missing reverse EXECUTE was bypassed';
  EXCEPTION WHEN insufficient_privilege THEN NULL;
  END;
END $$;
ROLLBACK;
DROP FUNCTION pg_temp.reverse(text),pg_temp.reverse_answer(text);
DROP TABLE reverse_input;
RESET vexec.mode;
