-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.6'" to load this file. \quit

-- Automatic result differencing requires no key or auxiliary catalog.
CREATE FUNCTION vexec_matview.register_external_incremental(
    matview regclass, freshness name) RETURNS void
AS 'MODULE_PATHNAME', 'vexec_matview_register_external_incremental'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;
REVOKE ALL ON FUNCTION vexec_matview.register_external_incremental(regclass,name) FROM PUBLIC;
