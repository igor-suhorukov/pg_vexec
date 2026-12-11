-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec_python CASCADE;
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
