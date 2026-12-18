-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
CREATE TEMP TABLE filter_casts(s smallint, i int, b bigint);
INSERT INTO filter_casts VALUES (NULL,NULL,NULL),(-1,-1,-1),(90,90,90),
 (91,91,91),(-32768,-2147483648,-9223372036854775808),
 (32767,2147483647,9223372036854775807);
DO $$
DECLARE cond text; q text; p jsonb; ref int[]; got int[];
BEGIN
  FOREACH cond IN ARRAY ARRAY['i > 90.0','s <= -1.00','b >= 9223372036854775807.0',
    's = -32768.0','i < 2147483647.0','b = -9223372036854775808.0'] LOOP
    q := 'SELECT array_agg(i ORDER BY i) FROM filter_casts WHERE i IS NOT NULL AND '||cond;
    SET LOCAL vexec.mode=off;
    EXECUTE q INTO ref;
    SET LOCAL vexec.mode=auto;
    EXECUTE q INTO got;
    EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
    IF ref IS DISTINCT FROM got OR p::text LIKE '%::numeric%' THEN
      RAISE EXCEPTION 'integer comparison failed for %: %',cond,p;
    END IF;
  END LOOP;
  FOREACH cond IN ARRAY ARRAY['i > 90.5','s < -32769.0','i >= 2147483648.0',
    'b = 9223372036854775808.0','b < ''NaN''::numeric','s < ''Infinity''::numeric',
    'i::numeric = 90.0','i::numeric(4,1) > 90.0'] LOOP
    EXECUTE 'EXPLAIN (FORMAT JSON) SELECT * FROM filter_casts WHERE '||cond INTO p;
    IF p::text NOT LIKE '%::numeric%' THEN
      RAISE EXCEPTION 'changed unsupported comparison %: %',cond,p;
    END IF;
  END LOOP;
  CREATE INDEX filter_cast_idx ON filter_casts ((i::numeric));
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT * FROM filter_casts WHERE i > 90.0' INTO p;
  IF p::text NOT LIKE '%::numeric%' THEN RAISE EXCEPTION 'lost index expression'; END IF;
END $$;
DROP INDEX filter_cast_idx;
BEGIN;
CREATE ROLE vexec_filter_guard;
GRANT SELECT ON filter_casts TO vexec_filter_guard;
REVOKE EXECUTE ON FUNCTION pg_catalog.numeric_gt(numeric,numeric) FROM PUBLIC;
SET LOCAL ROLE vexec_filter_guard;
SET LOCAL vexec.mode=auto;
DO $$
BEGIN
  PERFORM * FROM filter_casts WHERE i > 90.0;
  RAISE EXCEPTION 'missing comparison privilege bypassed';
EXCEPTION WHEN insufficient_privilege THEN NULL;
END $$;
ROLLBACK;
DROP TABLE filter_casts;
RESET vexec.mode;
