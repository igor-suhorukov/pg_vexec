-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_resource UPDATE TO '0.3'" to load this file. \quit

CREATE FUNCTION vexec_resource.spills()
RETURNS TABLE (pool text, external_sorts bigint, aggregate_files bigint,
               join_files bigint, window_files bigint, window_stores bigint)
AS 'MODULE_PATHNAME', 'vexec_resource_spills'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

REVOKE ALL ON FUNCTION vexec_resource.spills() FROM PUBLIC;
GRANT EXECUTE ON FUNCTION vexec_resource.spills() TO pg_monitor;
