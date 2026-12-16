-- SPDX-License-Identifier: Apache-2.0
-- Aggregate options are a single value so named defaults work in GROUP BY.
CREATE TYPE hdbscan_config AS (
    min_cluster_size integer, min_samples integer, backend text, device text, metric text,
    alpha double precision, cluster_selection_epsilon double precision,
    cluster_selection_method text, allow_single_cluster boolean,
    max_cluster_size integer, max_cluster_size_fraction double precision
);
CREATE FUNCTION hdbscan_options(
    min_cluster_size integer DEFAULT 5, min_samples integer DEFAULT -1,
    backend text DEFAULT 'auto', device text DEFAULT '',
    metric text DEFAULT 'euclidean', alpha double precision DEFAULT 1,
    cluster_selection_epsilon double precision DEFAULT 0,
    cluster_selection_method text DEFAULT 'eom', allow_single_cluster boolean DEFAULT false,
    max_cluster_size integer DEFAULT 0, max_cluster_size_fraction double precision DEFAULT 0)
RETURNS hdbscan_config LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
AS 'SELECT $1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11';

CREATE TYPE hdbscan_member AS (
    id bigint, cluster_id integer, probability real, is_medoid boolean
);
CREATE FUNCTION _hdbscan_add(internal, bigint, anyelement) RETURNS internal
AS 'MODULE_PATHNAME', 'vxc_hdbscan_add' LANGUAGE C PARALLEL UNSAFE;
CREATE FUNCTION _hdbscan_add(internal, bigint, anyelement, hdbscan_config) RETURNS internal
AS 'MODULE_PATHNAME', 'vxc_hdbscan_add' LANGUAGE C PARALLEL UNSAFE;
CREATE FUNCTION _validity_add(internal, bigint, anyelement) RETURNS internal
AS 'MODULE_PATHNAME', 'vxc_validity_add' LANGUAGE C PARALLEL UNSAFE;
CREATE FUNCTION _validity_add(internal, bigint, anyelement, hdbscan_config) RETURNS internal
AS 'MODULE_PATHNAME', 'vxc_validity_add' LANGUAGE C PARALLEL UNSAFE;
CREATE FUNCTION _hdbscan_final(internal) RETURNS hdbscan_member[]
AS 'MODULE_PATHNAME', 'vxc_hdbscan_final' LANGUAGE C STRICT PARALLEL UNSAFE;
CREATE FUNCTION _validity_final(internal) RETURNS double precision
AS 'MODULE_PATHNAME', 'vxc_validity_final' LANGUAGE C STRICT PARALLEL UNSAFE;
CREATE AGGREGATE hdbscan_agg(bigint, anyelement)
    (SFUNC = _hdbscan_add, STYPE = internal, FINALFUNC = _hdbscan_final);
CREATE AGGREGATE hdbscan_agg(bigint, anyelement, hdbscan_config)
    (SFUNC = _hdbscan_add, STYPE = internal, FINALFUNC = _hdbscan_final);
CREATE AGGREGATE hdbscan_relative_validity_agg(bigint, anyelement)
    (SFUNC = _validity_add, STYPE = internal, FINALFUNC = _validity_final);
CREATE AGGREGATE hdbscan_relative_validity_agg(bigint, anyelement, hdbscan_config)
    (SFUNC = _validity_add, STYPE = internal, FINALFUNC = _validity_final);

CREATE FUNCTION hdbscan_vulkan_capabilities(device text DEFAULT '')
RETURNS TABLE(name text, actual_subgroup integer, max_workgroup_invocations integer,
              max_workgroup_count_x bigint, device_local_bytes bigint,
              host_visible_device_local_bytes bigint, shader_float64 boolean,
              coopmat_usable boolean, coopmat_shapes text[])
AS 'MODULE_PATHNAME', 'vxc_capabilities' LANGUAGE C STRICT PARALLEL UNSAFE;

CREATE FUNCTION hdbscan_vulkan_support(
    n_rows integer, dimensions integer, min_samples integer DEFAULT 5,
    metric text DEFAULT 'euclidean', alpha double precision DEFAULT 1, device text DEFAULT '',
    medoid_rows integer DEFAULT -1, medoid_pairs bigint DEFAULT -1)
RETURNS TABLE(core_distances boolean, mst boolean, medoids boolean, coopmat boolean)
AS 'MODULE_PATHNAME', 'vxc_support' LANGUAGE C STRICT PARALLEL UNSAFE;

CREATE FUNCTION hdbscan_last_profile()
RETURNS TABLE(n_rows integer, dimensions integer, device text,
              core_backend text, mst_backend text, medoid_backend text,
              core_ms double precision, mst_ms double precision, selection_ms double precision,
              medoid_ms double precision, total_ms double precision)
AS 'MODULE_PATHNAME', 'vxc_last_profile' LANGUAGE C VOLATILE PARALLEL UNSAFE;

ALTER FUNCTION kmeans(regclass, name, name, integer, integer, double precision, boolean)
    RENAME TO _kmeans_1_1;
CREATE FUNCTION kmeans(source regclass, id_column name, embedding_column name,
                       k integer, max_iterations integer DEFAULT 100,
                       tolerance double precision DEFAULT 0.0001,
                       distributed boolean DEFAULT false,
                       backend text DEFAULT 'cpu', device text DEFAULT '', compute_precision text DEFAULT 'fp32')
RETURNS TABLE(id bigint, cluster_id integer, distance double precision)
AS 'MODULE_PATHNAME', 'vxc_kmeans' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;

DO $install$
BEGIN
    IF EXISTS (SELECT FROM pg_catalog.pg_extension WHERE extname = 'gp_core') THEN
        CREATE FUNCTION _kmeans_step(source text, id_column name, embedding_column name,
                                      phase text, centers double precision[], backend text, device text, compute_precision text, coopmat boolean)
        RETURNS TABLE(segment_id integer, cluster_id integer, row_id bigint,
                      point_count bigint, coordinates double precision[], distance double precision)
        AS 'MODULE_PATHNAME', 'vxc_kmeans_step' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;
        SECURITY LABEL FOR gp ON FUNCTION _kmeans_step(text, name, name, text, double precision[], text, text, text, boolean)
            IS 'execute_on=all_segments';
    END IF;
END
$install$;
