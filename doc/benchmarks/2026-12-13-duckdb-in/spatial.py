#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""PostGIS controls and selective queries with geometry payloads."""
from pathlib import Path
import sys

base = Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"
sys.path.insert(0, str(base))
import paired

paired.SETUP = """
SET vexec.mode=off;
SET jit=off;
SET max_parallel_workers_per_gather=0;
CREATE TEMP TABLE shapes AS
SELECT i, (hashint4(i)&63) AS k,
       CASE WHEN i%71<>1 THEN ST_Point(i%512,i/512,3857) END p,
       ST_MakeEnvelope(i%512,i/512,i%512+1,i/512+2,3857) g
FROM generate_series(1,{rows}) i;
ANALYZE shapes;
"""

region = "ST_MakeEnvelope(25,50,225,250,3857)"
paired.ALL_QUERIES = {
    "xy": "SELECT sum(ST_X(p)),sum(ST_Y(p)) FROM shapes",
    "srid": "SELECT sum(ST_SRID(g)) FROM shapes",
    "bbox": f"SELECT count(*) FROM shapes WHERE g && {region}",
    "intersects": f"SELECT count(*) FROM shapes WHERE ST_Intersects(p,{region})",
    "metrics": "SELECT sum(ST_Area(g)),sum(ST_NPoints(g)) FROM shapes",
    "modulo": "SELECT sum(ST_Area(g)) FROM shapes WHERE i%97=7",
    "short": "SELECT sum(ST_X(p)) FROM shapes WHERE k IN (1,3,5,7)",
    "bitmap": "SELECT sum(ST_X(p)) FROM shapes WHERE k IN (1,3,5,7,9,11,13,15,17)",
    "nullif": "SELECT sum(nullif(ST_X(p),3)) FROM shapes",
}

if __name__ == "__main__":
    paired.main()
