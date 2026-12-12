#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise fixed-width scans, arithmetic kernels and their controls."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-constant-arithmetic"))
from bench import paired

paired.SETUP += """
CREATE TEMP TABLE narrow_scan AS
SELECT i, (i%97)::int2 b, i::bigint big, i::float8 f,
       date '2000-01-01'+(i%10000) d, i::text t
FROM generate_series(1,{rows}) i;
CREATE TEMP TABLE nullable_scan AS
SELECT nullif(i%11,3) a, nullif(i%19,5)::int2 b, nullif(i%101,7)::bigint c,
       nullif(i%97,2)::text t, nullif(i%53,5) lastcol
FROM generate_series(1,{rows}) i;
CREATE TEMP TABLE missing_scan (i int, b int2);
INSERT INTO missing_scan SELECT i, (i%32768)::int2 FROM generate_series(1,{rows}) i;
ALTER TABLE missing_scan ADD COLUMN added int DEFAULT 19;
ALTER TABLE missing_scan ADD COLUMN empty int;
ANALYZE missing_scan;
ANALYZE narrow_scan;
ANALYZE nullable_scan;
"""
for name, expr in {
    "single2": "sum(b)", "single4": "sum(i)", "single8": "sum(big)",
    "date": "min(d),max(d)", "float": "sum(f)", "pair": "sum(i),sum(b)",
    "three": "sum(b),sum(big),sum(f)", "four": "sum(i),sum(b),sum(big),sum(f)",
    "text_pair": "sum(i),sum(length(t))", "count": "count(*)",
    "bigadd": "sum(big+13)", "bigsub": "sum(big-13)", "bigmul": "sum(big*13)",
    "bigexpr": "sum((big+13)*(big-3))",
}.items():
    paired.ALL_QUERIES["scan_" + name] = f"SELECT {expr} FROM narrow_scan"

for name, expr in {
    "first": "sum(a)", "second": "sum(b)", "third": "sum(c)",
    "two": "sum(b),sum(c)", "all": "sum(a),sum(b),sum(c),sum(lastcol)",
    "last": "sum(lastcol)", "filter": "sum(c) FILTER (WHERE a>5)",
}.items():
    paired.ALL_QUERIES["nullable_" + name] = f"SELECT {expr} FROM nullable_scan"

paired.ALL_QUERIES["missing"] = "SELECT sum(added) FROM missing_scan"
paired.ALL_QUERIES["missing_two"] = "SELECT sum(i),count(empty) FROM missing_scan"
paired.ALL_QUERIES["missing_three"] = "SELECT sum(i),sum(b),sum(added) FROM missing_scan"

for op, symbol in (("add", "+"), ("sub", "-"), ("mul", "*")):
    for width in (2, 4, 8):
        left = "b" if width == 2 else "i" if width == 4 else "big"
        right = "b" if width == 2 else f"b::int{width}"
        for kind, x, y in (("flat", left, right), ("right", left, f"7::int{width}"),
                           ("left", f"7::int{width}", left)):
            paired.ALL_QUERIES[f"{op}{width}_{kind}"] = (
                f"SELECT sum({x}{symbol}{y}) FROM narrow_scan")
        if width > 2:
            paired.ALL_QUERIES[f"{op}{width}_series"] = (
                f"SELECT sum(i{symbol}7::int{width}) FROM generate_series(1::int{width},{{rows}}) i")

    for left, x in ((2, "b"), (4, "i"), (8, "big")):
        for right, y in ((2, "b"), (4, "i"), (8, "big")):
            if left != right:
                paired.ALL_QUERIES[f"{op}{left}{right}"] = (
                    f"SELECT sum({x}{symbol}{y}) FROM narrow_scan")

for name, cond in {
    "eq": "b=7", "in": "b IN (6,7,8)", "lt": "b<4", "ne": "b<>7",
    "mod": "id%31=7", "two": "b=7 AND id<65000",
}.items():
    paired.ALL_QUERIES["sparse_" + name] = (
        f"SELECT sum(length(payload)) FROM vexec_bench_input WHERE {cond}")

for name, pattern in {
    "one": "%a%b%c%", "pair": "%ab%cd%", "overlap": "%aa%aa%",
    "nohit": "%xy%zz%", "long": "%abc%def%", "mixed": "%ab%cde%f%",
    "anchored": "a%bc%d", "partial": "%a%bc%",
}.items():
    paired.ALL_QUERIES["parts_" + name] = (
        f"SELECT count(*) FROM vexec_bench_input WHERE payload LIKE '{pattern}'")

if __name__ == "__main__":
    paired.main()
