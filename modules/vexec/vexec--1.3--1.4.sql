-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE FUNCTION count_distinct(anyelement) RETURNS bigint
AS 'MODULE_PATHNAME', 'vexec_window_count_distinct' LANGUAGE C WINDOW STABLE PARALLEL SAFE;
CREATE FUNCTION array_agg_by(anynonarray, "any") RETURNS anyarray
AS 'MODULE_PATHNAME', 'vexec_window_array_by' LANGUAGE C WINDOW STABLE PARALLEL SAFE;
CREATE FUNCTION array_agg_distinct(anynonarray) RETURNS anyarray
AS 'MODULE_PATHNAME', 'vexec_window_array_distinct' LANGUAGE C WINDOW STABLE PARALLEL SAFE;
