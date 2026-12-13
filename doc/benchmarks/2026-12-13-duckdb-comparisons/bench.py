#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare filter execution on two preloaded pg_vexec installations."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"))
import paired

paired.SETUP = """
SET vexec.mode=off;
SET jit=off;
SET max_parallel_workers_per_gather=0;
CREATE TEMP TABLE probes AS
SELECT i, h, h::bigint*1000000007 AS b, h::real AS f, h::float8 AS d,
       timestamp '2000-01-01' + h * interval '1 second' AS t,
       CASE WHEN i%17<>0 THEN CASE WHEN i%7=0 THEN 'NaN'::float8 ELSE h END END AS n,
       CASE WHEN i%17<>0 THEN h::bigint END AS bn
FROM (SELECT i,hashint4(i) h FROM generate_series(1,{rows}) i) q;
ANALYZE probes;
"""
paired.ALL_QUERIES = {}
for col, val in [
    ("h", "0"), ("b", "0"), ("bn", "0::bigint"),
    ("t", "timestamp '2000-01-01'"), ("f", "0::real"), ("d", "0::float8"),
    ("n", "0::float8"), ("n", "'NaN'::float8"), ("f", "0.5::float8"),
    ("d", "0::real"), ("b", "1234567890123::bigint"),
]:
    for op, name in zip(("=", "<>", "<", "<=", ">", ">="), ("eq", "ne", "lt", "le", "gt", "ge")):
        key = f"{col}_{val.split('::')[-1] if '::' in val else 'default'}_{name}"
        if "NaN" in val:
            key = "nan_" + name
        paired.ALL_QUERIES[key] = f"SELECT count(*) FILTER (WHERE {col} {op} {val}) FROM probes"

paired.ALL_QUERIES.update({
    "scan": "SELECT count(*) FROM probes",
    "columns": "SELECT count(*) FILTER (WHERE f<d) FROM probes",
    "reverse": "SELECT count(*) FILTER (WHERE 0::float8<d) FROM probes",
    "b_columns": "SELECT count(*) FILTER (WHERE b<h) FROM probes",
    "b_reverse": "SELECT count(*) FILTER (WHERE 0::bigint<b) FROM probes",
    "b_series": "SELECT count(*) FROM generate_series(1::bigint,{rows}) i WHERE i>10000",
    "h_series": "SELECT count(*) FROM generate_series(1,{rows}) i WHERE i>10000",
    "d_where": "SELECT count(*) FROM probes WHERE d<0",
    "b_where": "SELECT count(*) FROM probes WHERE b<0",
    "d_sparse": "SELECT count(*) FILTER (WHERE d<0) FROM probes WHERE i%97=3",
    "b_sparse": "SELECT count(*) FILTER (WHERE b<0) FROM probes WHERE i%97=3",
})

if __name__ == "__main__":
    paired.main()
