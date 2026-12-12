#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Paired constant arithmetic and control queries for PostgreSQL 19."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"))
import paired

paired.SETUP += """
CREATE TEMP TABLE signed_input AS
SELECT (hashint4(i)%32768)::int2 a2, hashint4(i) a4, hashint8extended(i,42) a8
FROM generate_series(1,{rows}) i;
ANALYZE signed_input;
"""

for op, symbol in (("mod", "%"), ("div", "/")):
    for width, col in ((2, "b"), (4, "id"), (8, "id::bigint")):
        for divisor in (1, -1, 128, -64, 7, -97, 10000):
            name = f"{op}{width}_{str(divisor).replace('-', 'n')}"
            expr = f"{symbol}({divisor})::int{width}"
            paired.ALL_QUERIES[name] = f"SELECT sum({col}{expr}) FROM vexec_bench_input"
            paired.ALL_QUERIES["signed_" + name] = f"SELECT sum(a{width}{expr}) FROM signed_input"
            if width > 2:
                series = "generate_series(1::int" + str(width) + ",{rows}) i"
                paired.ALL_QUERIES["series_" + name] = f"SELECT sum(i{expr}) FROM {series}"
    for divisor in (128, 97):
        paired.ALL_QUERIES[f"mixed_{op}{divisor}"] = (
            f"SELECT sum((id-75000){symbol}{divisor}) FROM vexec_bench_input")
        paired.ALL_QUERIES[f"filter_{op}{divisor}"] = (
            f"SELECT count(*) FROM vexec_bench_input WHERE id{symbol}{divisor}=7")
        paired.ALL_QUERIES[f"wide_{op}{divisor}"] = (
            f"SELECT sum(length(payload)) FROM vexec_bench_input WHERE id{symbol}{divisor}=7")

for left in (2, 4, 8):
    for right in (2, 4, 8):
        if left != right:
            for d in (7, -97):
                paired.ALL_QUERIES[f"div{left}{right}_{str(d).replace('-', 'n')}"] = (
                    f"SELECT sum(a{left}/({d})::int{right}) FROM signed_input")

paired.ALL_QUERIES["series_div84"] = "SELECT sum(i/7) FROM generate_series(1::int8,{rows}) i"
paired.ALL_QUERIES["series_div48"] = "SELECT sum(i/7::int8) FROM generate_series(1,{rows}) i"

for name, expr in (("add", "id+b::int"), ("mul", "id*b::int"), ("sub", "id-b::int"),
                   ("add_const", "id+900"), ("mul_const", "id*7"), ("sub_const", "id-5"),
                   ("product", "(id+7)*(b::int+3)"), ("denom", "b::int+1")):
    paired.ALL_QUERIES[name] = f"SELECT sum({expr}) FROM vexec_bench_input"
for name, expr in (("mul", "i*7"), ("add", "i+5"), ("sub", "i-5"), ("mul2", "i*(i%32)")):
    paired.ALL_QUERIES["series_" + name] = f"SELECT sum({expr}) FROM generate_series(1,{{rows}}) i"

if __name__ == "__main__":
    paired.main()
