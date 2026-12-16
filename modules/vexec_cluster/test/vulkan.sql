-- SPDX-License-Identifier: Apache-2.0
-- psql -v device=AMD, -v device=NVIDIA or -v device=llvmpipe
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL statement_timeout = '60s';
SET LOCAL vexec_cluster.vulkan_device = :'device';
SET LOCAL vexec_cluster.vulkan_trace = on;
SELECT index, name, device_type, int64_atomics, coopmat, selected
FROM vexec_cluster.hdbscan_vulkan_devices();
SELECT vexec_cluster.hdbscan_gpu_info();

CREATE TEMP TABLE vxc_gpu_samples AS
SELECT i AS id, i/6 AS label, ARRAY[100*(i/6),i%6]::real[] AS v
FROM generate_series(11,0,-1) i;
DO $$
DECLARE
    chosen integer;
    kind text;
    ids bigint[];
    quality double precision;
    members vexec_cluster.hdbscan_member[];
    opts vexec_cluster.hdbscan_config := vexec_cluster.hdbscan_options(3,2,'vulkan');
BEGIN
    SELECT index INTO STRICT chosen FROM vexec_cluster.hdbscan_vulkan_devices() WHERE selected;
    IF vexec_cluster.hdbscan_backend() <> 'vulkan' THEN
        RAISE EXCEPTION 'explicitly selected Vulkan device unavailable';
    END IF;
    -- Exercise the instance lifetime separately from the pipeline cache.
    -- Some NVIDIA drivers disappeared after ten loader reinitializations.
    PERFORM vexec_cluster.hdbscan_vulkan_release();
    FOR i IN 1..15 LOOP
        IF NOT EXISTS (SELECT FROM vexec_cluster.hdbscan_vulkan_devices()
                       WHERE index = chosen AND selected) THEN
            RAISE EXCEPTION 'lost Vulkan device % on enumeration %', chosen, i;
        END IF;
    END LOOP;
    FOREACH kind IN ARRAY ARRAY['euclidean','sqeuclidean','l1','cosine'] LOOP
        IF (SELECT count(*) FROM
                vexec_cluster.hdbscan_with_medoids('vxc_gpu_samples','id','v',3,2,'cpu',metric=>kind) c
                JOIN vexec_cluster.hdbscan_with_medoids('vxc_gpu_samples','id','v',3,2,'vulkan',metric=>kind) g
                USING(id,cluster_id,is_medoid)
                WHERE abs(c.probability-g.probability) < 0.0001) <> 12 THEN
            RAISE EXCEPTION 'CPU/Vulkan mismatch for %', kind;
        END IF;
    END LOOP;
    SELECT array_agg(medoid_id ORDER BY medoid_id) INTO ids
    FROM vexec_cluster.hdbscan_medoids('vxc_gpu_samples','id','v',3,2,'vulkan',chosen::text)
    WHERE embedding = ARRAY[100*cluster_id,2]::real[];
    IF ids IS DISTINCT FROM ARRAY[2,8]::bigint[] THEN RAISE EXCEPTION 'medoids %', ids; END IF;
    SELECT vexec_cluster.hdbscan_agg(id,v,opts),
           vexec_cluster.hdbscan_relative_validity_agg(label,v,opts)
      INTO members, quality FROM vxc_gpu_samples;
    IF quality IS NULL OR abs(quality-0.98)>0.0001 OR
       (SELECT array_agg(id ORDER BY id) FROM unnest(members) WHERE is_medoid)
       IS DISTINCT FROM ids THEN RAISE EXCEPTION 'Vulkan aggregate mismatch'; END IF;
    quality := vexec_cluster.hdbscan_relative_validity('vxc_gpu_samples','label','v',2,'vulkan');
    IF quality IS NULL OR abs(quality-0.98) > 0.0001 THEN RAISE EXCEPTION 'score %', quality; END IF;
END
$$;
CREATE TEMP TABLE vxc_precision AS
SELECT i id, ARRAY[16777216+i]::double precision[] v FROM generate_series(0,1) i;
DO $$
BEGIN
    IF (SELECT shader_float64 FROM vexec_cluster.hdbscan_vulkan_capabilities()) AND
       (SELECT count(*) FROM vexec_cluster.kmeans('vxc_precision','id','v',2,
          backend=>'gpu',compute_precision=>'fp64') WHERE id=cluster_id AND distance=0) <> 2 THEN
        RAISE EXCEPTION 'FP64 lost precision';
    END IF;
END
$$;
SET LOCAL vexec_cluster.vulkan_force_medoids = on;
SET LOCAL vexec_cluster.vulkan_expanded = on;
SELECT * FROM vexec_cluster.hdbscan_medoids('vxc_gpu_samples','id','v',3,2,'auto');
SET LOCAL vexec_cluster.vulkan_expanded = off;
SET LOCAL vexec_cluster.vulkan_coopmat = on;
SELECT * FROM vexec_cluster.hdbscan_medoids('vxc_gpu_samples','id','v',3,2,'vulkan');
-- FP16 inputs with FP32 accumulation when supported, FP32 otherwise.
DO $$
BEGIN
    IF (SELECT count(*) FROM vexec_cluster.kmeans('vxc_gpu_samples','id','v',2,backend=>'vulkan')
        WHERE cluster_id = id/6 AND distance = abs(id%6 - 2.5)) <> 12 THEN
        RAISE EXCEPTION 'K-means cooperative matrix mismatch';
    END IF;
END
$$;
ROLLBACK;
