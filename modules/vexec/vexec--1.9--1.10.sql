-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2027 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec UPDATE TO '1.10'" to load this file. \quit

CREATE FUNCTION about(OUT project text, OUT version text, OUT author text,
                      OUT homepage text, OUT license text)
RETURNS record
AS 'MODULE_PATHNAME', 'vexec_about'
LANGUAGE C STABLE PARALLEL SAFE;

COMMENT ON FUNCTION about() IS 'Project, loaded library version, author, homepage and license of pg_vexec';

-- PostgreSQL copies the control file comment only at CREATE EXTENSION.
-- Replace the old default on upgrade, preserving local descriptions.
DO $$
BEGIN
    IF (SELECT pg_catalog.obj_description(oid, 'pg_extension')
        FROM pg_catalog.pg_extension WHERE extname = 'vexec')
        = 'A vectorized planner and executor, on the hooks PostgreSQL 19 has' THEN
        COMMENT ON EXTENSION vexec IS 'pg_vexec by Igor Suhorukov, a vectorized planner and executor for PostgreSQL 19';
    END IF;
END
$$;
