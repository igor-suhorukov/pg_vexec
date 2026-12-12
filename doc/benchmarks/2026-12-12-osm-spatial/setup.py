#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Print the fixture SQL, extracting the cell and way definitions from the loader."""
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()
cells = source[source.index("create table h3_3_bounds_complex("):source.index("CREATE FUNCTION to_short_h3_8")]
ways = source[source.index("CREATE TABLE ways ("):source.index("CREATE TABLE relations (")]
print(r"""
\set ON_ERROR_STOP 1
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS postgis;
CREATE EXTENSION IF NOT EXISTS vexec_postgis;
CREATE EXTENSION IF NOT EXISTS hstore;
SET vexec.mode=off;
SET client_min_messages=warning;
BEGIN;
""")
print(cells.replace("/input/static/", "/inputs/"))
print(ways.replace("CREATE TABLE ways", "CREATE TABLE preimport_ways_32767")
      .replace("${admin_columns}", "").replace(" PARTITION BY RANGE (h3_3)", ""))
print(r"""
COPY preimport_ways_32767(h3_3,h3_8,id,closed,building,highway,scale,centre,bbox,linestring,points,h3_8_regions,tags)
  FROM '/inputs/32767.tsv' DELIMITER E'\t' ESCAPE '\' NULL '\N' CSV FREEZE;
COMMIT;
CREATE VIEW pairs AS
  SELECT wl.id, h3b.id h3_3 FROM preimport_ways_32767 wl
  JOIN h3_3_bounds_complex h3b ON ST_Intersects(wl.linestring,h3b.bounds);
CREATE VIEW loader AS
  SELECT id, array_agg(h3_3 ORDER BY h3_3) h3_3_multi_regions
  FROM (TABLE pairs UNION SELECT id,unnest(h3_3_multi_regions) FROM preimport_ways_32767) a
  GROUP BY id;
ANALYZE h3_3_bounds_complex;
CREATE TABLE unanalysed (LIKE preimport_ways_32767) WITH (autovacuum_enabled=false);
INSERT INTO unanalysed SELECT * FROM preimport_ways_32767;
VACUUM ANALYZE preimport_ways_32767;
""")
