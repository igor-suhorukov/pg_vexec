-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "CREATE EXTENSION vexec_resource" to load this file. \quit

CREATE FUNCTION vexec_resource.status()
RETURNS TABLE (pool text, slots integer, active integer, waiting integer,
               rejected bigint, completed bigint, failed bigint, ipc_bytes bigint)
AS 'MODULE_PATHNAME', 'vexec_resource_status'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

REVOKE ALL ON FUNCTION vexec_resource.status() FROM PUBLIC;
GRANT USAGE ON SCHEMA vexec_resource TO pg_monitor;
GRANT EXECUTE ON FUNCTION vexec_resource.status() TO pg_monitor;
