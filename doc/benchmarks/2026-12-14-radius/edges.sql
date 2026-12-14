-- SPDX-License-Identifier: Apache-2.0
-- Use -v distance=1 for the planner changes, omit for the separate prototype.
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL jit=off;
SET LOCAL vexec.min_rows=1;
SET LOCAL max_parallel_workers_per_gather=0;
CREATE TEMP TABLE p(id int, g geometry(Point,3857));
CREATE TEMP TABLE q(LIKE p);
-- Duplicate rows, signed zero, coincidence, a 3-4-5 tie, just below and
-- just above it, a box corner outside the disk, NULL and EMPTY.
INSERT INTO p VALUES (1,ST_Point(0,0,3857)),(1,ST_Point(0,0,3857)),
 (2,ST_Point(-1e-20,0,3857)),(3,NULL),(4,'SRID=3857;POINT EMPTY'),
 (5,ST_Point('-0'::float8,0,3857)),(6,ST_Point(1e30,-1e30,3857));
INSERT INTO q VALUES (1,ST_Point(3,4,3857)), (2,ST_Point(3,4.000000000000001,3857)),
 (3,ST_Point(3,3.999999999999999,3857)), (4,ST_Point(5,5,3857)),
 (5,ST_Point(1,0,3857)), (6,ST_Point(1e30,-1e30,3857)),
 (7,NULL),(8,'SRID=3857;POINT EMPTY'),(9,ST_Point(0,0,3857));
CREATE FUNCTION pg_temp.check_join(label text, stmt text, expect_fast boolean,
                                   require_fallback boolean DEFAULT false)
RETURNS TABLE(fixture text, matches bigint, fast bigint, fallback bigint, blocks bigint)
LANGUAGE plpgsql AS $$
DECLARE plan jsonb;
BEGIN
  PERFORM set_config('vexec.mode','off',true);
  EXECUTE 'CREATE TEMP TABLE expected AS ' || stmt;
  PERFORM set_config('vexec.mode','force',true);
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) ' || stmt INTO plan;
  EXECUTE 'CREATE TEMP TABLE actual AS ' || stmt;
  PERFORM set_config('vexec.mode','off',true);
  IF EXISTS ((TABLE actual EXCEPT ALL TABLE expected)
       UNION ALL (TABLE expected EXCEPT ALL TABLE actual)) THEN
    RAISE EXCEPTION 'wrong result for %',label;
  END IF;
  SELECT count(*) INTO matches FROM expected;
  DROP TABLE expected,actual;
  fast := coalesce((jsonb_path_query_first(plan,'$.**."Radius Decisions"'))::bigint,0);
  fallback := (jsonb_path_query_first(plan,'$.**."Exact Predicate Tests"'))::bigint;
  blocks := (jsonb_path_query_first(plan,'$.**."Build Blocks"'))::bigint;
  IF fallback IS NULL OR (fast>0) <> expect_fast OR (require_fallback AND fallback=0)
     OR (label LIKE 'spill%' AND blocks<=1) THEN
    RAISE EXCEPTION 'unexpected path for %: %',label,plan;
  END IF;
  fixture := label;
  RETURN NEXT;
END $$;
ANALYZE p;
ANALYZE q;
\if :{?distance}
SELECT * FROM pg_temp.check_join('tie',
 'SELECT p.id a,q.id b FROM p JOIN q ON ST_Distance(p.g,q.g)<=5',false,true);
SELECT * FROM pg_temp.check_join('rounding',
 'SELECT p.id a,q.id b FROM p JOIN q ON 1>=ST_Distance(q.g,p.g)',false,true);
SELECT * FROM pg_temp.check_join('zero',
 'SELECT p.id a,q.id b FROM p JOIN q ON ST_Distance(p.g,q.g)<=0',false,true);
SELECT * FROM pg_temp.check_join('tiny',
 'SELECT p.id a,q.id b FROM p JOIN q ON ST_Distance(p.g,q.g)<=1e-160',false,true);
INSERT INTO p VALUES (7,ST_Point('Infinity',1,3857)), (8,ST_Point('NaN',0,3857));
SELECT * FROM pg_temp.check_join('nonfinite',
 'SELECT p.id a,q.id b FROM p JOIN q ON ST_Distance(p.g,q.g)<=5',false,true);
\else
SELECT * FROM pg_temp.check_join('tie',
 'SELECT p.id a,q.id b FROM p JOIN q ON ST_DWithin(p.g,q.g,5)',true,true);
SELECT * FROM pg_temp.check_join('rounding',
 'SELECT p.id a,q.id b FROM p JOIN q ON ST_DWithin(q.g,p.g,1)',true,true);
SELECT * FROM pg_temp.check_join('zero',
 'SELECT p.id a,q.id b FROM p JOIN q ON ST_DWithin(p.g,q.g,0)',false,true);
SELECT * FROM pg_temp.check_join('tiny',
 'SELECT p.id a,q.id b FROM p JOIN q ON ST_DWithin(p.g,q.g,1e-160)',false,true);
INSERT INTO p VALUES (7,ST_Point('Infinity',1,3857)), (8,ST_Point('NaN',0,3857));
SELECT * FROM pg_temp.check_join('nonfinite',
 'SELECT p.id a,q.id b FROM p JOIN q ON ST_DWithin(p.g,q.g,5)',true,true);
CREATE TEMP TABLE z AS SELECT id,ST_Force3D(g)::geometry(PointZ,3857) AS g FROM q;
SELECT * FROM pg_temp.check_join('pointz',
 'SELECT p.id a,z.id b FROM p JOIN z ON ST_DWithin(p.g,z.g,5)',false,true);
\endif
TRUNCATE p,q;
INSERT INTO p SELECT i%1024,ST_Point(i%97,i/97,3857) FROM generate_series(1,2048) i;
INSERT INTO q SELECT i,ST_Point(i%97+3,i/97+4,3857) FROM generate_series(1,1024) i;
ANALYZE p;
ANALYZE q;
SET LOCAL work_mem='64kB';
SET LOCAL seq_page_cost=0.01;
\if :{?distance}
SELECT * FROM pg_temp.check_join('spill',
 'SELECT p.id a,q.id b FROM p JOIN q ON ST_Distance(p.g,q.g)<=5',false,true);
\else
SELECT * FROM pg_temp.check_join('spill',
 'SELECT p.id a,q.id b FROM p JOIN q ON ST_DWithin(p.g,q.g,5)',true,true);
SELECT * FROM pg_temp.check_join('spill_semi',
 'SELECT p.id FROM p WHERE EXISTS (SELECT FROM q WHERE ST_DWithin(p.g,q.g,5))',true);
SELECT * FROM pg_temp.check_join('spill_anti',
 'SELECT p.id FROM p WHERE NOT EXISTS (SELECT FROM q WHERE ST_DWithin(q.g,p.g,5))',true);
\endif
ROLLBACK;
