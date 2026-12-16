-- SPDX-License-Identifier: Apache-2.0
-- Compare both sides of tile boundaries and a partial final workgroup.
-- Run in a fresh session with psql -v device=NVIDIA -f test/vulkan_matrix.sql
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL statement_timeout = '150s';
SET LOCAL vexec_cluster.vulkan_device = :'device';
SET LOCAL vexec_cluster.vulkan_coopmat = off;
SET LOCAL vexec_cluster.vulkan_expanded = off;
SET LOCAL vexec_cluster.vulkan_force_medoids = on;
CREATE TEMP TABLE matrix_points(id int, v real[]);
DO $$
DECLARE
    n int;
    d int;
    kind text;
    prec text;
    matches int;
    checked int := 0;
    caps record;
    stats record;
BEGIN
    SELECT * INTO STRICT caps FROM vexec_cluster.hdbscan_vulkan_capabilities();
    IF caps.actual_subgroup <= 0 OR caps.device_local_bytes <= 0 OR
       caps.max_workgroup_invocations <= 0 OR caps.host_visible_device_local_bytes < 0 THEN
        RAISE EXCEPTION 'invalid device limits';
    END IF;
    IF NOT EXISTS (SELECT FROM vexec_cluster.hdbscan_vulkan_support(128, 32, 33)
                   WHERE NOT core_distances AND NOT mst AND medoids) THEN
        RAISE EXCEPTION 'K3 should be independent of min_samples';
    END IF;
    FOREACH n IN ARRAY ARRAY[31,64,129] LOOP
        FOREACH d IN ARRAY ARRAY[3,16,65] LOOP
            TRUNCATE matrix_points;
            -- Two orthogonal groups with exactly representable coordinates.
            INSERT INTO matrix_points
            SELECT i, ARRAY(SELECT (CASE WHEN j = 1+i%2 THEN 200 ELSE 0 END +
                              CASE WHEN j=3 THEN i/2 ELSE 0 END)::real
                            FROM generate_series(1,d) j)
            FROM generate_series(n-1,0,-1) i;
            FOREACH kind IN ARRAY ARRAY['euclidean','sqeuclidean','l1','cosine'] LOOP
                SELECT count(*) INTO matches
                FROM vexec_cluster.hdbscan_with_medoids('matrix_points','id','v',4,3,'cpu',metric=>kind) c
                JOIN vexec_cluster.hdbscan_with_medoids('matrix_points','id','v',4,3,'vulkan',metric=>kind) g
                USING (id,cluster_id,is_medoid)
                WHERE abs(c.probability-g.probability)<0.0001;
                IF matches <> n THEN
                    RAISE EXCEPTION 'HDBSCAN % x % % matched %', n,d,kind,matches;
                END IF;
                checked := checked+1;
            END LOOP;
            FOREACH prec IN ARRAY ARRAY['fp32','fp64'] LOOP
                CONTINUE WHEN prec='fp64' AND NOT caps.shader_float64;
                SELECT count(*) INTO matches
                FROM vexec_cluster.kmeans('matrix_points','id','v',3,backend=>'cpu',compute_precision=>prec) c
                JOIN vexec_cluster.kmeans('matrix_points','id','v',3,backend=>'vulkan',compute_precision=>prec) g
                USING (id,cluster_id)
                WHERE abs(c.distance-g.distance)<0.00001;
                IF matches <> n THEN
                    RAISE EXCEPTION 'K-means % x % % matched %', n,d,prec,matches;
                END IF;
                checked := checked+1;
            END LOOP;
        END LOOP;
    END LOOP;
    SELECT count(*) INTO matches
    FROM vexec_cluster.hdbscan_medoids('matrix_points','id','v',8,33,'vulkan');
    SELECT * INTO STRICT stats FROM vexec_cluster.hdbscan_last_profile();
    IF matches<>2 OR stats.core_backend<>'cpu' OR stats.mst_backend<>'cpu' OR
       stats.medoid_backend<>'vulkan' OR stats.total_ms<=0 THEN
        RAISE EXCEPTION 'hybrid fit mismatch % %', matches,stats;
    END IF;
    RAISE NOTICE '% CPU/Vulkan comparisons and hybrid fit passed on %',checked,caps.name;
END
$$;
ROLLBACK;
