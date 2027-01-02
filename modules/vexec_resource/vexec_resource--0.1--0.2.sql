-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_resource UPDATE TO '0.2'" to load this file. \quit

CREATE FUNCTION vexec_resource.memory()
RETURNS TABLE (pool text, limit_bytes bigint, reserved_bytes bigint, live_bytes bigint,
               peak_bytes bigint, denied bigint, batch_bytes bigint, arena_bytes bigint,
               parquet_bytes bigint, duckdb_bytes bigint, ml_bytes bigint)
AS 'MODULE_PATHNAME', 'vexec_resource_memory'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

REVOKE ALL ON FUNCTION vexec_resource.memory() FROM PUBLIC;
GRANT EXECUTE ON FUNCTION vexec_resource.memory() TO pg_monitor;
