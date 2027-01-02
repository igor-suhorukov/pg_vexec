-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- The scalar form extracts the sole result of a one-row batch.
CREATE FUNCTION batch_value(anyarray) RETURNS anyelement
AS 'MODULE_PATHNAME', 'vexec_batch_value'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
