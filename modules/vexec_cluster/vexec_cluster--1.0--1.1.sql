-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Preserve references from existing views to the original CPU entry point.
ALTER FUNCTION hdbscan(regclass, name, name, integer, integer) RENAME TO _hdbscan_1_0;

CREATE FUNCTION hdbscan(
    source regclass, id_column name, embedding_column name,
    min_cluster_size integer DEFAULT 5, min_samples integer DEFAULT -1,
    backend text DEFAULT 'auto', device text DEFAULT '',
    metric text DEFAULT 'euclidean', alpha double precision DEFAULT 1,
    cluster_selection_epsilon double precision DEFAULT 0,
    cluster_selection_method text DEFAULT 'eom', allow_single_cluster boolean DEFAULT false,
    max_cluster_size integer DEFAULT 0, max_cluster_size_fraction double precision DEFAULT 0)
RETURNS TABLE(id bigint, cluster_id integer, probability real)
AS 'MODULE_PATHNAME', 'vxc_hdbscan' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;

CREATE FUNCTION hdbscan_with_medoids(
    source regclass, id_column name, embedding_column name,
    min_cluster_size integer DEFAULT 5, min_samples integer DEFAULT -1,
    backend text DEFAULT 'auto', device text DEFAULT '',
    metric text DEFAULT 'euclidean', alpha double precision DEFAULT 1,
    cluster_selection_epsilon double precision DEFAULT 0,
    cluster_selection_method text DEFAULT 'eom', allow_single_cluster boolean DEFAULT false,
    max_cluster_size integer DEFAULT 0, max_cluster_size_fraction double precision DEFAULT 0)
RETURNS TABLE(id bigint, cluster_id integer, probability real, is_medoid boolean)
AS 'MODULE_PATHNAME', 'vxc_hdbscan_with_medoids' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;

CREATE FUNCTION hdbscan_medoids(
    source regclass, id_column name, embedding_column name,
    min_cluster_size integer DEFAULT 5, min_samples integer DEFAULT -1,
    backend text DEFAULT 'auto', device text DEFAULT '',
    metric text DEFAULT 'euclidean', alpha double precision DEFAULT 1,
    cluster_selection_epsilon double precision DEFAULT 0,
    cluster_selection_method text DEFAULT 'eom', allow_single_cluster boolean DEFAULT false,
    max_cluster_size integer DEFAULT 0, max_cluster_size_fraction double precision DEFAULT 0)
RETURNS TABLE(cluster_id integer, medoid_id bigint, embedding real[])
AS 'MODULE_PATHNAME', 'vxc_hdbscan_medoids' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;

CREATE FUNCTION hdbscan_relative_validity(
    source regclass, label_column name, embedding_column name, min_samples integer DEFAULT 5,
    backend text DEFAULT 'auto', device text DEFAULT '',
    metric text DEFAULT 'euclidean', alpha double precision DEFAULT 1)
RETURNS double precision
AS 'MODULE_PATHNAME', 'vxc_hdbscan_relative_validity' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;

CREATE FUNCTION hdbscan_vulkan_devices(device text DEFAULT '')
RETURNS TABLE(index integer, name text, driver text, device_type text, subgroup_size integer,
              max_shared_memory bigint, max_storage_buffer bigint, int64_atomics boolean,
              coopmat boolean, selected boolean)
AS 'MODULE_PATHNAME', 'vxc_hdbscan_vulkan_devices' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;

CREATE FUNCTION hdbscan_gpu_info(device text DEFAULT '') RETURNS text
AS 'MODULE_PATHNAME', 'vxc_hdbscan_gpu_info' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;

CREATE FUNCTION hdbscan_backend(device text DEFAULT '') RETURNS text
AS 'MODULE_PATHNAME', 'vxc_hdbscan_backend' LANGUAGE C STABLE STRICT PARALLEL UNSAFE;

CREATE FUNCTION hdbscan_vulkan_release() RETURNS void
AS 'MODULE_PATHNAME', 'vxc_hdbscan_vulkan_release' LANGUAGE C VOLATILE PARALLEL UNSAFE;
