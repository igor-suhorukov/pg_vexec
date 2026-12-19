-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET vexec.mode = off;
SET timezone = 'UTC';
SET lc_monetary = 'C';
SET max_parallel_workers_per_gather = 0;
CREATE TABLE fixed_ref (
    id int, n name, c "char", o oid, o8 oid8, r regclass, x xid, x8 xid8,
    command cid, lsn pg_lsn, cost money, t time, tz timetz, iv interval,
    u uuid, tid tid, m macaddr, m8 macaddr8, p point, b box, s lseg,
    ln line, cir circle, j json, doc xml
) USING heap;
INSERT INTO fixed_ref
SELECT i, ('name-' || i)::name, 'x'::"char", '4294967295'::oid,
       '18446744073709551615'::oid8, 'fixed_ref'::regclass,
       '4294967295'::xid, '18446744073709551615'::xid8, '42'::cid,
       'FFFFFFFF/FFFFFFFF'::pg_lsn, '-12.34'::money, '24:00:00'::time,
       '12:34:56.789-07:30'::timetz, '-2 mons 3 days 4 us'::interval,
       '01234567-89ab-cdef-0123-456789abcdef'::uuid, '(8,2)'::tid,
       '08:00:2b:01:02:03'::macaddr, '08:00:2b:01:02:03:04:05'::macaddr8,
       point(i, -i), box(point(i, i), point(i+1, i+2)),
       lseg(point(i, i), point(i+1, i+2)), '{1,-1,0}'::line,
       circle(point(i, i), 2), '{"k": 1, "k": 2}'::json, '<x/>'::xml
FROM generate_series(1, 2051) i;
INSERT INTO fixed_ref (id) VALUES (2052);
CREATE TABLE fixed_duck (LIKE fixed_ref) USING vexec_duckdb;
INSERT INTO fixed_duck SELECT * FROM fixed_ref WHERE id = 1;
SET vexec.mode = force;
SET vexec.batch_format = arrow;
EXPLAIN (COSTS OFF) INSERT INTO fixed_duck SELECT * FROM fixed_ref WHERE id > 1;
INSERT INTO fixed_duck SELECT * FROM fixed_ref WHERE id > 1;
-- Compare the complete row representations, including nulls and values at
-- the ends of integer ranges. Some geometric types lack equality operators.
SELECT count(*) FROM ((SELECT refrow::text FROM fixed_ref refrow EXCEPT ALL SELECT duckrow::text FROM fixed_duck duckrow)
                     UNION ALL (SELECT duckrow::text FROM fixed_duck duckrow EXCEPT ALL SELECT refrow::text FROM fixed_ref refrow)) diff;
EXPLAIN (COSTS OFF) SELECT id, n, p, u, tz, o FROM fixed_duck WHERE id IN (1,2051,2052) ORDER BY id;
SELECT id, n, p, u, tz, o FROM fixed_duck WHERE id IN (1,2051,2052) ORDER BY id;
SET vexec.mode = off;
SELECT count(*) FROM ((SELECT refrow::text FROM fixed_ref refrow EXCEPT ALL SELECT duckrow::text FROM fixed_duck duckrow)
                     UNION ALL (SELECT duckrow::text FROM fixed_duck duckrow EXCEPT ALL SELECT refrow::text FROM fixed_ref refrow)) diff;
CREATE INDEX ON fixed_duck(n);
SET enable_seqscan = off;
SELECT id, p, n FROM fixed_duck WHERE n = 'name-2051';
RESET enable_seqscan;
ALTER TABLE fixed_duck ADD COLUMN added uuid DEFAULT '00000000-0000-0000-0000-000000000001';
SET vexec.mode = force;
SELECT id, added FROM fixed_duck WHERE id IN (1,2052) ORDER BY id;
SET vexec.mode = off;
ALTER TABLE fixed_duck ALTER COLUMN o TYPE int4;
SELECT id, o FROM fixed_duck WHERE id = 1;
ALTER TABLE fixed_duck ALTER COLUMN o TYPE oid;
SELECT id, o FROM fixed_duck WHERE id = 1;
DROP TABLE fixed_duck, fixed_ref;
-- The PostgreSQL timestamp upper bound overflows after a Unix-epoch shift.
-- Exercise ordinary and vectorized inserts, scans and point fetches.
CREATE TABLE temporal_ref (id int, ts timestamp, tz timestamptz) USING heap;
INSERT INTO temporal_ref VALUES
    (1, '294276-12-31 23:59:59.999999', '294276-12-31 23:59:59.999999+00'),
    (2, '4713-01-01 BC', '4713-01-01 00:00:00+00 BC'),
    (3, 'infinity', '-infinity'),
    (4, '-infinity', 'infinity'),
    (5, NULL, NULL),
    (6, '2000-01-01', '1970-01-01 00:00:00+00');
CREATE TABLE temporal_duck (LIKE temporal_ref) USING vexec_duckdb;
INSERT INTO temporal_duck SELECT * FROM temporal_ref WHERE id = 1;
SET vexec.mode = force;
INSERT INTO temporal_duck SELECT * FROM temporal_ref WHERE id > 1;
SELECT count(*) FROM ((SELECT * FROM temporal_ref EXCEPT ALL SELECT * FROM temporal_duck)
                     UNION ALL (SELECT * FROM temporal_duck EXCEPT ALL SELECT * FROM temporal_ref)) diff;
SET vexec.mode = off;
SELECT count(*) FROM ((SELECT * FROM temporal_ref EXCEPT ALL SELECT * FROM temporal_duck)
                     UNION ALL (SELECT * FROM temporal_duck EXCEPT ALL SELECT * FROM temporal_ref)) diff;
CREATE INDEX ON temporal_duck (ts);
SET enable_seqscan = off;
SELECT id FROM temporal_duck WHERE ts = '294276-12-31 23:59:59.999999';
RESET enable_seqscan;
DROP TABLE temporal_duck, temporal_ref;
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
