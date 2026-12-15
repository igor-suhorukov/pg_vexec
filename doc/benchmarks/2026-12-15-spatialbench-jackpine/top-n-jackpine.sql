-- SPDX-License-Identifier: Apache-2.0
-- Jackpine longest-line query. The same index serves the lookup by gid
-- when the first stage of LongestLineIntersectsArea selects the longest line.
\set ON_ERROR_STOP on

CREATE INDEX edges_length_top_idx ON edges_merge (ST_Length(geom) DESC);
ANALYZE edges_merge;

SELECT fullname, ST_Length(geom) AS line
FROM edges_merge
ORDER BY line DESC
LIMIT 1;
