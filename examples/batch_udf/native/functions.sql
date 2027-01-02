-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE FUNCTION bit_counts(integer[]) RETURNS integer[]
AS '$libdir/vexec_bits', 'bit_counts'
LANGUAGE C STRICT STABLE PARALLEL RESTRICTED;

CREATE FUNCTION count_bits(x integer) RETURNS integer
LANGUAGE SQL STABLE PARALLEL RESTRICTED
RETURN vexec.batch_value(bit_counts(ARRAY[x]));

-- Optional native SFUNC overload for vexec 1.2. The aggregate has ordinary
-- PostgreSQL state, combine and parallel definitions.
CREATE FUNCTION bit_total_step(bigint, integer) RETURNS bigint
AS '$libdir/vexec_bits', 'bit_total_step'
LANGUAGE C STABLE STRICT PARALLEL RESTRICTED SUPPORT vexec.batch_aggregate;

CREATE FUNCTION bit_total_step(bigint, integer[]) RETURNS bigint
AS '$libdir/vexec_bits', 'bit_total_batch'
LANGUAGE C STABLE STRICT PARALLEL RESTRICTED;

CREATE AGGREGATE bit_total(integer)
(SFUNC = bit_total_step, STYPE = bigint, INITCOND = '0',
 COMBINEFUNC = int8pl, PARALLEL = RESTRICTED);
