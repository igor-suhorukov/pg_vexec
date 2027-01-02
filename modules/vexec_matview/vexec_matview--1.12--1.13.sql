-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.13'" to load this file. \quit

ALTER TABLE vexec_matview.changes
    ADD COLUMN row_delta bigint,
    ADD COLUMN count_delta bigint,
    ADD COLUMN sum_delta numeric,
    ADD COLUMN added_min bigint,
    ADD COLUMN added_max bigint,
    ADD COLUMN removed_min bigint,
    ADD COLUMN removed_max bigint,
    ADD COLUMN distinct_value bigint;
