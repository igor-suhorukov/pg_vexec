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
SELECT point_count FROM vexec_cluster.kmeans_step('arrays','id','a','update','{{0,0}}');
SELECT count(*) FROM vexec_cluster.kmeans_step('arrays','id','d','seed');
RESET ROLE;
DROP OWNED BY vxc_reader;
DROP ROLE vxc_reader;

-- Equal medoid costs resolve to the smaller ID. Noise never wins.
SELECT id, cluster_id FROM vexec_cluster.hdbscan_with_medoids(
    '"Sample points"','Row ID','Value',3,2,backend=>'cpu') WHERE is_medoid ORDER BY id;
SELECT * FROM vexec_cluster.hdbscan_medoids(
    '"Sample points"','Row ID','Value',3,2,metric=>'l1') ORDER BY medoid_id;
CREATE TABLE labeled AS SELECT i AS id, i/6 AS label, ARRAY[100*(i/6),i%6] AS v
FROM generate_series(0,11) i;
SELECT vexec_cluster.hdbscan_relative_validity('labeled','label','v',2,'cpu');
UPDATE labeled SET label = NULL;
SELECT vexec_cluster.hdbscan_relative_validity('labeled','label','v',2) IS NULL AS all_noise;
SELECT count(*) FROM vexec_cluster.hdbscan_medoids('labeled','id','v',3,2,
    max_cluster_size_fraction=>0.5);
SELECT * FROM vexec_cluster.hdbscan('labeled','id','v',backend=>'invalid');
SELECT * FROM vexec_cluster.hdbscan('labeled','id','v',metric=>'unknown');
SELECT * FROM vexec_cluster.hdbscan('labeled','id','v',alpha=>0);
SELECT * FROM vexec_cluster.hdbscan('labeled','id','v',cluster_selection_method=>'unknown');

-- Auto falls back to CPU. Forced Vulkan must not silently do so.
SET vexec_cluster.vulkan_device = 'vxc-device-that-does-not-exist';
SELECT vexec_cluster.hdbscan_backend(), count(*) FROM vexec_cluster.hdbscan('labeled','id','v',3,2);
DO $$
BEGIN
    PERFORM * FROM vexec_cluster.hdbscan('labeled','id','v',3,2,backend=>'vulkan');
    RAISE EXCEPTION 'unexpected success';
EXCEPTION WHEN OTHERS THEN
    IF SQLERRM NOT LIKE 'HDBSCAN failed: %Vulkan%' THEN RAISE; END IF;
END
$$;
RESET vexec_cluster.vulkan_device;

-- Aggregate order follows the ID, even with reverse input. Groups are independent.
WITH input AS (
    SELECT g, i, ARRAY[g*1000+100*(i/6),i%6]::numeric[] AS v
    FROM generate_series(1,2) g, generate_series(11,0,-1) i
), groups AS (
    SELECT g, vexec_cluster.hdbscan_agg(i, v, vexec_cluster.hdbscan_options(3,2,'cpu')) AS members,
           vexec_cluster.hdbscan_relative_validity_agg(i/6, v,
               vexec_cluster.hdbscan_options(min_samples=>2)) AS score
    FROM input GROUP BY g
)
SELECT g, score, count(*), array_agg(id ORDER BY id) FILTER (WHERE is_medoid) AS medoids
FROM groups CROSS JOIN LATERAL unnest(members)
GROUP BY g,score ORDER BY g;
SELECT cardinality(vexec_cluster.hdbscan_agg(id,v)),
       vexec_cluster.hdbscan_relative_validity_agg(NULL::bigint,v) IS NULL AS noise
FROM labeled;
SELECT vexec_cluster.hdbscan_agg(NULL::bigint,NULL::real[]) IS NULL AS empty_group;
SELECT vexec_cluster.hdbscan_agg(id,v,vexec_cluster.hdbscan_options(3+id,2)) FROM labeled;
SELECT vexec_cluster.hdbscan_agg(id,ARRAY[1,NULL]) FROM labeled;
SELECT vexec_cluster.hdbscan_agg(id,ARRAY['NaN'::real]) FROM labeled;
SELECT vexec_cluster.hdbscan_agg(id,CASE WHEN id=1 THEN ARRAY[1] ELSE v END) FROM labeled;
SELECT vexec_cluster.hdbscan_agg(NULL::bigint,v) FROM labeled;
SELECT * FROM vexec_cluster.hdbscan_vulkan_support(100,4,device=>'no such device');
SELECT count(*) FROM vexec_cluster.hdbscan_vulkan_capabilities('no such device');
SELECT * FROM vexec_cluster.hdbscan_vulkan_support(100,0);

-- Adjacent integers above 2^24 round together in the default precision.
CREATE TABLE precise AS SELECT i id, ARRAY[16777216+i]::double precision[] v FROM generate_series(0,1) i;
SELECT * FROM vexec_cluster.kmeans('precise','id','v',2);
SELECT * FROM vexec_cluster.kmeans('precise','id','v',2,compute_precision=>'fp64') ORDER BY id;
SELECT count(*) FROM vexec_cluster.kmeans('labeled','id','v',2,backend=>'auto',device=>'no such device');
SELECT * FROM vexec_cluster.kmeans('labeled','id','v',2,compute_precision=>'bad');
DO $$
BEGIN
    PERFORM * FROM vexec_cluster.kmeans('labeled','id','v',2,backend=>'vulkan',device=>'no such device');
    RAISE EXCEPTION 'unexpected success';
EXCEPTION WHEN OTHERS THEN
    IF SQLERRM NOT LIKE 'K-means Vulkan failed:%' THEN RAISE; END IF;
