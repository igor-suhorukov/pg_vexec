-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
CREATE TABLE metadata_text (id int, t text);
ALTER TABLE metadata_text ALTER COLUMN t SET COMPRESSION pglz;
INSERT INTO metadata_text SELECT i,CASE i%5 WHEN 0 THEN NULL WHEN 1 THEN ''
  WHEN 2 THEN 'abc' WHEN 3 THEN U&'\041F\0440\0438\0432\0435\0442\+01F642'
  ELSE repeat(md5(i::text),512) END FROM generate_series(1,4097)i;
CREATE TABLE metadata_external (id int, t text);
ALTER TABLE metadata_external ALTER COLUMN t SET STORAGE EXTERNAL;
INSERT INTO metadata_external SELECT i,CASE WHEN i%11=0 THEN NULL
  ELSE repeat(md5(i::text),512) END FROM generate_series(1,513)i;
VACUUM FREEZE ANALYZE metadata_text;
VACUUM FREEZE ANALYZE metadata_external;
CREATE FUNCTION pg_temp.metadata_answer(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
  EXECUTE 'SELECT md5(coalesce(string_agg(q::text,'','' ORDER BY q::text COLLATE "C"),''''))
    FROM ('||q||')q' INTO r;
  RETURN r;
EXCEPTION WHEN OTHERS THEN RETURN SQLSTATE||':'||SQLERRM;
END $$;
DO $$
DECLARE fmt text; layout text; tab text; q text; expected text; actual text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH layout IN ARRAY ARRAY['datum','format','offsets','view'] LOOP
      PERFORM set_config('vexec.batch_varlena_layout',layout,true);
      FOREACH tab IN ARRAY ARRAY['metadata_text','metadata_external'] LOOP
        FOREACH q IN ARRAY ARRAY[
          'SELECT id,octet_length(t),length(t) FROM '||tab,
          'SELECT sum(octet_length(t)) FROM '||tab,
          'SELECT min(t COLLATE "C"),max(t COLLATE "C"),
             min(t COLLATE "C") FILTER (WHERE id%7=0),
             max(t COLLATE "C") FILTER (WHERE id>4096),
             min(t COLLATE "C") FILTER (WHERE t IS NULL) FROM '||tab,
          'SELECT id,CASE WHEN id%3=0 THEN octet_length(t) ELSE 7 END FROM '||tab,
          'SELECT id,coalesce(octet_length(t),-1) FROM '||tab||' WHERE id%7=0',
          'SELECT id,octet_length(''abc''::text),octet_length(NULL::text) FROM '||tab,
          'SELECT id,octet_length(t||''x'') FROM '||tab,
          'SELECT octet_length(t) FROM '||tab||' WHERE false'
        ] LOOP
          SET LOCAL vexec.mode=off;
          expected:=pg_temp.metadata_answer(q);
          SET LOCAL vexec.mode=force;
          IF expected IS DISTINCT FROM pg_temp.metadata_answer(q) THEN
            RAISE EXCEPTION 'text mismatch in %/%: %',fmt,layout,q; END IF;
        END LOOP;
      END LOOP;
    END LOOP;
  END LOOP;
  SET LOCAL vexec.batch_format=postgres;
  SET LOCAL vexec.batch_varlena_layout=datum;
  EXECUTE 'EXPLAIN (ANALYZE,BUFFERS,VERBOSE,FORMAT JSON)
    SELECT sum(octet_length(t)) FROM metadata_external' INTO p;
  IF NOT jsonb_path_exists(p,'$.**."Kernel Steps" ? (@ > 0)') OR
     p::text LIKE '%Row-by-Row Targets%' THEN
    RAISE EXCEPTION 'metadata length did not use its kernel: %',p; END IF;
  IF (p#>>'{0,Plan,Shared Hit Blocks}')::bigint +
     (p#>>'{0,Plan,Shared Read Blocks}')::bigint >
     2*pg_relation_size('metadata_external')/current_setting('block_size')::bigint+32 THEN
    RAISE EXCEPTION 'octet length fetched external TOAST contents: %',p; END IF;
  SET LOCAL plan_cache_mode=force_generic_plan;
  EXECUTE 'PREPARE metadata_param(text) AS SELECT sum(octet_length($1||t)) FROM metadata_text';
  EXECUTE 'EXECUTE metadata_param(''abc'')' INTO expected;
  SET LOCAL vexec.mode=off;
  SELECT sum(octet_length('abc'||t))::text INTO actual FROM metadata_text;
  IF expected IS DISTINCT FROM actual THEN RAISE EXCEPTION 'metadata parameter mismatch'; END IF;
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXECUTE metadata_param(NULL)' INTO expected;
  IF expected IS NOT NULL THEN RAISE EXCEPTION 'NULL metadata parameter changed'; END IF;
  EXECUTE 'DEALLOCATE metadata_param';
END $$;
-- Adjacent % signs, overlapping literals, anchored ends, UTF8 and fallbacks.
CREATE TEMP TABLE like_parts AS
  SELECT i, (ARRAY[NULL,'','a','aa','aaa','aaaa','aaaaa','aba','ababa','ababaaba',
                   'ab_%aba',U&'a\041Fb\041F',repeat('xy',2000)||'ab'])
            [i%13+1] AS t
  FROM generate_series(1,1031) i;
-- Two-byte fragments at vector boundaries and in the final partial vector.
INSERT INTO like_parts
  SELECT 2000+i,repeat('z',i)||'ab'||repeat('z',i)||'cdef'
  FROM generate_series(0,66) i;
DO $$
DECLARE fmt text; layout text; pat text; q text; expected text;
BEGIN
  SET LOCAL vexec.batch_rows=1024;
  FOREACH pat IN ARRAY ARRAY['aa%aa','%aa%aa','aa%aa%','%%aa%%%aa%%','a%b%a',
      '%ab%cd%ef%','%ab%ab%','%zz%de%','%ab%xy%',
      '%a%b%c%','%a%bc%','%ab%f%','%a%a%a%',
      '%ab%aba%','ab%ab%aba','a%a%a%a%a','xy%yx%ab',U&'%\041F%b%\041F',
      '%ab%','%x%','%baab%','%aa%','%absent%',
      'ab\_%aba','ab%\%%a','a%_a','%x%y%z%',repeat('x%',17)] LOOP
    q := format('SELECT i,t LIKE %1$L,t NOT LIKE %1$L,t::char(8) LIKE %1$L
                 FROM like_parts WHERE i%%7<>1',pat);
    SET LOCAL vexec.mode=off;
    expected := pg_temp.metadata_answer(q);
    SET LOCAL vexec.mode=force;
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      PERFORM set_config('vexec.batch_format',fmt,true);
      FOREACH layout IN ARRAY ARRAY['datum','offsets','view'] LOOP
        PERFORM set_config('vexec.batch_varlena_layout',layout,true);
        IF expected LIKE 'ERROR%' OR expected IS DISTINCT FROM pg_temp.metadata_answer(q) THEN
          RAISE EXCEPTION 'LIKE mismatch for % in %/%',pat,fmt,layout;
        END IF;
      END LOOP;
    END LOOP;
  END LOOP;
END $$;
DROP TABLE like_parts;
-- A text Datum supplied by an extension need not contain valid UTF8.
-- octet_length still uses its byte size, without decoding its contents.
CREATE FUNCTION pg_temp.raw_metadata_text(bytea) RETURNS text
  LANGUAGE internal IMMUTABLE STRICT AS 'byteasend';
DO $$
DECLARE expected text;
BEGIN
  SET LOCAL vexec.mode=off;
  CREATE TEMP TABLE metadata_bad AS SELECT i,pg_temp.raw_metadata_text(
    decode(CASE i%3 WHEN 0 THEN '610062' WHEN 1 THEN '61c3' ELSE '618062' END,'hex')) AS t
    FROM generate_series(1,1025)i;
  expected:=pg_temp.metadata_answer('SELECT i,octet_length(t) FROM metadata_bad');
  SET LOCAL vexec.mode=force;
  SET LOCAL vexec.batch_varlena_layout=datum;
  IF expected IS DISTINCT FROM pg_temp.metadata_answer('SELECT i,octet_length(t) FROM metadata_bad') THEN
    RAISE EXCEPTION 'malformed text octet length changed'; END IF;
  DROP TABLE metadata_bad;
END $$;
BEGIN;
ALTER FUNCTION pg_catalog.octet_length(text) SET search_path=pg_catalog;
SET LOCAL vexec.mode=force;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT octet_length(t) FROM metadata_text' INTO p;
  IF p::text NOT LIKE '%Row-by-Row Targets%' THEN RAISE EXCEPTION 'function settings bypassed'; END IF;
END $$;
ROLLBACK;
BEGIN;
CREATE ROLE vexec_metadata_guard;
GRANT SELECT ON metadata_text TO vexec_metadata_guard;
REVOKE EXECUTE ON FUNCTION pg_catalog.octet_length(text) FROM PUBLIC;
SET LOCAL ROLE vexec_metadata_guard;
SET LOCAL vexec.mode=force;
DO $$
BEGIN
  BEGIN
    PERFORM pg_catalog.octet_length(t) FROM metadata_text;
    RAISE EXCEPTION 'missing length EXECUTE was bypassed';
  EXCEPTION WHEN insufficient_privilege THEN NULL;
  END;
END $$;
ROLLBACK;
-- Binary comparisons and lengths on unencoded bytes, including embedded
-- zeroes, an empty value, trailing spaces, NULLs and out-of-line payloads.
CREATE TEMP TABLE metadata_ids (id int, a bytea, b bytea);
ALTER TABLE metadata_ids ALTER COLUMN a SET STORAGE EXTERNAL;
INSERT INTO metadata_ids
  SELECT i,CASE i%7 WHEN 0 THEN NULL WHEN 1 THEN ''::bytea
    WHEN 2 THEN decode('00ff20','hex') WHEN 3 THEN decode('00ff','hex')
    WHEN 4 THEN decode(repeat('ffe100',1024),'hex')
    ELSE int8send(i::bigint) END,
    CASE WHEN i%5<>0 THEN decode('00ff','hex') END
  FROM generate_series(1,4097)i;
DO $$
DECLARE fmt text; layout text; q text; expected text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  q := 'SELECT id, length(a), octet_length(a), a=b, a<>b, a=decode(''00ff'',''hex''),
               decode(''00ff20'',''hex'')<>a FROM metadata_ids WHERE id%3<>1';
  SET LOCAL vexec.mode=off;
  expected:=pg_temp.metadata_answer(q);
  SET LOCAL vexec.mode=force;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH layout IN ARRAY ARRAY['datum','offsets','view'] LOOP
      PERFORM set_config('vexec.batch_varlena_layout',layout,true);
      IF length(expected)<>32 OR expected IS DISTINCT FROM pg_temp.metadata_answer(q)
      THEN RAISE EXCEPTION 'bytea mismatch in %/%',fmt,layout; END IF;
    END LOOP;
  END LOOP;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
    SELECT octet_length(a),length(b) FROM metadata_ids WHERE a<>b' INTO p;
  IF NOT jsonb_path_exists(p,'$.**."Kernel Steps" ? (@ > 0)')
     OR jsonb_path_exists(p,'$.**."Fallback Steps" ? (@ > 0)')
     OR p::text LIKE '%Row-by-Row Targets%'
  THEN RAISE EXCEPTION 'expected bytea kernels: %',p; END IF;
END $$;
DROP TABLE metadata_ids;
DROP FUNCTION pg_temp.raw_metadata_text(bytea),pg_temp.metadata_answer(text);
DROP TABLE metadata_text,metadata_external;
RESET vexec.mode;
