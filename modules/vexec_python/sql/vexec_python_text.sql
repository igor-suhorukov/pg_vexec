-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec_python CASCADE;
CREATE SCHEMA pytext;
SET search_path = pytext, public;
SET max_parallel_workers_per_gather = 0;
SET vexec.mode = off;
SET vexec.batch_rows = 1024;
CREATE TABLE samples(i int, k int, s text);
ALTER TABLE samples ALTER COLUMN s SET STORAGE EXTERNAL;
INSERT INTO samples SELECT i,i%7,CASE i%9
  WHEN 0 THEN NULL WHEN 1 THEN '' WHEN 2 THEN 'abcdefghijkl' WHEN 3 THEN 'abcdefghijklm'
  WHEN 4 THEN U&'\03B1\03B2\03B3' WHEN 5 THEN repeat(md5(i::text),240)
  ELSE repeat(chr(65+i%26),1+i%40) END FROM generate_series(1,1809) i;
CREATE FUNCTION score(s text) RETURNS bigint LANGUAGE sql IMMUTABLE
RETURN CASE WHEN s IS NULL THEN 17 WHEN octet_length(s)=0 THEN 29
            ELSE octet_length(s)+get_byte(textsend(s),octet_length(s)/2) END;
CREATE FUNCTION step(s text, b vexec.batch_view) RETURNS text LANGUAGE plpython3u IMMUTABLE
TRANSFORM FOR TYPE vexec.batch_view AS $$
col, = b['inputs']
total = int(s)
if b['count'] > 1:
    GD['ordinary_' + col['layout']] = True
for i in range(b['count']):
    v = col['text_at'](i)
    assert v is None or (isinstance(v, memoryview) and v.readonly and v.format == 'B')
    total += 17 if v is None else 29 if not v else len(v) + v[len(v)//2]
return str(total)
$$;
CREATE FUNCTION step(text,text) RETURNS text AS '$libdir/vexec_python','vexec_python_transition'
LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;
CREATE AGGREGATE ordinary_text(text) (SFUNC=step, STYPE=text, INITCOND='0');
CREATE FUNCTION grouped(b vexec.raw_batch_view) RETURNS void LANGUAGE plpython3u IMMUTABLE
TRANSFORM FOR TYPE vexec.raw_batch_view AS $$
col, = b['inputs']
import struct
states, ids = b['states'], b['group_ids']
buffers = col['text_buffers']()
assert (buffers is None) == (col['layout'] == 'datum')
if buffers:
    assert all(v.readonly for v in buffers)
    slots = col['resolve_slots']()
if b['count'] > 1:
    GD[col['encoding']] = GD[col['layout']] = True
for i in range(b['count']):
    g = 0 if ids is None else ids[i]
    v = col['text_at'](i)
    if buffers and v is not None:
        r = b['rows'][i] if b['rows'] is not None else b['first'] + i
        j = r if slots is None else slots[i]
        metadata = buffers[0]
        if col['layout'] == 'offsets':
            physical = buffers[1][metadata[j]:metadata[j+1]]
        else:
            n, = struct.unpack_from('=i', metadata, 16*j)
            if n <= 12:
                physical = metadata[16*j+4:16*j+4+n]
            else:
                buf, off = struct.unpack_from('=ii', metadata, 16*j+8)
                physical = buffers[1+buf][off:off+n]
        assert v == physical
    states['values'][g] += 17 if v is None else 29 if not v else len(v) + v[len(v)//2]
$$;
CREATE FUNCTION grouped(bigint,text) RETURNS bigint AS '$libdir/vexec_python','vexec_python_grouped_transition'
LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;
CREATE AGGREGATE grouped_text(text) (SFUNC=grouped, STYPE=bigint, INITCOND='0');
CREATE FUNCTION seen(kind text) RETURNS bool LANGUAGE plpython3u VOLATILE
AS $$ return GD.pop(kind, False) $$;
-- Force an inline compressed Datum as well as the external ones in samples.
CREATE TABLE compressed(s text);
INSERT INTO compressed VALUES (repeat('xyz',4096));
DO $$
DECLARE fmt text; layout text;
BEGIN
  IF EXISTS (SELECT FROM samples WHERE i > 42 AND step('0',s)::bigint IS DISTINCT FROM score(s)) OR
     EXISTS (SELECT FROM compressed WHERE pg_column_compression(s) IS NULL OR grouped(0,s) IS DISTINCT FROM score(s))
     THEN RAISE EXCEPTION 'wrong ordinary text transition'; END IF;
  CREATE TEMP TABLE reference AS SELECT k,sum(score(s)) AS n FROM samples WHERE i%4<>1 GROUP BY k;
  PERFORM set_config('vexec.mode','force',true);
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH layout IN ARRAY ARRAY['datum','view','offsets'] LOOP
      PERFORM set_config('vexec.batch_varlena_layout',layout,true);
      CREATE TEMP TABLE ordinary AS SELECT k,ordinary_text(s)::bigint a FROM samples WHERE i%4<>1 GROUP BY k;
      CREATE TEMP TABLE actual AS SELECT k,grouped_text(s) g FROM samples WHERE i%4<>1 GROUP BY k;
      IF NOT seen('ordinary_'||layout) OR NOT seen(layout) OR EXISTS (SELECT FROM reference
        FULL JOIN ordinary USING(k) FULL JOIN actual USING(k) WHERE a IS DISTINCT FROM n OR g IS DISTINCT FROM n)
        THEN RAISE EXCEPTION 'wrong text view for %/%',fmt,layout; END IF;
      DROP TABLE ordinary, actual;
    END LOOP;
  END LOOP;
  IF (SELECT grouped_text('constant') FROM samples) IS DISTINCT FROM (SELECT count(*)*score('constant') FROM samples)
      OR NOT seen('constant') THEN RAISE EXCEPTION 'wrong constant view'; END IF;
  IF current_setting('vexec_test.source_dictionaries',true) IS NOT NULL THEN
    CREATE EXTENSION IF NOT EXISTS vexec_test;
    CREATE TEMP TABLE dict(i int, k int, s text) USING vexec_test_am;
    INSERT INTO dict SELECT i,k,s FROM samples WHERE i%9<>5;
    PERFORM set_config('vexec_test.source_dictionaries','on',true);
    PERFORM set_config('vexec.batch_dictionary','on',true);
    FOREACH layout IN ARRAY ARRAY['off','on'] LOOP
      PERFORM set_config('vexec_test.source_text_offsets',layout,true);
      CREATE TEMP TABLE actual AS SELECT k,grouped_text(s) g FROM dict WHERE i%4<>1 GROUP BY k;
      IF NOT seen('dictionary') OR EXISTS (SELECT FROM actual FULL JOIN
        (SELECT k,sum(score(s)) n FROM samples WHERE i%9<>5 AND i%4<>1 GROUP BY k) r USING(k)
        WHERE g IS DISTINCT FROM n) THEN RAISE EXCEPTION 'wrong dictionary view'; END IF;
      DROP TABLE actual;
    END LOOP;
  END IF;
END $$;
DROP SCHEMA pytext CASCADE;
