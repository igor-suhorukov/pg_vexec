-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.10'" to load this file. \quit

-- Trusted adapters supply a relation with the complete new contents of
-- each affected bucket. The cursor supplies one bigint hash per row.
CREATE FUNCTION vexec_matview.replace_group_set(
    target regclass, replacement regclass, group_columns text[], dirty refcursor,
    OUT removed bigint, OUT added bigint) RETURNS record
AS 'MODULE_PATHNAME', 'vexec_matview_replace_group_set'
LANGUAGE C VOLATILE STRICT PARALLEL UNSAFE SET search_path = pg_catalog, pg_temp;
REVOKE ALL ON FUNCTION vexec_matview.replace_group_set(regclass,regclass,text[],refcursor) FROM PUBLIC;