END
$$;

-- Standalone workers support invoker rights, deterministic seeds and empty groups.
CREATE TABLE shards(tenant integer, id bigint, v real[]);
INSERT INTO shards VALUES (2,1,'{0,0}'),(-1,1,'{10,0}'),(1,2,'{12,2}'),(3,3,NULL);
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','seed', partition_column=>'tenant');
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','seed','{{10,0}}');
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','update','{{0,0},{10,0},{100,0}}')
ORDER BY cluster_id;
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','assign','{{0,0},{11,1}}',
    partition_column=>'tenant', bucket=>1, buckets=>2) ORDER BY row_id;
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','seed',partition_column=>'tenant',
    bucket=>0,buckets=>5);
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','update','{{0,0}}',
    partition_column=>'tenant',bucket=>0,buckets=>5);
SELECT count(*), bool_and(cluster_id=id_mod AND distance=abs(row_id%5-2)) AS correct
FROM (SELECT *, row_id%2 id_mod FROM vexec_cluster.kmeans_step('arrays','id','d','assign',
      '{{0,2},{100,2}}', backend=>'auto', device=>'no such device', compute_precision=>'fp64')) s;
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','oops');
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','assign');
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','update','{{1,NULL}}');
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','seed','{{NaN,1}}');
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','assign','{{1}}');
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','seed',bucket=>1);
SELECT * FROM vexec_cluster.kmeans_step('shards','id','v','seed',partition_column=>'id');

-- Typed worker inputs, self exclusion and deterministic local numbering.
SELECT * FROM vexec_cluster.hdbscan_distributed('shards','id','v');
SELECT * FROM vexec_cluster.hdbscan_distributed('shards','id','v',mode=>'x');
SELECT * FROM vexec_cluster.hdbscan_distributed('shards','id','v',k=>0);
SELECT * FROM vexec_cluster.hdbscan_distributed('shards','id','v',max_workers=>2);
SELECT * FROM vexec_cluster.hdbscan_distributed('shards','id','v',mode=>'local',max_workers=>-1);
SELECT * FROM vexec_cluster.hdbscan_distributed('shards','id','v',mode=>'local',workers=>ARRAY['w','w']);
SELECT * FROM vexec_cluster.hdbscan_distributed('shards','id','v',mode=>'local',workers=>ARRAY['w',NULL]);
SELECT * FROM vexec_cluster.hdbscan_distributed('shards','id','v',mode=>'local',workers=>ARRAY['']);
SELECT * FROM vexec_cluster.hdbscan_distributed_last_profile();
SELECT * FROM vexec_cluster.hdbscan_distributed_last_workers();
BEGIN;
DECLARE bad_shape CURSOR FOR SELECT 1, '{1}'::real[], 0;
SAVEPOINT before_bad_shape;
SELECT * FROM vexec_cluster._kmeans_cursor('bad_shape','seed','{}','cpu','','fp32',false);
ROLLBACK TO before_bad_shape;
DECLARE valid_input CURSOR FOR SELECT id,v::float8[],tenant FROM shards;
SELECT * FROM vexec_cluster._kmeans_cursor('valid_input','seed','{}','cpu','','fp32',false);
COMMIT;
SELECT weights FROM vexec_cluster._hdbscan_block('{0,1,2}','{{0},{3},{10}}','{}',
    0,'neighbors',2,1,'euclidean',1,0,'eom',false,0,0);
SELECT weights FROM vexec_cluster._hdbscan_block('{0,1,2}','{{0},{3},{10}}','{}',
    1,'neighbors',2,1,'euclidean',1,0,'eom',false,0,0);
SELECT edges, weights FROM vexec_cluster._hdbscan_block('{0,1,2}','{{0},{3},{10}}','{3,3,7}',
    0,'tree',2,1,'euclidean',1,0,'eom',false,0,0);
SELECT edges, weights FROM vexec_cluster._hdbscan_block('{0,1,2,3}','{{0},{1},{10},{11}}','{}',
    0,'local',2,1,'euclidean',1,0,'eom',false,0,0);
SELECT * FROM vexec_cluster._hdbscan_block('{0,1,2}','{{0},{3},{10}}','{}',
    0,'tree',2,1,'euclidean',1,0,'eom',false,0,0);
SELECT * FROM vexec_cluster._hdbscan_block('{0,1,2}','{{0},{3},{10}}','{}',
    3,'local',2,1,'euclidean',1,0,'eom',false,0,0);
SELECT * FROM vexec_cluster._hdbscan_block('{0,1,2}','{{0},{NULL},{10}}','{}',
    0,'local',2,1,'euclidean',1,0,'eom',false,0,0);

-- A worker consumes exactly one ordered stream in the current transaction.
BEGIN;
SELECT vexec_cluster._hdbscan_append('{{0},{1}}', 4, 0);
SELECT vexec_cluster._hdbscan_append('{{10}}', 4, 2);
SELECT edges, weights FROM vexec_cluster._hdbscan_block('{0,1,2,3}','{{11}}','{}',
    0,'local',2,1,'euclidean',1,0,'eom',false,0,0);
SAVEPOINT partial;
SELECT vexec_cluster._hdbscan_append('{{0}}', 4, 0);
SELECT vexec_cluster._hdbscan_append('{{2}}', 4, 2);
ROLLBACK TO partial;
SELECT vexec_cluster._hdbscan_append('{{2}}', 4, 1);
ROLLBACK;
BEGIN;
SELECT vexec_cluster._hdbscan_append('{{0}}', 4, 0);
COMMIT;
SELECT vexec_cluster._hdbscan_append('{{2}}', 4, 1);
