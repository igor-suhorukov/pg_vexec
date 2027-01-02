-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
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
