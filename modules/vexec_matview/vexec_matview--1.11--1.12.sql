-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.12'" to load this file. \quit

-- Existing registrations keep their row trigger. A new heap registration
-- uses capture for UPDATE and one additional trigger for each other event.
ALTER TABLE vexec_matview.registry
    ADD COLUMN capture_insert oid,
    ADD COLUMN insert_xmin xid,
    ADD COLUMN insert_tid tid,
    ADD COLUMN capture_delete oid,
    ADD COLUMN delete_xmin xid,
    ADD COLUMN delete_tid tid;
