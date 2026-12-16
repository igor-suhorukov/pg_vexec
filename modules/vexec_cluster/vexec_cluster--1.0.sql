-- SPDX-License-Identifier: Apache-2.0
\echo Use "CREATE EXTENSION vexec_cluster" to load this file. \quit

CREATE FUNCTION hdbscan(source regclass, id_column name, embedding_column name,
                        min_cluster_size integer DEFAULT 5, min_samples integer DEFAULT -1)
RETURNS TABLE(id bigint, cluster_id integer, probability real)
AS 'MODULE_PATHNAME', 'vxc_hdbscan' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;

CREATE FUNCTION kmeans(source regclass, id_column name, embedding_column name,
                       k integer, max_iterations integer DEFAULT 100,
                       tolerance double precision DEFAULT 0.0001,
                       distributed boolean DEFAULT false)
RETURNS TABLE(id bigint, cluster_id integer, distance double precision)
AS 'MODULE_PATHNAME', 'vxc_kmeans' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;

-- The port implements EXECUTE ON ALL SEGMENTS with this security label.
-- Keep the worker and the port-specific DDL out of vanilla installations.
DO $install$
BEGIN
    IF EXISTS (SELECT FROM pg_catalog.pg_extension WHERE extname = 'gp_core') THEN
        CREATE FUNCTION _kmeans_step(source text, id_column name, embedding_column name,
                                      phase text, centers double precision[])
        RETURNS TABLE(segment_id integer, cluster_id integer, row_id bigint,
                      point_count bigint, coordinates double precision[], distance double precision)
        AS 'MODULE_PATHNAME', 'vxc_kmeans_step' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;
        SECURITY LABEL FOR gp ON FUNCTION _kmeans_step(text, name, name, text, double precision[])
            IS 'execute_on=all_segments';
    END IF;
END
$install$;
