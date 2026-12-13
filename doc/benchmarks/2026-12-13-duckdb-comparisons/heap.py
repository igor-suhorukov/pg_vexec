#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Vary selectivity, physical NULLs and projections on one-column filters."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"))
import paired

paired.SETUP = """
SET vexec.mode=off;
SET jit=off;
SET max_parallel_workers_per_gather=0;
CREATE TEMP TABLE filt AS
SELECT i, h, (h%32768)::smallint s, h::bigint*1000000007 b,
       date '2000-01-01'+h%20000 d, timestamp '2000-01-01'+h*interval '1 second' t,
       timestamptz '2000-01-01 UTC'+h*interval '1 second' z, i::text p, h AS late
FROM (SELECT i,hashint4(i) h FROM generate_series(1,{rows}) i) q;
CREATE TEMP TABLE nullable AS
SELECT CASE WHEN i%2=0 THEN h END a,
       CASE WHEN i%32=0 THEN h END b, NULL::int c,
       CASE WHEN i%2=0 THEN h::bigint END d, NULL::bigint e
FROM filt;
ALTER TABLE filt ADD COLUMN added int DEFAULT 1;
CREATE TEMP TABLE thin AS SELECT i,h,s,b,d,t FROM filt;
CREATE TEMP TABLE only_null AS SELECT NULL::int i FROM filt;
ANALYZE only_null;
ANALYZE thin;
ANALYZE filt;
ANALYZE nullable;
"""
paired.ALL_QUERIES = {}
for col, val in (("h","0"), ("s","0"), ("b","0"), ("d","date '2000-01-01'"),
                 ("t","timestamp '2000-01-01'"), ("z","timestamptz '2000-01-01 UTC'")):
    for op, name in (("=","eq"), ("<>","ne"), ("<","lt"), (">=","ge")):
        paired.ALL_QUERIES[f"{col}_{name}"] = f"SELECT count(*) FROM filt WHERE {col}{op}{val}"
for name, pred in {
    "all": "i>0", "none": "i<0", "one": "i=1", "sorted": "i<=100000",
    "reverse": "0<h", "added": "added=1", "late": "late<0",
    "range": "h>0 AND h<100000000", "in": "h IN (1,2,3)",
    "huge": "b>34000000000", "widen": "h>0::bigint", "narrow": "b<1::int2",
}.items():
    paired.ALL_QUERIES[name] = f"SELECT count(*) FROM filt WHERE {pred}"
for col in "abcde":
    for op, name in (("=","eq"), ("<","lt")):
        paired.ALL_QUERIES[f"null_{col}_{name}"] = f"SELECT count(*) FROM nullable WHERE {col}{op}0"
paired.ALL_QUERIES.update({
    "sum": "SELECT sum(h) FROM filt WHERE h<0",
    "tid": "SELECT count(ctid) FROM filt WHERE h<0",
    "payload": "SELECT sum(length(p)) FROM filt WHERE h<0",
    "limit": "SELECT i FROM filt WHERE i=1 LIMIT 1",
    "first": "SELECT i FROM filt WHERE i>0 LIMIT 1",
    "count": "SELECT count(*) FROM filt",
    "nofilter": "SELECT sum(h) FROM filt",
})

for name, pred in {
    "all": "i>0", "none": "i<0", "one": "i=1", "sorted": "i<=100000",
    "eq": "h=0", "lt": "h<0", "ne": "h<>0", "s_eq": "s=0", "s_lt": "s<0",
    "b_lt": "b<0", "d_lt": "d<date '2000-01-01'", "t_lt": "t<timestamp '2000-01-01'",
}.items():
    paired.ALL_QUERIES[f"thin_{name}"] = f"SELECT count(*) FROM thin WHERE {pred}"
paired.ALL_QUERIES["only_null"] = "SELECT count(*) FROM only_null WHERE i=0"

if __name__ == "__main__":
    paired.main()
