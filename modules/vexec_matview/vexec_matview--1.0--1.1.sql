-- SPDX-License-Identifier: Apache-2.0
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.1'" to load this file. \quit

CREATE FUNCTION vexec_matview.finish_variance(numeric, numeric, numeric, boolean, boolean)
RETURNS numeric AS 'MODULE_PATHNAME', 'vexec_matview_finish_variance'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
