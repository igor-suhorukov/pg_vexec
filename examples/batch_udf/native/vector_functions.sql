-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE FUNCTION count_bits_vector(integer) RETURNS integer
AS '$libdir/vexec_bits', 'vector_bit_count'
LANGUAGE C STABLE STRICT PARALLEL RESTRICTED SUPPORT vexec.vector_function;

CREATE FUNCTION bit_total_vector_step(bigint, integer) RETURNS bigint
AS '$libdir/vexec_bits', 'vector_bit_step'
LANGUAGE C STABLE STRICT PARALLEL RESTRICTED SUPPORT vexec.vector_function;

CREATE AGGREGATE bit_total_vector(integer)
(SFUNC = bit_total_vector_step, STYPE = bigint, INITCOND = '0',
 COMBINEFUNC = int8pl, PARALLEL = RESTRICTED);
