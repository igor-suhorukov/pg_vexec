/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
-- An update with unchanged index attributes retains the index entries
-- pointing to the first version of its row chain.
ALTER TABLE vexec_duckdb.deleted ADD COLUMN hot boolean NOT NULL DEFAULT false;
ALTER TABLE vexec_duckdb.deleted_unlogged ADD COLUMN hot boolean NOT NULL DEFAULT false;
