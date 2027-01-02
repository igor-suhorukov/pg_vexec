-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_resource UPDATE TO '0.4'" to load this file. \quit

CREATE FUNCTION vexec_resource.cgroups()
RETURNS TABLE (pool text, controllers text, cpu_throttled bigint, memory_current bigint,
               memory_high_events bigint, oom_kills bigint)
AS 'MODULE_PATHNAME', 'vexec_resource_cgroups'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

REVOKE ALL ON FUNCTION vexec_resource.cgroups() FROM PUBLIC;
GRANT EXECUTE ON FUNCTION vexec_resource.cgroups() TO pg_monitor;
