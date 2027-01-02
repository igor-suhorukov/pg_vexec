-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE FUNCTION window_aggregate(anyelement, regprocedure, boolean, integer[], boolean, VARIADIC "any")
RETURNS anyelement AS 'MODULE_PATHNAME', 'vexec_window_aggregate'
LANGUAGE C WINDOW VOLATILE PARALLEL UNSAFE;
