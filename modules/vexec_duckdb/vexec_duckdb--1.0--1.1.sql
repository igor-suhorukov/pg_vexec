/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
ALTER TABLE vexec_duckdb.files ADD COLUMN backend integer NOT NULL DEFAULT -1;
ALTER TABLE vexec_duckdb.files DROP CONSTRAINT files_pkey;
ALTER TABLE vexec_duckdb.files ADD PRIMARY KEY (spc, filenumber, backend, first_row);

CREATE TABLE vexec_duckdb.deleted (
    spc oid NOT NULL,
    filenumber oid NOT NULL,
    rowid bigint NOT NULL,
    successor bigint NOT NULL,
    backend integer NOT NULL DEFAULT -1,
    PRIMARY KEY (spc, filenumber, backend, rowid)
) USING heap;
REVOKE ALL ON vexec_duckdb.deleted FROM PUBLIC;
