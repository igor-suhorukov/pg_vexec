-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.14'" to load this file. \quit

CREATE FUNCTION vexec_matview.register_immediate(regclass, name) RETURNS void
AS 'MODULE_PATHNAME', 'vexec_matview_register_immediate'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;

-- Only the internal triggers created at registration may enter the
-- maintenance routine. Stored queries and index expressions run as the
-- materialized view owner.
CREATE FUNCTION vexec_matview.maintain() RETURNS trigger
AS 'MODULE_PATHNAME', 'vexec_matview_invalidate'
LANGUAGE C SECURITY DEFINER SET search_path = pg_catalog, pg_temp;
REVOKE ALL ON FUNCTION vexec_matview.register_immediate(regclass,name),
    vexec_matview.maintain() FROM PUBLIC;
