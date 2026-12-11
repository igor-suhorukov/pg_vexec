-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec_python CASCADE;
CREATE SCHEMA pyroles;
SET search_path=pyroles,public;
SET vexec.mode=off;
SET max_parallel_workers_per_gather=0;
SET vexec.batch_rows=1024;
CREATE TABLE samples AS SELECT i,i%13 k,CASE WHEN i%13<>0 AND i%5<>0 THEN i%37 END x
  FROM generate_series(1,3301) i;
CREATE FUNCTION step(s bigint, x bigint) RETURNS bigint LANGUAGE SQL IMMUTABLE STRICT RETURN s+x;
CREATE FUNCTION finish(b vexec.batch_view) RETURNS void LANGUAGE plpython3u IMMUTABLE
TRANSFORM FOR TYPE vexec.batch_view AS $$
s, out = b['states'], b['output']
assert s['values'].readonly and s['nulls'].readonly and not out['values'].readonly
rows = b['rows'] if b['rows'] is not None else range(b['count'])
for r in rows:
    out['values'][r*out['stride']] = -1 if s['nulls'][r] else 2*s['values'][r]
    out['validity'][r//64] |= 1 << (r%64)
$$;
CREATE FUNCTION finish(bigint) RETURNS bigint AS '$libdir/vexec_python','vexec_python_final'
LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;
CREATE AGGREGATE doubled(bigint) (SFUNC=step,STYPE=bigint,FINALFUNC=finish);
CREATE FUNCTION keep(s text, x text) RETURNS text LANGUAGE SQL IMMUTABLE STRICT RETURN s;
CREATE FUNCTION size_of_state(b vexec.batch_view) RETURNS void LANGUAGE plpython3u IMMUTABLE
TRANSFORM FOR TYPE vexec.batch_view AS $$
s, out = b['states'], b['output']
rows = b['rows'] if b['rows'] is not None else range(b['count'])
for r in rows:
    assert not s['nulls'][r] and s['values'][r].readonly
    out['values'][r*out['stride']] = len(s['values'][r])
    out['validity'][r//64] |= 1 << (r%64)
$$;
CREATE FUNCTION size_of_state(text) RETURNS int AS '$libdir/vexec_python','vexec_python_final'
LANGUAGE C STRICT IMMUTABLE SUPPORT vexec.vector_function;
CREATE FUNCTION size_of_state(bytea) RETURNS int AS '$libdir/vexec_python','vexec_python_final'
LANGUAGE C STRICT IMMUTABLE SUPPORT vexec.vector_function;
CREATE AGGREGATE first_size(text) (SFUNC=keep,STYPE=text,FINALFUNC=size_of_state);
CREATE FUNCTION grouped(b vexec.batch_view) RETURNS void LANGUAGE plpython3u IMMUTABLE
TRANSFORM FOR TYPE vexec.batch_view AS $$
a, = b['inputs']
values, nulls = b['states']['values'], b['states']['nulls']
ids = b['group_ids']
if ids is not None:
    GD['grouped_multiple'] = True
rows = b['rows'] if b['rows'] is not None else range(b['first'],b['first']+b['count'])
for i,r in enumerate(rows):
    g = ids[i] if ids is not None else 0
    j = r if a['slots'] is None else a['slots'][i]
    if j >= 0 and (a['validity'] is None or a['validity'][j//64] >> (j%64) & 1):
        values[g] = (0 if nulls[g] else values[g]) - a['values'][j*a['stride']]
        nulls[g] = False
$$;
CREATE FUNCTION grouped(int,int) RETURNS int AS '$libdir/vexec_python','vexec_python_grouped_transition'
LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;
CREATE AGGREGATE negative_sum(int) (SFUNC=grouped,STYPE=int);
CREATE FUNCTION saw_groups() RETURNS bool LANGUAGE plpython3u AS $$
return GD.get('grouped_multiple',False)
$$;
CREATE FUNCTION frame_sum(b vexec.batch_view) RETURNS void LANGUAGE plpython3u IMMUTABLE
TRANSFORM FOR TYPE vexec.batch_view AS $$
a, = b['inputs']
s, out = b['state'], b['output']
stream = b['mode'] == 'stream'
assert a['values'].readonly and not out['values'].readonly
def emit(r, total):
    out['values'][r*out['stride']] = total
    out['validity'][r//64] |= 1 << (r%64)
rows = b['rows'] if b['rows'] is not None else range(b['first'], b['first']+b['count'])
total = s.get('total', 0)
if stream:
    from collections import deque
    if b['position'] == 0:
        assert not s
    assert b['position'] == s.get('seen', 0)
    s['seen'] = b['position'] + b['count']
    history = s.setdefault('history', deque())
for i, r in enumerate(rows):
    j = r if a['slots'] is None else a['slots'][i]
    v = a['values'][j*a['stride']] if j>=0 and (a['validity'] is None or a['validity'][j//64]>>(j%64)&1) else 0
    total += v
    if stream:
        if b['preceding'] >= 0:
            history.append(v)
            if len(history)>b['preceding']+1:
                total -= history.popleft()
        emit(r,total-v if b['exclude_current'] else total)
if not stream:
    emit(0,total)
s['total'] = total
$$;
CREATE FUNCTION frame_sum(int) RETURNS bigint AS '$libdir/vexec_python','vexec_python_window'
LANGUAGE C WINDOW IMMUTABLE SUPPORT vexec.vector_function;
CREATE FUNCTION frame_lengths(b vexec.batch_view) RETURNS void LANGUAGE plpython3u IMMUTABLE
TRANSFORM FOR TYPE vexec.batch_view AS $$
out = b['output']
if b['mode'] == 'frames':
    f = b['frames']
    assert f.readonly
    if b['frame_count'] > 1:
        GD['multiple_frames'] = True
    for i in range(b['frame_count']):
        j = 8*i
        assert 0 <= f[j] < b['nrows']
        out['values'][i*out['stride']] = sum(f[j+3+2*k]-f[j+2+2*k] for k in range(f[j+1]))
        out['validity'][i//64] |= 1 << (i%64)
else:
    s = b['state']
    s['n'] = s.get('n',0)+b['count']
    out['values'][0] = s['n']
    out['validity'][0] = 1
$$;
CREATE FUNCTION frame_lengths(int) RETURNS bigint AS '$libdir/vexec_python','vexec_python_window_frames'
LANGUAGE C WINDOW IMMUTABLE SUPPORT vexec.vector_function;
CREATE FUNCTION saw_frames() RETURNS bool LANGUAGE plpython3u AS $$
return GD.get('multiple_frames',False)
$$;
CREATE FUNCTION series(n int, b vexec.batch_view) RETURNS int LANGUAGE plpython3u IMMUTABLE
TRANSFORM FOR TYPE vexec.batch_view AS $$
s = b['state']
if n < 0:
    import weakref
    class Probe:
        pass
    if 'last_probe' in GD:
        assert GD['last_probe']() is None
    s['probe'] = Probe()
    GD['last_probe'] = weakref.ref(s['probe'])
    if n == -1:
        return b['nrows']+1
    if n == -2:
        return None
    return 0
start = s.get('written', 0)
assert start == b['position']
x, y = b['outputs']
assert not x['values'].readonly and not y['validity'].readonly
count = min(b['nrows'], n-start)
for i in range(count):
    v = start+i+1
    x['values'][i*x['stride']] = v
    x['validity'][i//64] |= 1 << (i%64)
    if v%3:
        y['values'][i*y['stride']] = v*v
        y['validity'][i//64] |= 1 << (i%64)
s['written'] = start+count
return count
$$;
CREATE FUNCTION series(int) RETURNS TABLE(x int,y bigint) AS '$libdir/vexec_python','vexec_python_table'
LANGUAGE C STRICT IMMUTABLE SUPPORT vexec.vector_function;
CREATE TYPE empty_row AS ();
CREATE FUNCTION empty_rows(b vexec.batch_view) RETURNS int LANGUAGE plpython3u IMMUTABLE
TRANSFORM FOR TYPE vexec.batch_view AS $$
assert b['output'] is None and b['outputs'] == ()
return 0 if b['position'] else 3
$$;
CREATE FUNCTION empty_rows() RETURNS SETOF empty_row AS '$libdir/vexec_python','vexec_python_table'
LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;
DO $$
DECLARE fmt text; mode text; p jsonb; w text; q text; got bigint;
BEGIN
 FOREACH mode IN ARRAY ARRAY['off','force'] LOOP
  PERFORM set_config('vexec.mode',mode,true);
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
   PERFORM set_config('vexec.batch_format',fmt,true);
   EXECUTE 'CREATE TEMP TABLE grouped_result AS SELECT k,negative_sum(x) v FROM samples GROUP BY k';
   IF EXISTS (SELECT FROM grouped_result JOIN (SELECT k,-sum(x) ref FROM samples GROUP BY k) s USING(k)
              WHERE v IS DISTINCT FROM ref) OR (mode='force' AND NOT saw_groups())
     THEN RAISE EXCEPTION 'incorrect grouped Python transition for % %',mode,fmt; END IF;
   DROP TABLE grouped_result;
   q := 'SELECT k,doubled(x) v FROM samples GROUP BY k';
   EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
   IF mode='force' AND coalesce((p->0->'Plan'->>'Vector FINALFUNC Calls')::int,0)=0
     THEN RAISE EXCEPTION 'missing direct finalizer %',p; END IF;
   IF EXISTS (SELECT FROM samples GROUP BY k HAVING doubled(x) IS DISTINCT FROM coalesce(2*sum(x),-1))
     THEN RAISE EXCEPTION 'incorrect aggregate result for % %',mode,fmt; END IF;
   IF size_of_state(decode('00ff01','hex')) <> 3 OR EXISTS (
    SELECT FROM samples GROUP BY k HAVING first_size(CASE WHEN x IS NOT NULL THEN repeat('x',8192+k) END)
      IS DISTINCT FROM (CASE WHEN count(x)>0 THEN 8192+k END))
     THEN RAISE EXCEPTION 'incorrect variable-length states for % %',mode,fmt; END IF;
   FOREACH w IN ARRAY ARRAY[
      'PARTITION BY k ORDER BY i ROWS BETWEEN 2 PRECEDING AND CURRENT ROW EXCLUDE CURRENT ROW',
      'ORDER BY i GROUPS BETWEEN 1 PRECEDING AND 1 FOLLOWING EXCLUDE CURRENT ROW'] LOOP
    q := ' FROM samples WHERE i%3<>0 WINDOW w AS ('||w||')';
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT frame_sum(x) OVER w'||q INTO p;
    IF mode='force' AND w LIKE '%ROWS%' AND coalesce((p->0->'Plan'->>'Window Kernel Calls')::int,0)=0
      THEN RAISE EXCEPTION 'missing direct window %',p; END IF;
    EXECUTE 'CREATE TEMP TABLE actual AS SELECT i,frame_sum(x) OVER w v'||q;
    EXECUTE 'SELECT count(*) FROM actual JOIN (SELECT i,coalesce(sum(x) OVER w,0) ref'||q||') r USING(i) WHERE v IS DISTINCT FROM ref' INTO got;
    IF got<>0 THEN RAISE EXCEPTION 'incorrect window for % % %',mode,fmt,w; END IF;
    DROP TABLE actual;
   END LOOP;
   IF mode='force' THEN
    q := 'SELECT i,frame_sum(i) OVER (ROWS BETWEEN CURRENT ROW AND CURRENT ROW) v FROM samples WHERE i%3<>0';
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
    IF coalesce((p->0->'Plan'->>'Borrowed Input Batches')::int,0)=0
      THEN RAISE EXCEPTION 'missing borrowed window input %',p; END IF;
    EXECUTE 'SELECT count(*) FROM ('||q||') s WHERE i IS DISTINCT FROM v' INTO got;
    IF got<>0 THEN RAISE EXCEPTION 'incorrect directly borrowed inputs'; END IF;
   END IF;
   q := ' FROM samples WINDOW w AS (PARTITION BY k ORDER BY i GROUPS BETWEEN 2 PRECEDING AND 1 FOLLOWING EXCLUDE CURRENT ROW)';
   EXECUTE 'CREATE TEMP TABLE actual AS SELECT i,frame_lengths(x) OVER w v'||q;
   EXECUTE 'SELECT count(*) FROM actual JOIN (SELECT i,count(*) OVER w ref'||q||') r USING(i) WHERE v IS DISTINCT FROM ref' INTO got;
   IF got<>0 OR (mode='force' AND NOT saw_frames()) THEN RAISE EXCEPTION 'incorrect frame batch'; END IF;
   DROP TABLE actual;
   -- One PostgreSQL frame spans multiple worker calls.
   EXECUTE 'SELECT frame_sum(x) OVER (ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING) FROM samples LIMIT 1' INTO got;
   IF got IS DISTINCT FROM (SELECT sum(x) FROM samples) THEN RAISE EXCEPTION 'incomplete frame'; END IF;
   IF (SELECT count(*) FROM empty_rows())<>3 THEN RAISE EXCEPTION 'incorrect empty tuples'; END IF;
   q := ' FROM (VALUES (0),(2053),(NULL),(4),(1)) l(n) LEFT JOIN LATERAL series(n) r ON true';
   EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT n,x,y'||q INTO p;
   IF mode='force' AND p::text NOT LIKE '%VecTableFunction%' THEN RAISE EXCEPTION 'missing direct table %',p; END IF;
   EXECUTE 'CREATE TEMP TABLE actual AS SELECT n,x,y'||q;
   IF EXISTS ((TABLE actual EXCEPT ALL SELECT n,i,CASE WHEN i%3<>0 THEN i::bigint*i END
               FROM (VALUES (0),(2053),(NULL),(4),(1)) l(n) LEFT JOIN LATERAL generate_series(1,n) i ON true)
              UNION ALL (SELECT n,i,CASE WHEN i%3<>0 THEN i::bigint*i END
               FROM (VALUES (0),(2053),(NULL),(4),(1)) l(n) LEFT JOIN LATERAL generate_series(1,n) i ON true EXCEPT ALL TABLE actual))
     THEN RAISE EXCEPTION 'incorrect table for % %',mode,fmt; END IF;
   DROP TABLE actual;
  END LOOP;
 END LOOP;
END $$;
-- Both table execution paths release per-invocation Python objects on errors.
DO $$
DECLARE mode text;
BEGIN
 FOREACH mode IN ARRAY ARRAY['off','force'] LOOP
  PERFORM set_config('vexec.mode',mode,true);
  BEGIN
   PERFORM * FROM series(-1);
   RAISE EXCEPTION 'accepted excess rows';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
   PERFORM * FROM series(-2);
   RAISE EXCEPTION 'accepted NULL count';
  EXCEPTION WHEN null_value_not_allowed THEN NULL; END;
  PERFORM * FROM series(-3);
 END LOOP;
END $$;
DROP SCHEMA pyroles CASCADE;
