-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS vexec_test;
CREATE SCHEMA partial_udf;
SET search_path=partial_udf,public;
CREATE FUNCTION step(internal,int) RETURNS internal AS '$libdir/vexec_test','vexec_test_agg_child_trans'
LANGUAGE C IMMUTABLE PARALLEL SAFE SUPPORT vexec.vector_function;
CREATE FUNCTION finish(internal) RETURNS bigint AS '$libdir/vexec_test','vexec_test_agg_child_final'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE SUPPORT vexec.vector_function;
CREATE FUNCTION merge(internal,internal) RETURNS internal AS '$libdir/vexec_test','vexec_test_combine'
LANGUAGE C IMMUTABLE PARALLEL SAFE SUPPORT vexec.vector_function;
CREATE FUNCTION encode(internal) RETURNS bytea AS '$libdir/vexec_test','vexec_test_serialize'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE SUPPORT vexec.vector_function;
CREATE FUNCTION decode(bytea,internal) RETURNS internal AS '$libdir/vexec_test','vexec_test_deserialize'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE SUPPORT vexec.vector_function;
CREATE FUNCTION row_merge(internal,internal) RETURNS internal AS '$libdir/vexec_test','vexec_test_combine'
LANGUAGE C IMMUTABLE PARALLEL SAFE;
CREATE FUNCTION row_encode(internal) RETURNS bytea AS '$libdir/vexec_test','vexec_test_serialize'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION row_decode(bytea,internal) RETURNS internal AS '$libdir/vexec_test','vexec_test_deserialize'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION merge_i8(bigint,bigint) RETURNS bigint AS '$libdir/vexec_test','vexec_test_combine_int8'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE SUPPORT vexec.vector_function;
CREATE AGGREGATE all_direct(int) (SFUNC=step,STYPE=internal,FINALFUNC=finish,
 COMBINEFUNC=merge,SERIALFUNC=encode,DESERIALFUNC=decode,PARALLEL=SAFE);
CREATE AGGREGATE merge_only(int) (SFUNC=step,STYPE=internal,FINALFUNC=finish,
 COMBINEFUNC=merge,SERIALFUNC=row_encode,DESERIALFUNC=row_decode,PARALLEL=SAFE);
CREATE AGGREGATE decode_only(int) (SFUNC=step,STYPE=internal,FINALFUNC=finish,
 COMBINEFUNC=row_merge,SERIALFUNC=row_encode,DESERIALFUNC=decode,PARALLEL=SAFE);
CREATE AGGREGATE encode_only(int) (SFUNC=step,STYPE=internal,FINALFUNC=finish,
 COMBINEFUNC=row_merge,SERIALFUNC=encode,DESERIALFUNC=row_decode,PARALLEL=SAFE);
CREATE AGGREGATE ordinary_state(bigint) (SFUNC=int8pl,STYPE=bigint,COMBINEFUNC=merge_i8,PARALLEL=SAFE);
CREATE AGGREGATE counted_state(bigint) (SFUNC=int8pl,STYPE=bigint,INITCOND='0',
 COMBINEFUNC=merge_i8,PARALLEL=SAFE);
CREATE FUNCTION fail_encode(internal) RETURNS bytea AS '$libdir/vexec_test','vexec_test_wire_error'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION fail_decode(bytea,internal) RETURNS internal AS '$libdir/vexec_test','vexec_test_wire_error'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE AGGREGATE custom_encoder(bigint) (SFUNC=int8_avg_accum,STYPE=internal,FINALFUNC=numeric_poly_sum,
 COMBINEFUNC=int8_avg_combine,SERIALFUNC=fail_encode,DESERIALFUNC=int8_avg_deserialize,PARALLEL=SAFE);
CREATE AGGREGATE custom_decoder(bigint) (SFUNC=int8_avg_accum,STYPE=internal,FINALFUNC=numeric_poly_sum,
 COMBINEFUNC=int8_avg_combine,SERIALFUNC=int8_avg_serialize,DESERIALFUNC=fail_decode,PARALLEL=SAFE);
SET vexec.mode=off;
CREATE TABLE samples WITH (parallel_workers=2) AS
 SELECT i, ((i::bigint * 7919)%20000)::int AS h, i%23 AS k, CASE WHEN i%23<>0 THEN i%991 END AS x FROM generate_series(1,75000) i;
