-- SPDX-License-Identifier: Apache-2.0
-- psql -X -v device=NVIDIA -v rows=2048 -v dims=64 -v runs=3 -f bench/vulkan.sql
\set ON_ERROR_STOP on
\if :{?device}
\else
\set device ''
\endif
\if :{?rows}
\else
\set rows 2048
\endif
\if :{?dims}
\else
\set dims 64
\endif
\if :{?runs}
\else
\set runs 3
\endif
BEGIN;
SET LOCAL vexec_cluster.vulkan_device = :'device';
SET LOCAL vexec_cluster.vulkan_trace = off;
SET LOCAL vexec_cluster.vulkan_force_medoids = on;
SELECT * FROM vexec_cluster.hdbscan_vulkan_capabilities();
CREATE TEMP TABLE bench_points AS
SELECT i AS id,
       ARRAY(SELECT (100*(i%4)+sin(i*0.011+j*0.09))::real FROM generate_series(1,:dims) j) AS v
FROM generate_series(1,:rows) i;
CREATE TEMP TABLE timings AS SELECT 0 AS run, p.* FROM vexec_cluster.hdbscan_last_profile() p WITH NO DATA;
CREATE TEMP TABLE lloyd(run int, backend text, compute_precision text, elapsed_ms double precision);
SELECT set_config('bench.runs', (:'runs'::int)::text, true);
DO $$
DECLARE
    mode text;
    prec text;
    t timestamptz;
    rounds int := current_setting('bench.runs')::int;
    fp64 boolean;
BEGIN
    IF rounds < 1 THEN RAISE EXCEPTION 'runs must be positive'; END IF;
    SELECT shader_float64 INTO STRICT fp64 FROM vexec_cluster.hdbscan_vulkan_capabilities();
    FOREACH mode IN ARRAY ARRAY['cpu','vulkan'] LOOP
        -- Exclude one warmup per mode and precision from both reports.
        FOR i IN 0..rounds LOOP
            PERFORM * FROM vexec_cluster.hdbscan_with_medoids('bench_points','id','v',8,5,mode);
            INSERT INTO timings SELECT i,p.* FROM vexec_cluster.hdbscan_last_profile() p;
        END LOOP;
        FOREACH prec IN ARRAY ARRAY['fp32','fp64'] LOOP
            CONTINUE WHEN mode='vulkan' AND prec='fp64' AND NOT fp64;
            FOR i IN 0..rounds LOOP
                t := clock_timestamp();
                PERFORM * FROM vexec_cluster.kmeans('bench_points','id','v',4,
                                                   backend=>mode, compute_precision=>prec);
                INSERT INTO lloyd VALUES (i,mode,prec,1000*extract(epoch FROM clock_timestamp()-t));
            END LOOP;
        END LOOP;
    END LOOP;
END
$$;
-- Wall-clock stage times include transfers, synchronous dispatch and CPU work.
SELECT device, n_rows, dimensions, core_backend, mst_backend, medoid_backend,
       round(avg(core_ms)::numeric,3) AS core_ms, round(avg(mst_ms)::numeric,3) AS mst_ms,
       round(avg(selection_ms)::numeric,3) AS selection_ms,
       round(avg(medoid_ms)::numeric,3) AS medoid_ms, round(avg(total_ms)::numeric,3) AS total_ms
FROM timings WHERE run>0 GROUP BY 1,2,3,4,5,6 ORDER BY device;
-- K-means end-to-end time includes the SQL scan and result materialization.
SELECT backend, compute_precision, round(avg(elapsed_ms)::numeric,3) AS elapsed_ms
FROM lloyd WHERE run>0 GROUP BY 1,2 ORDER BY 1,2;
ROLLBACK;
