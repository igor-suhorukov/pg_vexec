#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare vector integer quotient and remainder with native PostgreSQL."""
import argparse
import json
import random

from bench import paired


SETUP = """
SET vexec.mode=off;
SET max_parallel_workers_per_gather=0;
SET work_mem='128MB';
SET jit=off;
SET vexec.batch_rows=1024;
CREATE TEMP TABLE nums AS
SELECT i,
  CASE i%101 WHEN 0 THEN NULL WHEN 1 THEN -32768 WHEN 2 THEN 32767
    ELSE hashint4(i)%32768 END::int2 a2,
  CASE i%101 WHEN 0 THEN NULL WHEN 1 THEN -2147483648 WHEN 2 THEN 2147483647
    ELSE hashint4(i) END::int4 a4,
  CASE i%101 WHEN 0 THEN NULL WHEN 1 THEN -9223372036854775808
    WHEN 2 THEN 9223372036854775807 ELSE hashint8extended(i,42) END::int8 a8
FROM generate_series(1,4109) i;
CREATE TEMP TABLE shorts AS SELECT i,i::int2 a2 FROM generate_series(-32768,32767) i;
ANALYZE nums;
ANALYZE shorts;
"""


def check(session, table, expressions):
    for start in range(0, len(expressions), 24):
        cols = expressions[start:start + 24]
        query = "SELECT i," + ",".join(f"{e} AS v{k}" for k, e in enumerate(cols)) + f" FROM {table}"
        paired.sql(session, "SET vexec.mode=off; CREATE TEMP TABLE expected AS " + query)
        paired.sql(session, "SET vexec.mode=force")
        plan = json.loads(paired.sql(session, "EXPLAIN (VERBOSE,FORMAT JSON) " + query))[0]["Plan"]
        if (plan.get("Custom Plan Provider") != "VecScan" or plan["Fallback Steps"] or
                plan["Kernel Steps"] < len(cols)):
            raise AssertionError(f"Expected vector kernels: {plan}")
        paired.sql(session, "CREATE TEMP TABLE actual AS " + query)
        diff = paired.sql(session, """
            SET vexec.mode=off;
            (TABLE expected EXCEPT ALL TABLE actual)
            UNION ALL (TABLE actual EXCEPT ALL TABLE expected) LIMIT 2""")
        if diff:
            raise AssertionError(f"Mismatch for {query}: {diff}")
        paired.sql(session, "DROP TABLE actual,expected")
    return len(expressions)


def expressions(width, exhaustive=False):
    limit = 1 << (width * 8 - 1)
    rng = random.Random(191212 + width)
    divisors = {-limit, -limit + 1, -97, -64, -7, -3, -2, -1, 1, 2, 3, 7, 64, 97, limit - 1}
    if not exhaustive:
        divisors.update(rng.randrange(-limit, limit) for _ in range(40))
        divisors.update(sign * ((1 << k) + delta)
                        for sign in (-1, 1) for k in range(1, width * 8 - 1)
                        for delta in (-1, 0, 1))
    for d in sorted(divisors - {0}):
        divisor = f"({d})::int{width}"
        yield f"a{width}%{divisor}"
        for left in ([2] if exhaustive else [2, 4, 8]):
            x = f"a{left}"
            if d == -1 and left >= width:
                x = f"nullif({x},({-(1 << (left * 8 - 1))})::int{left})"
            yield f"{x}/{divisor}"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    args = parser.parse_args()
    with paired.connect(args.socket) as session:
        paired.sql(session, SETUP)
        for layout in ("postgres", "arrow"):
            paired.sql(session, "SET vexec.batch_format=" + layout)
            n = sum(check(session, "nums", list(expressions(w))) for w in (2, 4, 8))
            n += check(session, "shorts", list(expressions(2, exhaustive=True)))
            print(f"{layout} passed {n} expressions")
