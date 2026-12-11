-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec_python VERSION '1.0' CASCADE;
ALTER EXTENSION vexec_python UPDATE;
CREATE SCHEMA pyview;
SET search_path = pyview, public;
CREATE FUNCTION plus_one(b vexec.batch_view) RETURNS void
LANGUAGE plpython3u IMMUTABLE TRANSFORM FOR TYPE vexec.batch_view AS $$
a, = b['inputs']
out = b['output']
assert a['values'].readonly and not out['values'].readonly
rows = b['rows'] if b['rows'] is not None else range(b['first'], b['first'] + b['count'])
for i, row in enumerate(rows):
    j = row if a['slots'] is None else a['slots'][i]
    if j >= 0 and (a['validity'] is None or a['validity'][j//64] >> (j%64) & 1):
        out['values'][row*out['stride']] = a['values'][j*a['stride']] + 1
        out['validity'][row//64] |= 1 << (row%64)
$$;
CREATE FUNCTION plus_one(int) RETURNS bigint AS '$libdir/vexec_python', 'vexec_python_scalar'
LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;
CREATE FUNCTION tally(s text, b vexec.batch_view) RETURNS text
LANGUAGE plpython3u IMMUTABLE TRANSFORM FOR TYPE vexec.batch_view AS $$
assert b['output'] is None
a, = b['inputs']
rows = b['rows'] if b['rows'] is not None else range(b['first'], b['first'] + b['count'])
total = int(s)
for i, row in enumerate(rows):
    j = row if a['slots'] is None else a['slots'][i]
    if j >= 0 and (a['validity'] is None or a['validity'][j//64] >> (j%64) & 1):
        total += a['values'][j*a['stride']]
return str(total)
$$;
CREATE FUNCTION tally(text,int) RETURNS text AS '$libdir/vexec_python','vexec_python_transition'
LANGUAGE C IMMUTABLE STRICT SUPPORT vexec.vector_function;
CREATE AGGREGATE total(int) (STYPE=text, SFUNC=tally, INITCOND='0');
SET max_parallel_workers_per_gather = 0;
SET vexec.mode = off;
CREATE TABLE samples AS SELECT i,nullif(i%31,3) x FROM generate_series(1,3301) i;
DO $$
DECLARE fmt text; p jsonb;
BEGIN
  IF plus_one(NULL::int) IS NOT NULL OR plus_one(37) <> 38 OR
     EXISTS (SELECT FROM samples GROUP BY i%11 HAVING total(x)::bigint<>sum(x))
    THEN RAISE EXCEPTION 'wrong ordinary SQL result'; END IF;
  PERFORM set_config('vexec.mode','force',true);
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT plus_one(x) FROM samples WHERE i%3=0' INTO p;
    IF coalesce((p->0->'Plan'->>'Vector UDF Rows')::int,0) <> 1100 OR EXISTS
      (SELECT FROM samples WHERE i%3=0 AND plus_one(x) IS DISTINCT FROM x+1)
      THEN RAISE EXCEPTION 'incorrect scalar % %',fmt,p; END IF;
    EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT i%11,total(x) FROM samples GROUP BY i%11' INTO p;
    IF coalesce((p->0->'Plan'->>'Vector SFUNC Calls')::int,0)=0 OR EXISTS
      (SELECT FROM samples GROUP BY i%11 HAVING total(x)::bigint<>sum(x))
      THEN RAISE EXCEPTION 'incorrect transition % %',fmt,p; END IF;
  END LOOP;
END $$;
DO $$ BEGIN
  PERFORM '1'::vexec.batch_view;
  RAISE EXCEPTION 'constructed a view from SQL';
EXCEPTION WHEN feature_not_supported THEN NULL; END $$;
-- An inner SPI call can fail and unwind without invalidating the outer view.
CREATE FUNCTION inside(b vexec.batch_view) RETURNS void
LANGUAGE plpython3u STABLE TRANSFORM FOR TYPE vexec.batch_view AS $$
if 'inner' not in SD:
    SD['inner'] = plpy.prepare('SELECT pyview.plus_one($1) AS x', ['integer'])
if 'fail' not in SD:
    SD['fail'] = plpy.prepare("SELECT pyview.inside_fail($1)", ['integer'])
try:
    plpy.execute(SD['fail'], [1])
except plpy.SPIError:
    pass
else:
    plpy.error('expected inner worker failure')
result = plpy.execute(SD['inner'], [40])[0]['x']
a, = b['inputs']
rows = b['rows'] if b['rows'] is not None else range(b['first'], b['first'] + b['count'])
out = b['output']
for i, row in enumerate(rows):
    j = row if a['slots'] is None else a['slots'][i]
    out['values'][row*out['stride']] = a['values'][j*a['stride']] + result
    out['validity'][row//64] |= 1 << (row%64)
$$;
CREATE FUNCTION inside_fail(b vexec.batch_view) RETURNS void
LANGUAGE plpython3u STABLE TRANSFORM FOR TYPE vexec.batch_view AS $$
plpy.error('inner failure')
$$;
CREATE FUNCTION inside_fail(int) RETURNS int AS '$libdir/vexec_python','vexec_python_scalar'
LANGUAGE C STABLE SUPPORT vexec.vector_function;
CREATE FUNCTION inside(int) RETURNS int AS '$libdir/vexec_python','vexec_python_scalar'
LANGUAGE C STABLE STRICT SUPPORT vexec.vector_function;
DO $$ BEGIN
  PERFORM set_config('vexec.mode','off',true);
  IF inside(1) IS DISTINCT FROM 42 THEN RAISE EXCEPTION 'invalid nested call'; END IF;
END $$;
-- Raw workers use physical maps directly. Compare lazy slot resolution on
-- one input only, leaving the constant unmaterialized.
CREATE FUNCTION raw_sum(b vexec.raw_batch_view) RETURNS void LANGUAGE plpython3u IMMUTABLE
TRANSFORM FOR TYPE vexec.raw_batch_view AS $$
a, k = b['inputs']
out = b['output']
def read(col, row):
    p = col['row_index'][row] if col['row_index'] is not None else row
    if col['encoding'] == 'constant':
        p = 0
    valid = col['row_validity']
    if valid is not None and not (valid[p//64] >> (p%64) & 1):
        return -1, None
    j = p if col['codes'] is None else col['codes'][p]
    return j, col['values'][j*col['stride']]
assert 'slots' not in a and 'slots' not in k
slots = a['resolve_slots']()
if b['count'] > 1:
    GD['saw_' + k['encoding']] = True
    GD['saw_' + a['encoding']] = True
    assert k['encoding'] == 'constant' and len(k['values']) == 1
    if a['codes'] is not None:
        assert a['codes'].readonly and slots.readonly
rows = b['rows'] if b['rows'] is not None else range(b['first'], b['first'] + b['count'])
for i,row in enumerate(rows):
    j,x = read(a,row)
    if slots is not None:
        assert slots[i] == j
    _,y = read(k,row)
    if x is not None and y is not None:
        out['values'][row*out['stride']] = x+y
        out['validity'][row//64] |= 1 << (row%64)
$$;
CREATE FUNCTION raw_sum(int,int) RETURNS int AS '$libdir/vexec_python','vexec_python_scalar'
LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;
CREATE FUNCTION saw_encoding(kind text) RETURNS bool LANGUAGE plpython3u VOLATILE
AS $$ return GD.pop('saw_' + kind, False) $$;
DO $$
DECLARE fmt text;
BEGIN
  PERFORM set_config('vexec.mode','off',true);
  IF raw_sum(5,37) IS DISTINCT FROM 42 OR raw_sum(NULL,37) IS NOT NULL THEN
    RAISE EXCEPTION 'incorrect singleton raw view'; END IF;
  PERFORM set_config('vexec.mode','force',true);
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    CREATE TEMP TABLE raw_results AS SELECT i,raw_sum(x,37) AS total FROM samples WHERE i%3=0;
    IF NOT saw_encoding('constant') OR EXISTS (SELECT FROM raw_results r JOIN samples USING (i)
      WHERE total IS DISTINCT FROM x+37) THEN RAISE EXCEPTION 'incorrect constant view %',fmt; END IF;
    DROP TABLE raw_results;
  END LOOP;
  IF current_setting('vexec_test.source_dictionaries',true) IS NOT NULL THEN
    CREATE EXTENSION IF NOT EXISTS vexec_test;
    CREATE TEMP TABLE raw_strings (i int, s text) USING vexec_test_am;
    INSERT INTO raw_strings SELECT i,repeat('a',x) FROM samples;
    PERFORM set_config('vexec_test.source_dictionaries','on',true);
    PERFORM set_config('vexec.batch_dictionary','on',true);
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      PERFORM set_config('vexec.batch_format',fmt,true);
      CREATE TEMP TABLE raw_results AS SELECT i,raw_sum(length(s),37) AS total FROM raw_strings WHERE i%3=0;
      IF NOT saw_encoding('dictionary') OR EXISTS (SELECT FROM raw_results JOIN samples USING (i)
        WHERE total IS DISTINCT FROM x+37) THEN RAISE EXCEPTION 'incorrect dictionary view %',fmt; END IF;
      DROP TABLE raw_results;
    END LOOP;
  END IF;
END $$;
CREATE ROLE vexec_py_reader;
GRANT USAGE ON SCHEMA pyview TO vexec_py_reader;
REVOKE EXECUTE ON FUNCTION plus_one(vexec.batch_view) FROM PUBLIC;
SET ROLE vexec_py_reader;
DO $$ BEGIN
  PERFORM plus_one(1);
  RAISE EXCEPTION 'called worker without EXECUTE';
EXCEPTION WHEN insufficient_privilege THEN NULL; END $$;
RESET ROLE;
DROP SCHEMA pyview CASCADE;
DROP ROLE vexec_py_reader;
