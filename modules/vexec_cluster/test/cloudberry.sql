-- SPDX-License-Identifier: Apache-2.0
-- Run on the port's coordinator, with gp_core and gp_sql installed.
\set ON_ERROR_STOP on
BEGIN;
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS vexec_cluster;
SET vexec.mode = force;
CREATE TABLE "Worker points" (id integer, v real[]) DISTRIBUTED BY (id);
INSERT INTO "Worker points"
SELECT i, ARRAY[100*(i%2),i%7] FROM generate_series(0,1399) i;
INSERT INTO "Worker points" VALUES (1400, NULL);

-- A partial for each center from every segment, including empty groups.
DO $$
DECLARE
    workers integer;
    partials integer;
    points bigint;
    expected integer;
    mode text;
    n integer;
BEGIN
    SELECT numsegments INTO expected FROM pg_catalog.gp_distribution_policy
      WHERE localoid = '"Worker points"'::regclass;
    FOREACH mode IN ARRAY ARRAY['on','off'] LOOP
        PERFORM set_config('gp.optimizer', mode, true);
        SELECT count(DISTINCT segment_id), count(*), sum(point_count)
          INTO workers, partials, points
          FROM vexec_cluster._kmeans_step('public."Worker points"', 'id','v','update',
                                          '{{0,0},{100,0},{200,0}}');
        IF workers IS DISTINCT FROM expected OR partials <> 3 * expected OR points <> 1400 THEN
            RAISE EXCEPTION 'unexpected segment contributions: %, %, %', workers, partials, points;
        END IF;
        SELECT count(*) INTO n
        FROM vexec_cluster.kmeans('"Worker points"', 'id','v',2,distributed=>true) d
        JOIN vexec_cluster.kmeans('"Worker points"', 'id','v',2) l USING (id,cluster_id,distance)
        WHERE d.cluster_id = d.id%2 AND d.distance = abs(d.id%7 - 3);
        IF n <> 1400 THEN
            RAISE EXCEPTION 'distributed K-means mismatch with gp.optimizer=%: %', mode, n;
        END IF;
        SELECT count(*) INTO n
        FROM vexec_cluster.kmeans('"Worker points"', 'id','v',2,distributed=>true,
                                  backend=>'auto',device=>'no such device',compute_precision=>'fp64')
        WHERE cluster_id = id%2 AND distance = abs(id%7 - 3);
        IF n <> 1400 THEN
            RAISE EXCEPTION 'distributed FP64 auto mismatch with gp.optimizer=%', mode;
        END IF;
        SELECT count(*) INTO n
        FROM vexec_cluster.hdbscan_medoids('"Worker points"','id','v',200,2,backend=>'cpu')
        WHERE medoid_id IN (3,10);
        IF n <> 2 THEN
            RAISE EXCEPTION 'coordinator HDBSCAN medoids mismatch with gp.optimizer=%', mode;
        END IF;
    END LOOP;
END
$$;

-- An opt-in check for clusters where every segment has a GPU.
\getenv segment_device VEXEC_CLUSTER_DEVICE
\if :{?segment_device}
SELECT set_config('vexec_cluster.vulkan_device', :'segment_device', true);
DO $$
DECLARE
    prec text;
    n int;
BEGIN
    FOREACH prec IN ARRAY ARRAY['fp32','fp64'] LOOP
        SELECT count(*) INTO n
          FROM vexec_cluster.kmeans('"Worker points"','id','v',2,
                 distributed=>true,backend=>'vulkan',compute_precision=>prec)
          WHERE cluster_id = id%2 AND distance = abs(id%7 - 3);
        IF n <> 1400 THEN RAISE EXCEPTION 'distributed Vulkan mismatch for %',prec; END IF;
    END LOOP;
END
$$;
\echo 'distributed Vulkan assignments passed in FP32 and FP64'
\endif

-- The point at 11 changes sides after the first update. The second
-- update must recompute both means, including groups absent on a segment.
CREATE TABLE vxc_moving(id integer, v double precision[]) DISTRIBUTED BY (id);
INSERT INTO vxc_moving
SELECT i, ARRAY[x] FROM unnest(ARRAY[0,9,9,9,9,9,9,10,11,20])
WITH ORDINALITY AS u(x,i);
DO $$
BEGIN
    IF (SELECT distance FROM vexec_cluster.kmeans('vxc_moving','id','v',2,1,distributed=>true)
        WHERE id = 10) IS DISTINCT FROM 4.5 OR
       (SELECT distance FROM vexec_cluster.kmeans('vxc_moving','id','v',2,distributed=>true)
        WHERE id = 10) IS DISTINCT FROM 0 THEN
        RAISE EXCEPTION 'unexpected distance after centroid update';
    END IF;
END
$$;

CREATE TABLE vxc_replica(id integer, v real[]) DISTRIBUTED REPLICATED;
DO $$
BEGIN
    PERFORM * FROM vexec_cluster.kmeans('vxc_replica','id','v',1,distributed=>true);
    RAISE EXCEPTION 'accepted a replicated table';
EXCEPTION WHEN OTHERS THEN
    IF SQLERRM NOT LIKE '%non-replicated distributed table%' THEN RAISE; END IF;
END
$$;

-- Optional pgvector on the port. Keep the base test usable without it.
SELECT EXISTS (SELECT FROM pg_available_extensions WHERE name='vector') AS has_vector \gset
\if :has_vector
CREATE EXTENSION IF NOT EXISTS vector;
CREATE TABLE vxc_pg(id integer, v vector(2), h halfvec(2), s sparsevec(2)) DISTRIBUTED BY (id);
INSERT INTO vxc_pg
SELECT id, v::vector, v::halfvec, v::vector::sparsevec FROM "Worker points";
DO $$
DECLARE
    col name;
BEGIN
    FOREACH col IN ARRAY ARRAY['v','h','s'] LOOP
        IF (SELECT count(*) FROM vexec_cluster.kmeans('vxc_pg','id',col,2,distributed=>true)
            WHERE cluster_id = id%2 AND distance = abs(id%7 - 3)) <> 1400 THEN
            RAISE EXCEPTION 'distributed pgvector mismatch on column %', col;
        END IF;
    END LOOP;
END
$$;
\endif
ROLLBACK;