ANALYZE samples;
CREATE TEMP TABLE reference AS SELECT k,sum(x) AS n FROM samples GROUP BY k;
SET vexec.mode=force;
SET max_parallel_workers_per_gather=2;
-- Run the planned partial and final stages in the leader for stable counters.
SET max_parallel_workers=0;
SET min_parallel_table_scan_size=0;
SET parallel_setup_cost=0;
SET parallel_tuple_cost=0;
SET vexec.enable_repartition=off;
SET vexec.batch_rows=1024;
DO $$
DECLARE fmt text; layout text; name text; q text; p jsonb; m int; s int; d int; got bigint;
BEGIN
 FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
  PERFORM set_config('vexec.batch_format',fmt,true);
  FOREACH layout IN ARRAY ARRAY['datum','view','offsets'] LOOP
   PERFORM set_config('vexec.batch_varlena_layout',layout,true);
   FOREACH name IN ARRAY ARRAY['all_direct','merge_only','decode_only','encode_only','ordinary_state'] LOOP
    q := format('SELECT %I(x) FROM samples',name);
    EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) ' || q INTO p;
    m := coalesce((p->0->'Plan'->>'Vector COMBINEFUNC Calls')::int,0);
    d := coalesce((p->0->'Plan'->>'Vector DESERIALFUNC Calls')::int,0);
    SELECT coalesce(max(n::text::int),0) INTO s
      FROM jsonb_path_query(p,'strict $.**."Vector SERIALFUNC Calls"') n;
    IF (name<>'ordinary_state' AND ((m>0) <> (name IN ('all_direct','merge_only')))) OR
       (s>0) <> (name IN ('all_direct','encode_only')) OR
       (d>0) <> (name IN ('all_direct','decode_only')) THEN
      RAISE EXCEPTION 'unexpected partial functions for % (%/%), merge=%, encode=%, decode=%, %',name,fmt,layout,m,s,d,p;
    END IF;
    EXECUTE q INTO got;
    IF got IS DISTINCT FROM (SELECT sum(n) FROM reference) THEN
      RAISE EXCEPTION 'wrong partial result % (%/%)',name,fmt,layout;
    END IF;
    EXECUTE format('CREATE TEMP TABLE answers AS SELECT k,%I(x) AS n FROM samples GROUP BY k',name);
    IF EXISTS ((TABLE answers EXCEPT ALL TABLE reference) UNION ALL (TABLE reference EXCEPT ALL TABLE answers))
      THEN RAISE EXCEPTION 'wrong grouped result % (%/%)',name,fmt,layout; END IF;
    DROP TABLE answers;
   END LOOP;
  END LOOP;
 END LOOP;
 -- One partial node can contain both direct and ordinary serializers.
 EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT all_direct(x),decode_only(x) FROM samples' INTO p;
 IF NOT EXISTS (SELECT FROM jsonb_path_query(p,'strict $.**."Vector SERIALFUNC Calls"') n
                WHERE n::text::int>0) THEN RAISE EXCEPTION 'missing mixed serializer: %',p; END IF;
 IF EXISTS (SELECT FROM (SELECT all_direct(x) a,decode_only(x) b,sum(x) ref FROM samples) r
            WHERE a IS DISTINCT FROM ref OR b IS DISTINCT FROM ref)
   THEN RAISE EXCEPTION 'incorrect mixed serializers'; END IF;
 EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT counted_state(x) FROM samples' INTO p;
 IF coalesce((p->0->'Plan'->>'Vector COMBINEFUNC Calls')::int,0)=0 THEN
   RAISE EXCEPTION 'SQL-state combine not called: %',p; END IF;
 FOREACH m IN ARRAY ARRAY[37,41] LOOP
   q := format('SELECT all_direct(CASE WHEN i=1 THEN %s END) FROM samples',m);
   EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
   IF (p->0->'Plan'->>'Vector COMBINEFUNC Calls')::int IS DISTINCT FROM 0 OR
      (p->0->'Plan'->>'Vector DESERIALFUNC Calls')::int IS DISTINCT FROM (m=41)::int THEN
     RAISE EXCEPTION 'expected scalar replay for %: %',m,p; END IF;
   EXECUTE q INTO got;
   IF got IS DISTINCT FROM m::bigint THEN RAISE EXCEPTION 'incorrect scalar replay'; END IF;
 END LOOP;
 -- Specialized sum(bigint) state must honor each declared wire function.
 FOREACH name IN ARRAY ARRAY['custom_encoder','custom_decoder'] LOOP
   BEGIN
     EXECUTE format('SELECT %I(x) FROM samples',name);
     RAISE EXCEPTION 'skipped wire function for %',name;
   EXCEPTION WHEN SQLSTATE '22000' THEN
     IF SQLERRM <> 'test wire function called' THEN RAISE; END IF;
   END;
 END LOOP;
END $$;
-- Exchange interleaved partial groups between actual parallel participants.
RESET max_parallel_workers;
SET vexec.enable_repartition=on;
SET vexec.cpu_tuple_factor=0.1;
SET vexec.partial_agg_limit=100;
DO $$
DECLARE p jsonb; fmt text; q text := 'SELECT h,all_direct(x) AS n FROM samples GROUP BY h';
BEGIN
 FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
  PERFORM set_config('vexec.batch_format',fmt,true);
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%VecRepartition%' THEN RAISE EXCEPTION 'expected partition exchange: %',p; END IF;
  IF NOT EXISTS (SELECT FROM jsonb_path_query(p,'strict $.**."Frame Preparation Slot Rows"') n WHERE n::text='0')
    THEN RAISE EXCEPTION 'expected direct state frames: %',p; END IF;
  IF NOT EXISTS (SELECT FROM jsonb_path_query(p,'strict $.**."Table Frozen At"')) OR
     NOT EXISTS (SELECT FROM jsonb_path_query(p,'strict $.**."Vector SERIALFUNC Calls"') n
                 WHERE n::text::int BETWEEN 1 AND 400) THEN
    RAISE EXCEPTION 'expected the frozen table to serialize groups in batches: %',p; END IF;
  EXECUTE 'CREATE TEMP TABLE actual AS '||q;
  IF EXISTS (SELECT FROM actual a FULL JOIN (SELECT h,sum(x) n FROM samples GROUP BY h) r USING(h)
             WHERE a.h IS NULL OR r.h IS NULL OR a.n IS DISTINCT FROM r.n)
    THEN RAISE EXCEPTION 'incorrect repartitioned groups'; END IF;
  DROP TABLE actual;
 END LOOP;
END $$;
DROP SCHEMA partial_udf CASCADE;
