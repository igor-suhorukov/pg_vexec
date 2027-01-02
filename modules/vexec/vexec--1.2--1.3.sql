-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE FUNCTION vector_function(internal) RETURNS internal
AS 'MODULE_PATHNAME', 'vexec_vector_function'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
