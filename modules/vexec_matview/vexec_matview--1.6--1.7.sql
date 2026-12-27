-- SPDX-License-Identifier: Apache-2.0
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.7'" to load this file. \quit

CREATE FUNCTION vexec_matview.destination(regclass) RETURNS text
AS 'MODULE_PATHNAME', 'vexec_matview_destination_name'
LANGUAGE C STABLE STRICT SET search_path = pg_catalog, pg_temp;
