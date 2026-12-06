-- SPDX-License-Identifier: Apache-2.0
\echo '--- cross-cell ways, executor' :execution 'destination' :storage
SET LOCAL vexec.mode = :'execution';
CREATE TABLE staged (LIKE :template) USING heap;
\timing on
\echo 'COPY into heap staging'
COPY staged(:copy_cols) FROM :'input' WITH (FORMAT csv, DELIMITER E'\t', ESCAPE '\', NULL '\N', FREEZE);
\echo 'Intersect, union supplied cells, deduplicate, and order each array'
EXPLAIN (ANALYZE, BUFFERS, TIMING OFF) CREATE TABLE assignments USING heap AS
SELECT id, array_agg(cell ORDER BY cell) AS h3_3_multi_regions
FROM (SELECT w.id, c.id AS cell FROM staged w JOIN :boundaries c ON ST_Intersects(w.linestring,c.bounds)
      UNION SELECT id, unnest(h3_3_multi_regions) FROM staged) hits GROUP BY id;
\echo 'Join assignments and write the destination in ID order'
EXPLAIN (ANALYZE, BUFFERS, TIMING OFF) CREATE TABLE loaded USING :"storage" AS
SELECT :projection FROM staged w JOIN assignments h USING(id) ORDER BY w.id;
\echo 'Build loader B-tree'
\if :versioned
  CREATE UNIQUE INDEX loaded_id ON loaded(id,h3_3) INCLUDE (version,geom_hash);
\else
  CREATE UNIQUE INDEX loaded_id ON loaded(id,h3_3);
\endif
\echo 'Build spatial GiST for the post-load query'
CREATE INDEX loaded_gist ON loaded USING gist(linestring);
\echo 'ANALYZE the new partition'
ANALYZE loaded;
\echo 'Query finished partition'
EXPLAIN (ANALYZE, BUFFERS, TIMING OFF)
SELECT count(*) FROM loaded w JOIN :boundaries c ON ST_Intersects(w.linestring,c.bounds);
\timing off
SET LOCAL vexec.mode = off;
\if :reference
  CREATE TABLE native_arrays USING heap AS SELECT id,h3_3_multi_regions FROM loaded;
\else
  SELECT NOT EXISTS (
    (TABLE native_arrays EXCEPT ALL SELECT id,h3_3_multi_regions FROM loaded)
    UNION ALL
    (SELECT id,h3_3_multi_regions FROM loaded EXCEPT ALL TABLE native_arrays)
  ) AS agrees \gset
  \if :agrees
    \echo 'IDs and ordered cell arrays agree with native heap execution'
  \else
    DO $$ BEGIN RAISE EXCEPTION 'cross-cell loader output differs from native heap'; END $$;
  \endif
\endif
SELECT count(*) AS loaded_ways, sum(cardinality(h3_3_multi_regions)) AS assigned_cells FROM loaded;
DROP TABLE loaded, assignments, staged;
