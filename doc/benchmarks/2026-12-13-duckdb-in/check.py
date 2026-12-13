#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check IN result rows, including unknowns, against native PostgreSQL."""
import argparse
from pathlib import Path
import random
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"))
from paired import connect, sql


def cases():
    low, high = -(2**31), 2**31 - 1
    rng = random.Random(191213)
    for size in range(1, 11):
        keys = [low, high, 0, 1, -1, 31, 32, 63, 64, 65][:size]
        yield keys, "int"
        yield [None] + keys[1:], "int"
        yield [None] * size, "int"
    for span in (0, 1, 31, 32, 63, 64, 65, 127, 255, 1023, 1048575, 1048576):
        for start in (low, -span // 2, high - span):
            keys = [start, start + span, None, start] + [
                rng.randint(start, start + span) for _ in range(8)]
            yield keys, "int"
    for start in (low - 10, low, -4, high - 10, high - 4, 2**32 - 5, -(2**63), 2**63 - 11):
        yield list(range(start, start + 11)), "bigint"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    args = parser.parse_args()
    count = 0
    with connect(args.socket) as s:
        sql(s, """
        SET jit=off;
        SET max_parallel_workers_per_gather=0;
        SET vexec.mode=off;
        CREATE TEMP TABLE t AS SELECT i, CASE
          WHEN i%67=0 THEN NULL
          WHEN i%3=0 THEN -2147483648 + i%19
          WHEN i%3=1 THEN 2147483647 - i%19
          ELSE i%257 - 128 END::int AS k FROM generate_series(1,4127) i;
        ANALYZE t""")
        for i, (keys, kind) in enumerate(cases()):
            items = ",".join("NULL" if k is None else str(k) for k in keys)
            array = f"'{{{items}}}'::{kind}[]"
            expr = f"k = ANY ({array})"
            query = (f"SELECT i, {expr}, k <> ALL ({array}), "
                     f"CASE WHEN i%127=0 THEN {expr} END FROM t ORDER BY i")
            filtered = f"SELECT k FROM t WHERE {expr} ORDER BY k"
            sql(s, "SET vexec.mode=off")
            expected = [sql(s, q) for q in (query, filtered)]
            for layout in ("postgres", "arrow"):
                sql(s, f"SET vexec.mode=force; SET vexec.batch_format={layout}; "
                       f"SET vexec.batch_rows={1024 << (i % 3)}")
                for q, ref in zip((query, filtered), expected):
                    if sql(s, q) != ref:
                        raise ValueError((layout, q))
                    count += 1
    print(f"{count} ordered comparisons matched PostgreSQL")


if __name__ == "__main__":
    main()
