-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.11'" to load this file. \quit

-- A maintenance key can cover many output rows. Never infer uniqueness
-- from the key alone. Callers can review and execute the returned DDL.
CREATE FUNCTION vexec_matview.index_advice(matview regclass)
RETURNS SETOF text LANGUAGE sql STABLE STRICT SET search_path = pg_catalog, pg_temp
BEGIN ATOMIC
    SELECT format('CREATE INDEX ON %I.%I (%I)', n.nspname, c.relname, a.attname)
    FROM vexec_matview.registry r
    CROSS JOIN LATERAL (VALUES (r.source, r.key_attnum), (r.mv, r.output_attnum)) k(rel, att)
    JOIN pg_class c ON c.oid=k.rel
    JOIN pg_namespace n ON n.oid=c.relnamespace
    JOIN pg_attribute a ON a.attrelid=k.rel AND a.attnum=k.att AND NOT a.attisdropped
    WHERE r.mv=matview AND c.relam=(SELECT oid FROM pg_am WHERE amname='heap')
      AND NOT EXISTS (
          SELECT FROM pg_index i JOIN pg_class x ON x.oid=i.indexrelid
          JOIN pg_am am ON am.oid=x.relam
          WHERE i.indrelid=k.rel AND i.indkey[0]=k.att AND i.indisvalid
            AND i.indpred IS NULL AND am.amname='btree')
    ORDER BY k.rel;
END;
REVOKE ALL ON FUNCTION vexec_matview.index_advice(regclass) FROM PUBLIC;
