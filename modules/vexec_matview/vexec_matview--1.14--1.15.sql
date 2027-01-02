-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.15'" to load this file. \quit

-- Export only stable names and policy arguments. Registration must
-- establish a new, verified baseline in the destination database.
CREATE FUNCTION vexec_matview.registration_commands()
RETURNS SETOF text LANGUAGE sql STABLE SET search_path = pg_catalog, pg_temp
BEGIN ATOMIC
    WITH local_views AS (
        SELECT DISTINCT ON (r.mv) r.mv, a.attname, t.tgnargs=1 AS immediate
        FROM vexec_matview.registry r
        JOIN pg_trigger t ON t.oid=r.watch
        LEFT JOIN pg_attribute a ON a.attrelid=r.source AND a.attnum=r.key_attnum
        ORDER BY r.mv, r.key_attnum NULLS LAST, r.source
    ), registrations AS (
        SELECT l.mv,
            CASE WHEN l.immediate THEN 'register_immediate'
                 WHEN l.attname IS NOT NULL THEN 'register_incremental'
                 ELSE 'register' END AS fn,
            CASE WHEN l.attname IS NULL THEN '' ELSE format(', %L',l.attname) END AS args
        FROM local_views l
        UNION ALL
        SELECT e.mv,
            CASE WHEN a.attname IS NOT NULL THEN 'register_external_incremental'
                 ELSE 'register_external' END,
            format(', %L',e.provider) ||
            CASE WHEN e.provider='ttl' THEN format(', max_age => %L::interval',e.max_age_us || ' microseconds')
                 WHEN e.provider='remote_version' THEN
                     format(', version_relation => %L',format('%I.%I',vn.nspname,vc.relname))
                 WHEN a.attname IS NOT NULL THEN format(', %L',a.attname)
                 ELSE '' END
        FROM vexec_matview.external_sources e
        LEFT JOIN vexec_matview.external_keys k ON k.mv=e.mv
        LEFT JOIN pg_attribute a ON a.attrelid=e.source AND a.attnum=k.key_attnum
        LEFT JOIN pg_class vc ON vc.oid=e.version_relation
        LEFT JOIN pg_namespace vn ON vn.oid=vc.relnamespace
    )
    SELECT format('SELECT vexec_matview.%I(%L%s);',r.fn,format('%I.%I',n.nspname,c.relname),r.args)
    FROM registrations r JOIN pg_class c ON c.oid=r.mv
    JOIN pg_namespace n ON n.oid=c.relnamespace
    ORDER BY n.nspname,c.relname;
END;
REVOKE ALL ON FUNCTION vexec_matview.registration_commands() FROM PUBLIC;

-- Old row triggers also cannot capture virtual key values. Require a new
-- baseline before reusing a view that might have missed these changes.
UPDATE vexec_matview.registry r SET source_file=0
FROM pg_attribute a
WHERE a.attrelid=r.source AND a.attnum=r.key_attnum AND a.attgenerated='v';
