#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare aggregate kernels and rerun the fixed-column controls."""
from pathlib import Path
import runpy

previous = Path(__file__).resolve().parents[1] / "2026-12-12-fixed-columns" / "bench.py"
paired = runpy.run_path(str(previous))["paired"]

paired.SETUP += """
CREATE TEMP TABLE samples AS
SELECT i, (i%65536-32768)::smallint s, hashint4(i) a,
       (hashint4(i)::real / 1024::real) f4, (hashint4(i)::float8 / 1024) f8,
       (i%64)::int k
FROM generate_series(1,{rows}) i;
ANALYZE samples;
"""
for kind, col in [("i2", "s"), ("i4", "a"), ("f4", "f4"), ("f8", "f8")]:
    for name, expr in {
        "sum": f"sum({col})", "avg": f"avg({col})", "both": f"sum({col}),avg({col})",
        "group": f"k,sum({col})", "min": f"min({col})", "max": f"max({col})",
        "range": f"min({col}),max({col})",
    }.items():
        suffix = " GROUP BY k" if name == "group" else ""
        paired.ALL_QUERIES[f"{kind}_{name}"] = f"SELECT {expr} FROM samples{suffix}"
    if kind.startswith("f"):
        paired.ALL_QUERIES[f"{kind}_stats"] = (
            f"SELECT avg({col}),var_pop({col}),stddev_samp({col}) FROM samples")
        paired.ALL_QUERIES[f"{kind}_avg_sparse"] = (
            f"SELECT avg({col}) FILTER (WHERE k<3) FROM samples")
    for n in (1, 4, 8, 16, 32, 48, 60, 63, 64):
        paired.ALL_QUERIES[f"{kind}_filter{n}"] = (
            f"SELECT sum({col}) FILTER (WHERE k<{n}) FROM samples")
    paired.ALL_QUERIES[f"{kind}_random"] = (
        f"SELECT sum({col}) FILTER (WHERE a<0),avg({col}) FILTER (WHERE a>0) FROM samples")
    paired.ALL_QUERIES[f"{kind}_sparse"] = (
        f"SELECT min({col}) FILTER (WHERE k<7),max({col}) FILTER (WHERE k>30) FROM samples")

paired.ALL_QUERIES.update({
    "affnull": "SELECT sum((a+2)*7) FROM nullable_scan",
    "affsparse": "SELECT sum((i+4)*3) FROM samples WHERE k=7",
    "affdense": "SELECT sum((i+4)*3) FROM samples WHERE k<57",
    "affneg": "SELECT sum((7-i)*(-13)) FROM samples",
})

if __name__ == "__main__":
    paired.main()
