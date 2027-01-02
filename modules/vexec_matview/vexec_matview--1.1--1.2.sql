-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.2'" to load this file. \quit

ALTER TABLE vexec_matview.registry DROP CONSTRAINT registry_pkey,
    ADD PRIMARY KEY (mv, source);

CREATE OR REPLACE VIEW vexec_matview.status AS
SELECT r.mv::regclass AS matview, r.source::regclass AS source,
       bool_and(m.relispopulated AND NOT s.relrowsecurity AND NOT s.relhassubclass
       AND s.relpersistence = 'p' AND t.tgenabled = 'A'
       AND t.xmin = r.watch_xmin AND t.ctid = r.watch_tid
       AND r.source_file = pg_relation_filenode(r.source)
       AND r.mv_file = pg_relation_filenode(r.mv)
       AND NOT EXISTS (SELECT FROM vexec_matview.changes c WHERE c.watch = r.watch)
       ) OVER (PARTITION BY r.mv) AS fresh
FROM vexec_matview.registry r
JOIN pg_catalog.pg_class m ON m.oid = r.mv
JOIN pg_catalog.pg_class s ON s.oid = r.source
JOIN pg_catalog.pg_trigger t ON t.oid = r.watch;
