-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
SET vexec.mode=off;
-- Count only confirmed matches. Other box candidates can also read a way.
WITH matches AS (SELECT id,count(*) n FROM pairs GROUP BY id)
SELECT pg_column_compression(linestring) AS compression, count(*) AS ways,
       sum(n) AS matches, sum(ST_MemSize(linestring)*(n-1)) AS repeated_bytes
FROM matches JOIN preimport_ways_32767 USING (id)
GROUP BY 1 ORDER BY 1;
SET vexec.mode=auto;
EXPLAIN (ANALYZE, TIMING OFF) TABLE pairs;
