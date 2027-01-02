-- test/optimizer/pushdown/join_filter_pushdown_right_anti.test
-- Reproduce separately in a disposable instance with both extensions preloaded and installed.
BEGIN;
SET LOCAL default_table_access_method = vexec_duckdb;
SET LOCAL vexec.mode = force;
SET LOCAL vexec.batch_format = postgres;
-- L222
CREATE TABLE fact AS
SELECT i AS v,
       CASE WHEN i % 13 = 0 THEN NULL ELSE (i % 3000)::INTEGER END AS item,
       CASE WHEN i % 17 = 0 THEN NULL ELSE ((i / 12) * 1000003)::BIGINT END AS ticket
FROM (SELECT generate_series(0::bigint, 199999, 1) AS range) t(i);
-- L230
CREATE TABLE dim AS
SELECT v, item, ticket FROM fact WHERE (v / 12) % 50 = 0
UNION ALL
SELECT -1 - i, (i % 3000)::INTEGER, -7 - i FROM (SELECT generate_series(0::bigint, 49, 1) AS range) t(i)
UNION ALL
SELECT -101 - i, (5000 + i)::INTEGER, ((i * 600) * 1000003)::BIGINT FROM (SELECT generate_series(0::bigint, 49, 1) AS range) t(i);
-- L239
CREATE TABLE dim_large AS SELECT v, item, ticket FROM fact WHERE (v / 12) % 5 = 0;
-- L242
SELECT count(*), sum(d.v) FROM dim d WHERE NOT EXISTS (SELECT 1 FROM fact f WHERE d.item = f.item AND d.ticket = f.ticket);
-- L248
SELECT count(*), sum(d.v) FROM dim d WHERE EXISTS (SELECT 1 FROM fact f WHERE d.item = f.item AND d.ticket = f.ticket);
-- L260
SELECT count(*), sum(v) FROM dim WHERE v NOT IN (
    SELECT d.v FROM dim d JOIN fact f ON d.item = f.item AND d.ticket = f.ticket
);
ROLLBACK;
