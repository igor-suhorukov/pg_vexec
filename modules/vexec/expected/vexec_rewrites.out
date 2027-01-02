-- SPDX-License-Identifier: Apache-2.0
-- Missing buckets and present, all-NULL buckets have different join semantics.
BEGIN;
CREATE TEMP TABLE pv_measure(k varchar, bucket bigint, amount numeric);
INSERT INTO pv_measure VALUES ('a',1,2),('a',1,3),('a',2,NULL),('b',1,9),(NULL,1,8),(NULL,2,7);
DO $$
DECLARE
  q text := 'WITH g AS (SELECT k,bucket,sum(amount) s FROM pv_measure GROUP BY k,bucket)
    SELECT x.k,x.s first_sum,y.s second_sum FROM g x,g y
    WHERE x.k=y.k AND x.bucket=1 AND y.bucket=2';
  p jsonb;
BEGIN
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (VERBOSE, FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%sum(CASE%' THEN RAISE EXCEPTION 'missing grouped pivot'; END IF;
  EXECUTE 'CREATE TEMP TABLE pv_result AS '||q;
  IF (SELECT count(*) FROM pv_result)<>1 OR NOT EXISTS
    (SELECT FROM pv_result WHERE k='a' AND first_sum=5 AND second_sum IS NULL)
    THEN RAISE EXCEPTION 'incorrect bucket membership'; END IF;
END $$;
ROLLBACK;
-- One row per ordering key permits adjacent ranks, including nullable payloads.
BEGIN;
CREATE TEMP TABLE neighbor_input(k varchar, m int, x int);
INSERT INTO neighbor_input VALUES ('a',1,NULL),('a',2,2),('a',2,3),('a',4,7),(NULL,1,1),(NULL,2,2),(NULL,4,4);
DO $$
DECLARE q text := 'WITH g AS (SELECT k,m,sum(x) AS x,rank() OVER (PARTITION BY k ORDER BY m) AS r
  FROM neighbor_input GROUP BY k,m) SELECT c.m,c.x,p.x AS px,n.x AS nx FROM g c,g p,g n
  WHERE c.k=p.k AND c.k=n.k AND c.r=p.r+1 AND c.r=n.r-1'; p jsonb;
BEGIN
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%lag(%' OR p::text NOT LIKE '%lead(%' THEN RAISE EXCEPTION 'missing offsets'; END IF;
  EXECUTE 'CREATE TEMP TABLE neighbor_result AS '||q;
  IF (SELECT count(*) FROM neighbor_result)<>1 OR NOT EXISTS
    (SELECT FROM neighbor_result WHERE m=2 AND x=5 AND px IS NULL AND nx=7)
    THEN RAISE EXCEPTION 'incorrect neighbors'; END IF;
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) '||replace(q,'GROUP BY k,m','GROUP BY k,m,x') INTO p;
  IF p::text LIKE '%lag(%' THEN RAISE EXCEPTION 'accepted tied ranks'; END IF;
END $$;
ROLLBACK;
-- The two date predicates stay in each branch. Other dimension multiplicities
-- and NULL prices survive the shared joins and final aggregate.
BEGIN;
CREATE TEMP TABLE sd_a(i int, d int, x numeric);
CREATE TEMP TABLE sd_b(d int, x numeric, i int);
CREATE TEMP TABLE sd_date(d int, y bigint, m bigint);
CREATE TEMP TABLE sd_item(i int, k text);
INSERT INTO sd_date VALUES (1,7,2),(1,7,2),(2,7,1);
INSERT INTO sd_item VALUES (1,'A'),(1,'A'),(2,'B');
INSERT INTO sd_a VALUES (1,1,3),(2,1,NULL),(1,2,100);
INSERT INTO sd_b VALUES (1,5,1),(1,7,9);
DO $$
DECLARE q text := 'WITH a AS (SELECT k,sum(x) s FROM sd_a f,sd_date d,sd_item i
    WHERE f.d=d.d AND f.i=i.i AND d.y=7 AND d.m=2 GROUP BY k),
  b AS (SELECT k,sum(x) s FROM sd_b f,sd_date d,sd_item i
    WHERE f.d=d.d AND f.i=i.i AND d.y=7 AND d.m=2 GROUP BY k)
  SELECT k,sum(s) AS total FROM (SELECT * FROM a UNION ALL SELECT * FROM b) u GROUP BY k'; p jsonb;
BEGIN
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF jsonb_array_length(jsonb_path_query_array(p,'strict $.**."Relation Name" ? (@ == "sd_item")', '{}', true))<>1
    THEN RAISE EXCEPTION 'dimensions were not shared'; END IF;
  EXECUTE 'CREATE TEMP TABLE sd_result AS '||q;
  IF (SELECT count(*) FROM sd_result)<>2 OR NOT EXISTS (SELECT FROM sd_result WHERE k='A' AND total=32)
    OR NOT EXISTS (SELECT FROM sd_result WHERE k='B' AND total IS NULL) THEN RAISE EXCEPTION 'incorrect sums'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||replace(q,'f.d=d.d AND f.i=i.i AND d.y=7 AND d.m=2 GROUP BY k)
  SELECT','f.d=d.d AND f.i=i.i AND d.y=8 AND d.m=2 GROUP BY k)
  SELECT') INTO p;
  IF jsonb_array_length(jsonb_path_query_array(p,'strict $.**."Relation Name" ? (@ == "sd_item")', '{}', true))<>2
    THEN RAISE EXCEPTION 'unequal branch filters were shared'; END IF;
END $$;
ROLLBACK;
-- A NULL in either component prevents a cross-source match. Duplicates
-- within a source count once, and an empty full join yields NULL sums.
BEGIN;
CREATE TEMP TABLE mc_left(c int, i int);
CREATE TEMP TABLE mc_right(c int, i int);
INSERT INTO mc_left VALUES (1,1),(1,1),(1,NULL),(NULL,2),(4,1);
INSERT INTO mc_right VALUES (1,1),(1,NULL),(NULL,2),(NULL,2),(5,1);
DO $$
DECLARE q text := 'WITH a AS (SELECT c,i FROM mc_left GROUP BY c,i),
  b AS (SELECT c,i FROM mc_right GROUP BY c,i)
  SELECT sum(CASE WHEN a.c IS NOT NULL AND b.c IS NULL THEN 1 ELSE 0 END) l,
         sum(CASE WHEN a.c IS NULL AND b.c IS NOT NULL THEN 1 ELSE 0 END) r,
         sum(CASE WHEN a.c IS NOT NULL AND b.c IS NOT NULL THEN 1 ELSE 0 END) both,
         sum(CASE WHEN a.c IS NULL AND b.c IS NULL THEN 1 ELSE 0 END) neither
  FROM a FULL JOIN b ON a.c=b.c AND a.i=b.i'; p jsonb; t record;
BEGIN
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%bit_or(%' THEN RAISE EXCEPTION 'missing membership aggregate'; END IF;
  EXECUTE q INTO t;
  IF ROW(t.l,t.r,t.both,t.neither) IS DISTINCT FROM ROW(2::bigint,2::bigint,1::bigint,2::bigint)
    THEN RAISE EXCEPTION 'incorrect source mask'; END IF;
  TRUNCATE mc_left,mc_right;
  EXECUTE q INTO t;
  IF t IS NOT NULL OR t.l IS NOT NULL OR t.r IS NOT NULL OR t.both IS NOT NULL OR t.neither IS NOT NULL
    THEN RAISE EXCEPTION 'empty membership sum differs'; END IF;
END $$;
ROLLBACK;
-- Share repeated fact/date joins while keeping the global average independent
-- of item membership and retaining duplicate dimension rows in monthly totals.
BEGIN;
CREATE TEMP TABLE fm_one(i bigint, d int, q int, price numeric(8,2));
CREATE TEMP TABLE fm_two(LIKE fm_one);
CREATE TEMP TABLE fm_item(i bigint, k int);
CREATE TEMP TABLE fm_date(d int, yr int, mon int);
INSERT INTO fm_one VALUES (1,1,1,9),(1,1,2,9),(2,1,1,NULL),(NULL,1,1,12),(99,1,1,99),(1,2,1,1);
INSERT INTO fm_two SELECT * FROM fm_one;
INSERT INTO fm_item VALUES (1,1),(1,1),(2,NULL);
INSERT INTO fm_date VALUES (1,2001,11),(1,2001,11),(2,2000,4);
DO $$
DECLARE
  member text := 'SELECT k FROM FACT f,fm_item i,fm_date d WHERE f.i=i.i AND f.d=d.d AND yr BETWEEN 2000 AND 2001';
  sample text := 'SELECT q,price FROM FACT f,fm_date d WHERE f.d=d.d AND yr BETWEEN 2000 AND 2001';
  monthly text := 'SELECT k,sum(q*price) s,count(*) n FROM FACT f,fm_item i,fm_date d WHERE f.i=i.i AND f.d=d.d
    AND yr=2001 AND mon=11 AND f.i IN (SELECT i FROM present) GROUP BY k HAVING sum(q*price)>(SELECT v FROM threshold)';
  q text := 'WITH present AS (SELECT i FROM fm_item i,('||replace(member,'FACT','fm_one')||' INTERSECT '||
    replace(member,'FACT','fm_two')||') a WHERE i.k=a.k), threshold AS (SELECT avg(q*price) v FROM ('||
    replace(sample,'FACT','fm_one')||' UNION ALL '||replace(sample,'FACT','fm_two')||') u)
    SELECT k,sum(s) s,sum(n) n FROM ('||replace(monthly,'FACT','fm_one')||' UNION ALL '||
    replace(monthly,'FACT','fm_two')||') u GROUP BY ROLLUP(k)';
  p jsonb;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE fm_ref AS '||q;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF jsonb_array_length(jsonb_path_query_array(p,'strict $.**."Relation Name" ? (@ == "fm_one")','{}',true))<>1
    THEN RAISE EXCEPTION 'fact input was not shared'; END IF;
  EXECUTE 'CREATE TEMP TABLE fm_got AS '||q;
  IF EXISTS (TABLE fm_got EXCEPT ALL TABLE fm_ref) OR EXISTS (TABLE fm_ref EXCEPT ALL TABLE fm_got)
    THEN RAISE EXCEPTION 'shared fact measures differ'; END IF;
END $$;
ROLLBACK;
-- The grouped subquery must preserve duplicate outer rows and reject NULL,
-- all-NULL and missing groups. Leave an indexed scalar probe to PostgreSQL.
BEGIN;
CREATE TEMP TABLE sa_fact(k bigint, j bigint, d date, v numeric(8,2));
CREATE TEMP TABLE sa_probe(k bigint, j bigint, v numeric(8,2));
INSERT INTO sa_fact SELECT i,1,DATE '2000-01-01',2 FROM generate_series(100,10100) i;
INSERT INTO sa_fact VALUES (1,1,'2000-01-01',2),(1,1,'2000-01-01',2),
  (1,1,'1999-01-01',100),(1,2,'2000-01-01',NULL),(NULL,1,'2000-01-01',10);
INSERT INTO sa_probe VALUES (1,1,7),(1,1,7),(1,1,1),(1,1,2),
  (1,2,9),(NULL,1,9),(2,1,9),(1,1,NULL);
ANALYZE sa_fact;
DO $$
DECLARE similarity text := 'FROM sa_probe p WHERE p.v > 0.5 *
    (SELECT sum(f.v) FROM sa_fact f WHERE f.k=p.k AND f.j=p.j AND
      f.d BETWEEN DATE ''2000-01-01'' AND DATE ''2000-01-31'')';
  q text := 'SELECT p.* '||similarity;
  extrema text := 'SELECT p.* FROM sa_probe p WHERE p.v =
    (SELECT min(f.v) FROM sa_fact f WHERE f.k=p.k AND f.j=p.j)';
  p jsonb;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE sa_ref AS '||q;
  EXECUTE 'CREATE TEMP TABLE sa_min_ref AS '||extrema;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%SubPlan%' THEN RAISE EXCEPTION 'expected grouped scalar sum'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||extrema INTO p;
  IF p::text LIKE '%SubPlan%' THEN RAISE EXCEPTION 'expected grouped scalar minimum'; END IF;
  EXECUTE 'CREATE TEMP TABLE sa_got AS '||q;
  EXECUTE 'CREATE TEMP TABLE sa_min_got AS '||extrema;
  IF EXISTS (TABLE sa_got EXCEPT ALL TABLE sa_ref)
    OR EXISTS (TABLE sa_ref EXCEPT ALL TABLE sa_got)
    OR EXISTS (TABLE sa_min_got EXCEPT ALL TABLE sa_min_ref)
    OR EXISTS (TABLE sa_min_ref EXCEPT ALL TABLE sa_min_got)
    THEN RAISE EXCEPTION 'grouped scalar aggregate differs'; END IF;
  CREATE INDEX ON sa_fact(k,j);
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%SubPlan%' THEN RAISE EXCEPTION 'indexed scalar probe was rewritten'; END IF;
END $$;
ROLLBACK;
-- The original materialized CTE is shared by the probe and grouped average.
BEGIN;
CREATE TEMP TABLE sa_totals(k bigint, j bigint, v numeric(8,2));
INSERT INTO sa_totals SELECT i,1,2 FROM generate_series(100,10100) i;
INSERT INTO sa_totals VALUES (1,1,3),(1,1,3),(1,2,30),(1,3,NULL),(2,1,NULL);
ANALYZE sa_totals;
DO $$
DECLARE q text := 'WITH totals AS (SELECT k,j,sum(v) n FROM sa_totals GROUP BY k,j)
  SELECT a.* FROM totals a WHERE a.k<3 AND a.n >
    (SELECT avg(b.n)*1.2 FROM totals b WHERE b.k=a.k)';
  p jsonb;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE sa_cte_ref AS '||q;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%SubPlan%' THEN RAISE EXCEPTION 'expected average over grouped CTE keys'; END IF;
  EXECUTE 'CREATE TEMP TABLE sa_cte_got AS '||q;
  IF EXISTS (TABLE sa_cte_got EXCEPT ALL TABLE sa_cte_ref)
    OR EXISTS (TABLE sa_cte_ref EXCEPT ALL TABLE sa_cte_got)
    THEN RAISE EXCEPTION 'grouped CTE average differs'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||replace(q,'totals AS (','totals AS NOT MATERIALIZED (') INTO p;
  IF p::text NOT LIKE '%SubPlan%' THEN RAISE EXCEPTION 'inlined CTE was rewritten'; END IF;
END $$;
ROLLBACK;
-- An identical selective join supplies a grouped SUM and an independent
-- total in HAVING. Share the join but retain both aggregates and their ACLs.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL work_mem='128MB';
CREATE UNLOGGED TABLE shared_fact AS
  SELECT i%50 item,i%100 a,1+(i/100)%10 b,
    CASE WHEN i%17=0 OR i%50=0 THEN NULL ELSE i%31-5 END qty,
    repeat('x',512) pad FROM generate_series(1,20000) i;
CREATE UNLOGGED TABLE shared_supplier AS SELECT i id,i%10 rid FROM generate_series(0,99) i;
ALTER TABLE shared_supplier ADD PRIMARY KEY(id);
CREATE UNLOGGED TABLE shared_region AS SELECT i id FROM generate_series(0,9) i;
ALTER TABLE shared_region ADD PRIMARY KEY(id);
ANALYZE shared_fact;
ANALYZE shared_supplier;
ANALYZE shared_region;
CREATE ROLE shared_input_reader;
GRANT SELECT(item,a,b,qty) ON shared_fact TO shared_input_reader;
GRANT SELECT(id,rid) ON shared_supplier TO shared_input_reader;
GRANT SELECT(id) ON shared_region TO shared_input_reader;
SET LOCAL ROLE shared_input_reader;
DO $$
DECLARE src text := 'shared_fact f,shared_supplier s,shared_region r
  WHERE mod(f.a*f.b,100)=s.id AND s.rid=r.id AND r.id=1';
  q text; p jsonb; part text; n int; workers int;
BEGIN
  FOREACH part IN ARRAY ARRAY[src,replace(src,'r.id=1','r.id=999')] LOOP
    q := 'SELECT f.item,sum(f.qty) AS total FROM '||part||' GROUP BY f.item
      HAVING sum(f.qty)>(SELECT sum(f.qty)*.005 FROM '||part||') ORDER BY total DESC';
    SET LOCAL vexec.mode=off;
    EXECUTE 'CREATE TEMP TABLE shared_ref AS '||q;
    SET LOCAL vexec.mode=auto;
    EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
    IF NOT jsonb_path_exists(p,'$.**."CTE Name" ? (@ == "vexec_shared_input")') OR
       jsonb_array_length(jsonb_path_query_array(p,'strict $.**."Relation Name" ? (@ == "shared_fact")','{}',true))<>1 THEN
      RAISE EXCEPTION 'identical input was not shared: %',p;
    END IF;
    EXECUTE 'CREATE TEMP TABLE shared_got AS '||q;
    IF EXISTS (TABLE shared_got EXCEPT ALL TABLE shared_ref) OR
       EXISTS (TABLE shared_ref EXCEPT ALL TABLE shared_got) THEN
      RAISE EXCEPTION 'shared aggregate input changed the answer';
    END IF;
    SELECT count(*) INTO n FROM shared_ref;
    IF (part=src AND n=0) OR (part<>src AND n<>0) THEN
      RAISE EXCEPTION 'invalid test fixture';
    END IF;
    DROP TABLE shared_ref,shared_got;
  END LOOP;
  -- Sharing all joined rows would materialize the entire fact input and
  -- discard the parallel partial aggregates. Keep the two original paths.
  part := replace(src,' AND r.id=1','');
  q := 'SELECT f.item,sum(f.qty) AS total FROM '||part||' GROUP BY f.item
      HAVING sum(f.qty)>(SELECT sum(f.qty)*.005 FROM '||part||')';
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE shared_ref AS '||q;
  FOREACH workers IN ARRAY ARRAY[0,3] LOOP
    PERFORM set_config('max_parallel_workers_per_gather',workers::text,true);
    SET LOCAL vexec.mode=auto;
    EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
    IF p::text LIKE '%vexec_shared_input%' THEN RAISE EXCEPTION 'dense input was shared'; END IF;
    EXECUTE 'CREATE TEMP TABLE shared_got AS '||q;
    IF EXISTS (TABLE shared_got EXCEPT ALL TABLE shared_ref)
      OR EXISTS (TABLE shared_ref EXCEPT ALL TABLE shared_got) THEN
      RAISE EXCEPTION 'dense aggregate input changed the answer';
    END IF;
    DROP TABLE shared_got;
  END LOOP;
  DROP TABLE shared_ref;
  q := 'SELECT f.item,sum(f.qty) AS total FROM '||src||' GROUP BY f.item
      HAVING sum(f.qty)>(SELECT sum(f.qty)*.005 FROM '||replace(src,'r.id=1','r.id=2')||')';
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%vexec_shared_input%' THEN RAISE EXCEPTION 'different inputs were shared'; END IF;
  part := src||' AND random()>=0';
  q := 'SELECT f.item,sum(f.qty) AS total FROM '||part||' GROUP BY f.item
      HAVING sum(f.qty)>(SELECT sum(f.qty)*.005 FROM '||part||')';
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%vexec_shared_input%' THEN RAISE EXCEPTION 'volatile input was shared'; END IF;
END $$;
RESET ROLE;
ALTER TABLE shared_fact ENABLE ROW LEVEL SECURITY;
CREATE POLICY shared_policy ON shared_fact TO shared_input_reader USING (a>=0);
SET LOCAL ROLE shared_input_reader;
DO $$
DECLARE p jsonb;
BEGIN
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT f.item,sum(f.qty) FROM shared_fact f,shared_supplier s,shared_region r
    WHERE mod(f.a*f.b,100)=s.id AND s.rid=r.id AND r.id=1 GROUP BY f.item
    HAVING sum(f.qty)>(SELECT sum(f.qty)*.005 FROM shared_fact f,shared_supplier s,shared_region r
      WHERE mod(f.a*f.b,100)=s.id AND s.rid=r.id AND r.id=1)' INTO p;
  IF p::text LIKE '%vexec_shared_input%' THEN RAISE EXCEPTION 'row-security input was shared'; END IF;
END $$;
RESET ROLE;
ROLLBACK;
