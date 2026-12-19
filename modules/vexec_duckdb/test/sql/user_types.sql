-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET vexec.mode = off;
SET max_parallel_workers_per_gather = 0;
CREATE DOMAIN short_label AS varchar(8) CHECK (VALUE <> '');
CREATE DOMAIN nested_label AS short_label;
CREATE DOMAIN decimal_value AS numeric(10,2) CHECK (VALUE > 0);
CREATE DOMAIN flag AS boolean;
CREATE DOMAIN int_array AS int[];
CREATE DOMAIN json_domain AS jsonb;
CREATE TYPE paint AS ENUM ('red', 'green', 'blue');
CREATE TYPE measurement AS (n int, label text, shades paint[]);
-- A user-defined base type with only textual input/output functions.
CREATE TYPE custom_integer;
CREATE FUNCTION custom_integer_in(cstring) RETURNS custom_integer
    AS 'int4in' LANGUAGE internal IMMUTABLE STRICT;
CREATE FUNCTION custom_integer_out(custom_integer) RETURNS cstring
    AS 'int4out' LANGUAGE internal IMMUTABLE STRICT;
CREATE TYPE custom_integer (INPUT = custom_integer_in, OUTPUT = custom_integer_out,
                            INTERNALLENGTH = 4, PASSEDBYVALUE, ALIGNMENT = int4);
CREATE CAST (custom_integer AS int) WITHOUT FUNCTION;
CREATE TABLE user_ref (
    id int, label nested_label, amount decimal_value, enabled flag,
    items int_array, data json_domain, shade paint, reading measurement,
    readings measurement[], custom custom_integer
) USING heap;
INSERT INTO user_ref
SELECT i, ('v' || i)::nested_label, 1.25, i%2 = 0,
       ARRAY[1,NULL,i], jsonb_build_object('id',i), 'red'::paint,
       ROW(i,repeat(md5(i::text),100),ARRAY['green'::paint,NULL])::measurement,
       ARRAY[ROW(i,'short',ARRAY['blue'::paint])::measurement,NULL],
       (i::text)::custom_integer
FROM generate_series(1,2051) i;
INSERT INTO user_ref(id) VALUES (2052);
CREATE TABLE user_duck (LIKE user_ref) USING vexec_duckdb;
INSERT INTO user_duck SELECT * FROM user_ref WHERE id = 1;
SET vexec.mode = force;
SET vexec.batch_format = arrow;
EXPLAIN (COSTS OFF) INSERT INTO user_duck SELECT * FROM user_ref WHERE id > 1;
INSERT INTO user_duck SELECT * FROM user_ref WHERE id > 1;
SELECT count(*) FROM ((SELECT refrow::text FROM user_ref refrow EXCEPT ALL SELECT duckrow::text FROM user_duck duckrow)
                     UNION ALL (SELECT duckrow::text FROM user_duck duckrow EXCEPT ALL SELECT refrow::text FROM user_ref refrow)) diff;
EXPLAIN (COSTS OFF) SELECT id, shade, custom, enabled FROM user_duck WHERE id IN (1,2051,2052) ORDER BY id;
SELECT id, shade, custom, enabled FROM user_duck WHERE id IN (1,2051,2052) ORDER BY id;
SET vexec.mode = off;
SELECT count(*) FROM ((SELECT refrow::text FROM user_ref refrow EXCEPT ALL SELECT duckrow::text FROM user_duck duckrow)
                     UNION ALL (SELECT duckrow::text FROM user_duck duckrow EXCEPT ALL SELECT refrow::text FROM user_ref refrow)) diff;
ALTER TYPE paint RENAME VALUE 'red' TO 'scarlet';
SELECT id, shade, (reading).n, length((reading).label), (readings[1]).shades
FROM user_duck WHERE id IN (1,2051,2052) ORDER BY id;
CREATE INDEX ON user_duck (shade);
SET enable_seqscan = off;
SELECT count(*) FROM user_duck WHERE shade = 'scarlet';
RESET enable_seqscan;
ALTER TABLE user_duck ALTER COLUMN custom TYPE int USING custom::int;
ALTER TABLE user_duck ALTER COLUMN label TYPE varchar(8);
ALTER TABLE user_duck ALTER COLUMN enabled TYPE boolean;
SELECT id, custom, label, enabled FROM user_duck WHERE id IN (1,2051,2052) ORDER BY id;
-- Domain checks belong to assignment, including domains over binary-encoded
-- types. A new NOT VALID constraint must not make existing rows unreadable.
ALTER DOMAIN decimal_value ADD CONSTRAINT above_two CHECK (VALUE > 2) NOT VALID;
INSERT INTO user_duck (id, amount) VALUES (2053,1.25);
SELECT id, amount FROM user_duck WHERE id IN (1,2053) ORDER BY id;
SET vexec.mode = force;
SELECT id, amount FROM user_duck WHERE id = 1;
DROP TABLE user_duck, user_ref;
DROP TYPE custom_integer CASCADE;
DROP TYPE measurement, paint;
DROP DOMAIN nested_label, short_label, decimal_value, flag, int_array, json_domain;
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
