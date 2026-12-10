-- SPDX-License-Identifier: Apache-2.0
CREATE FUNCTION bit_total_distinct_window(integer) RETURNS bigint
AS '$libdir/vexec_bits', 'vector_bit_distinct_window'
LANGUAGE C WINDOW STABLE PARALLEL RESTRICTED;
