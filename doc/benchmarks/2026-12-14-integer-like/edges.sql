-- SPDX-License-Identifier: Apache-2.0
-- Exercise every decimal width on powers of ten, their neighbours and
-- reproducible full-width signed values. Compare row IDs, including NULLs.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL max_parallel_workers_per_gather=0;
CREATE TEMP TABLE decimal_edges AS
WITH nums(x) AS (
  SELECT hashint8extended(i,1949) FROM generate_series(1,4096) i
  UNION ALL SELECT (s*power(10::numeric,k)+d)::bigint
    FROM generate_series(0,18) k, generate_series(-2,2) d, (VALUES (-1),(1)) signs(s)
  UNION ALL VALUES (NULL::bigint),('-9223372036854775808'::bigint),
    ('9223372036854775807'::bigint),(-2147483648),(2147483647),(-32768),(32767)
)
SELECT row_number() OVER () AS id, x FROM nums;
ANALYZE decimal_edges;
CREATE TEMP TABLE patterns AS
WITH digits(d) AS (
  SELECT repeat('0',i) FROM generate_series(1,20) i
  UNION SELECT repeat('9',i) FROM generate_series(1,20) i
  UNION SELECT left('9223372036854775808',i) FROM generate_series(1,19) i
  UNION SELECT '1'||repeat('0',i) FROM generate_series(0,18) i
  UNION SELECT '9223372036854775807'
)
SELECT l||d||r AS pat FROM digits, (VALUES (''),('-'),('%')) a(l), (VALUES (''),('%')) b(r);
DO $$
DECLARE
  pat text;
  q text;
  expected bigint[];
  actual bigint[];
BEGIN
  FOR pat IN SELECT * FROM patterns LOOP
    q := format('SELECT array_agg(id ORDER BY id) FROM decimal_edges WHERE x::text COLLATE "C" LIKE %L',pat);
    SET LOCAL vexec.mode=off;
    EXECUTE q INTO expected;
    SET LOCAL vexec.mode=force;
    EXECUTE q INTO actual;
    IF actual IS DISTINCT FROM expected THEN
      RAISE EXCEPTION 'different row IDs for %',pat;
    END IF;
  END LOOP;
END $$;
SET LOCAL vexec.mode=off;
SELECT count(*) AS checked_patterns FROM patterns;
ROLLBACK;
