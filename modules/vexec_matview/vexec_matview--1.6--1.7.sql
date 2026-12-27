-- SPDX-License-Identifier: Apache-2.0
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.7'" to load this file. \quit

CREATE FUNCTION vexec_matview.destination(regclass) RETURNS text
AS 'MODULE_PATHNAME', 'vexec_matview_destination_name'
LANGUAGE C STABLE STRICT SET search_path = pg_catalog, pg_temp;

CREATE FUNCTION vexec_matview.refresh_destination(regclass) RETURNS bigint
AS 'MODULE_PATHNAME', 'vexec_matview_refresh_destination'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;
REVOKE ALL ON FUNCTION vexec_matview.refresh_destination(regclass) FROM PUBLIC;
