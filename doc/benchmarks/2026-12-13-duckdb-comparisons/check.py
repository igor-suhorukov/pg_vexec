#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare ordered results to PostgreSQL, including subnormals and NULL lanes."""
import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"))
from paired import connect, sql

SETUP = """
SET jit=off;
SET max_parallel_workers_per_gather=0;
SET vexec.mode=off;
CREATE TEMP TABLE cmp AS
SELECT i, a[1+i%12]::real f, a[1+(i/12)%12] d,
       (ARRAY['-9223372036854775808'::bigint, -2147483649, -32769, -1,
              0, 1, 32768, 2147483648, 9223372036854775807, NULL])[1+i%10] b,
       (ARRAY['-infinity'::timestamptz,'1969-12-31','1970-01-01','2000-01-01',
              'infinity',NULL])[1+i%6] t
FROM generate_series(1,4191) i,
     (SELECT ARRAY['-Infinity'::float8,-1,'-0',0,1,1.00000001,'Infinity',
                   'NaN',NULL,1e-40,-1e-40,3e38] a) s;
ANALYZE cmp
"""


def cases():
    for col, args in [
        ("f", ["f", "d", "'NaN'::real", "1.00000001::float8", "'-Infinity'::float8"]),
        ("d", ["f", "d", "0::real", "'NaN'::float8", "'Infinity'::real", "1e-40::float8"]),
        ("b", ["(-32768)::int2", "0", "2147483648", "'-9223372036854775808'::bigint"]),
        ("t", ["'1970-01-01'::timestamptz", "'infinity'::timestamptz"]),
    ]:
        for arg in args:
            for lhs, rhs in ((col, arg), (arg, col)):
                tests = ", ".join(f"{lhs} {op} {rhs}" for op in ("=", "<>", "<", "<=", ">", ">="))
                yield f"SELECT i, {tests}, CASE WHEN i%3=0 THEN {lhs} < {rhs} END FROM cmp ORDER BY i"
                if arg not in ("f", "d"):
                    yield f"SELECT {col} FROM cmp WHERE {lhs} >= {rhs} ORDER BY {col}, {col}::text"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    count = 0
    with connect(parser.parse_args().socket) as session:
        sql(session, SETUP)
        for query in cases():
            sql(session, "SET vexec.mode=off")
            ref = sql(session, query)
            for layout in ("postgres", "arrow"):
                for rows in (1024, 2048, 4096):
                    sql(session, f"SET vexec.mode=force; SET vexec.batch_format={layout}; "
                                 f"SET vexec.batch_rows={rows}")
                    if sql(session, query) != ref:
                        raise ValueError((layout, rows, query))
                    count += 1
    print(f"{count} ordered comparisons matched PostgreSQL")


if __name__ == "__main__":
    main()
