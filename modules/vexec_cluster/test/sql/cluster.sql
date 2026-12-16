-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_cluster;
SET vexec.mode = force;
-- Neither pgvector nor lance_tam is installed.
SELECT extname FROM pg_extension WHERE extname IN ('vector', 'lance_tam');

CREATE TABLE "Sample points" ("Row ID" bigint, "Value" real[]);
INSERT INTO "Sample points"
SELECT i, ARRAY[(i/6)*100,i%6] FROM generate_series(11,0,-1) i;
INSERT INTO "Sample points" VALUES (100,'{999,999}'), (101,NULL);
SELECT * FROM vexec_cluster.hdbscan('"Sample points"', 'Row ID', 'Value', 3, 2) ORDER BY id;
SELECT * FROM vexec_cluster.kmeans('"Sample points"', 'Row ID', 'Value', 3) ORDER BY id;

-- Exercise the cursor boundary, every supported array element type, and
-- comparison of final assignments against updated centers.
CREATE TABLE arrays AS
SELECT i::smallint id, a::smallint[] s, a, a::bigint[] b, a::numeric[] n,
       a::double precision[] d FROM
  (SELECT i, ARRAY[(i%2)*100,i%5] a FROM generate_series(0,599) i) points;
SELECT col, count(*), bool_and(cluster_id = id%2 AND distance = abs(id%5 - 2)) AS correct
FROM unnest(ARRAY['s','a','b','n','d']) col,
     LATERAL vexec_cluster.kmeans('arrays','id',col::name,2,1)
GROUP BY col ORDER BY col;

CREATE TABLE bad(id integer, v double precision[]);
SELECT * FROM vexec_cluster.hdbscan('bad','id','v');
SELECT * FROM vexec_cluster.kmeans('bad','id','v',1);
INSERT INTO bad VALUES (1,'{0}');
SELECT * FROM vexec_cluster.hdbscan('bad','id','v');
SELECT * FROM vexec_cluster.kmeans('bad','id','v',0);
SELECT * FROM vexec_cluster.kmeans('bad','id','v',1,0);
SELECT * FROM vexec_cluster.kmeans('bad','id','v',1,tolerance => 'NaN');
SELECT * FROM vexec_cluster.kmeans('bad','id','v',1,distributed => true);
SELECT * FROM vexec_cluster.hdbscan('bad','id','v',1);
SELECT * FROM vexec_cluster.hdbscan('bad','id','v',2,0);
SELECT * FROM vexec_cluster.kmeans('bad','id','id',1);
SELECT * FROM vexec_cluster.hdbscan('bad','id','missing');
INSERT INTO bad VALUES (2,'{0}');
SELECT * FROM vexec_cluster.kmeans('bad','id','v',2);
UPDATE bad SET v = '{1,2}' WHERE id=2;
SELECT * FROM vexec_cluster.hdbscan('bad','id','v');
UPDATE bad SET v = '{NULL}' WHERE id=2;
SELECT * FROM vexec_cluster.kmeans('bad','id','v',1);
UPDATE bad SET v = '{}' WHERE id=2;
SELECT * FROM vexec_cluster.hdbscan('bad','id','v');
UPDATE bad SET v = '{{1,2}}' WHERE id=2;
SELECT * FROM vexec_cluster.kmeans('bad','id','v',1);
UPDATE bad SET v = '{Infinity}' WHERE id=2;
SELECT * FROM vexec_cluster.hdbscan('bad','id','v');
UPDATE bad SET v = '{NaN}' WHERE id=2;
SELECT * FROM vexec_cluster.kmeans('bad','id','v',1);
UPDATE bad SET v = '{1e100}' WHERE id=2;
SELECT * FROM vexec_cluster.hdbscan('bad','id','v');
UPDATE bad SET v = '{1}', id = NULL WHERE id=2;
SELECT * FROM vexec_cluster.kmeans('bad','id','v',1);

-- A same-named user type never enables the pgvector adapter.
CREATE DOMAIN vector AS real[];
CREATE TABLE imitation(id int, v vector);
SELECT * FROM vexec_cluster.hdbscan('imitation','id','v');

-- Invoker rights and row-level security apply to both input columns.
CREATE ROLE vxc_reader;
ALTER TABLE arrays ENABLE ROW LEVEL SECURITY;
CREATE POLICY even_only ON arrays FOR SELECT TO vxc_reader USING (id%2=0);
GRANT USAGE ON SCHEMA vexec_cluster TO vxc_reader;
GRANT SELECT(id, a) ON arrays TO vxc_reader;
SET ROLE vxc_reader;
SELECT count(*) FROM vexec_cluster.kmeans('arrays','id','a',1);
SELECT count(*) FROM vexec_cluster.hdbscan('arrays','id','d');
RESET ROLE;
DROP OWNED BY vxc_reader;
DROP ROLE vxc_reader;
