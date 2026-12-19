-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET vexec.mode = off;
SET max_parallel_workers_per_gather = 0;
CREATE TYPE float_span AS RANGE (subtype = float8);
CREATE TABLE variable_ref (
    id int, bits bit(5), varying varbit, net inet, network cidr,
    p path, poly polygon, doc tsvector, q tsquery, ov oidvector, iv int2vector,
    snapshot pg_snapshot, old_snapshot txid_snapshot, a int[], words text[],
    r int4range, m int4multirange, fr float_span, fm float_span_multirange
) USING heap;
INSERT INTO variable_ref
SELECT i, B'10101', B'01001101', '2001:db8::1/64'::inet, '192.0.2.0/24'::cidr,
       '[(0,0),(1,2),(3,4)]'::path, '((0,0),(1,0),(0,1))'::polygon,
       to_tsvector('simple', 'one two one'), 'one & !three'::tsquery,
       '1 4294967295'::oidvector, '-1 32767'::int2vector,
       '10:20:12,18'::pg_snapshot, '10:20:12,18'::txid_snapshot,
       '[0:1][2:3]={{1,NULL},{3,4}}'::int[], ARRAY['',NULL,repeat('abc',2000)],
       int4range(i, i+2), '{[1,3),[5,8)}'::int4multirange,
       '(,2.5]'::float_span, '{(,0),[1,2]}'::float_span_multirange
FROM generate_series(1, 2051) i;
INSERT INTO variable_ref (id,a,words,r,m,fr,fm,varying) VALUES
    (2052,'{}','{}','empty','{}','empty','{}',B''), (2053,NULL,NULL,NULL,NULL,NULL,NULL,NULL);
CREATE TABLE variable_duck (LIKE variable_ref) USING vexec_duckdb;
INSERT INTO variable_duck SELECT * FROM variable_ref WHERE id = 1;
SET vexec.mode = force;
SET vexec.batch_format = arrow;
EXPLAIN (COSTS OFF) INSERT INTO variable_duck SELECT * FROM variable_ref WHERE id > 1;
INSERT INTO variable_duck SELECT * FROM variable_ref WHERE id > 1;
SELECT count(*) FROM ((SELECT refrow::text FROM variable_ref refrow EXCEPT ALL SELECT duckrow::text FROM variable_duck duckrow)
                     UNION ALL (SELECT duckrow::text FROM variable_duck duckrow EXCEPT ALL SELECT refrow::text FROM variable_ref refrow)) diff;
EXPLAIN (COSTS OFF) SELECT id, a, r, m FROM variable_duck WHERE id IN (1,2051,2052,2053) ORDER BY id;
SELECT id, array_dims(a), a[0][3], length(words[3]), varying, r, m, fr, fm
FROM variable_duck WHERE id IN (1,2051,2052,2053) ORDER BY id;
SET vexec.mode = off;
SELECT count(*) FROM ((SELECT refrow::text FROM variable_ref refrow EXCEPT ALL SELECT duckrow::text FROM variable_duck duckrow)
                     UNION ALL (SELECT duckrow::text FROM variable_duck duckrow EXCEPT ALL SELECT refrow::text FROM variable_ref refrow)) diff;
CREATE INDEX ON variable_duck USING btree (a);
SET enable_seqscan = off;
SELECT count(*) FROM variable_duck WHERE a = '[0:1][2:3]={{1,NULL},{3,4}}'::int[];
RESET enable_seqscan;
ALTER TABLE variable_duck ADD COLUMN extra int[] DEFAULT ARRAY[1,NULL,3];
SET vexec.mode = force;
SELECT id, extra FROM variable_duck WHERE id IN (1,2053) ORDER BY id;
DROP TABLE variable_duck, variable_ref;
-- Binary-compatible extension functions can produce malformed text
-- datums, including a truncated UTF-8 character and an embedded NUL.
SET vexec.mode = off;
CREATE CAST (bytea AS text) WITHOUT FUNCTION;
CREATE CAST (text AS bytea) WITHOUT FUNCTION;
CREATE TABLE raw_text_ref (id int, t text) USING heap;
INSERT INTO raw_text_ref VALUES (1, '\x636166c3'::bytea::text),
    (2, '\x610062'::bytea::text), (3, '\xc3a9'::bytea::text), (4, NULL);
CREATE TABLE raw_text_duck (LIKE raw_text_ref) USING vexec_duckdb;
INSERT INTO raw_text_duck SELECT * FROM raw_text_ref WHERE id = 1;
SET vexec.mode = force;
INSERT INTO raw_text_duck SELECT * FROM raw_text_ref WHERE id > 1;
SELECT id, encode(t::bytea, 'hex') FROM raw_text_duck ORDER BY id;
SET vexec.mode = off;
SELECT id, encode(t::bytea, 'hex') FROM raw_text_duck ORDER BY id;
DROP TABLE raw_text_duck, raw_text_ref;
DROP CAST (text AS bytea);
DROP CAST (bytea AS text);
DROP TYPE float_span;
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
