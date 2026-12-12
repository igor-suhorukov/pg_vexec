#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare generated constant LIKE patterns with native PostgreSQL."""
import argparse
import random

from paired import connect, sql


def check(server, seed):
    rng = random.Random(seed)
    alphabet = "aabc💡Ж"

    def string(limit):
        return "".join(rng.choices(alphabet, k=rng.randrange(limit)))

    values = [string(18) for _ in range(1061)]
    patterns = ["%".join(string(4) for _ in range(rng.randrange(2, 7))) for _ in range(160)]
    # Values and patterns contain only the fixed alphabet and percent signs.
    rows = [f"({i},'{s}')" if i % 23 else f"({i},NULL)" for i, s in enumerate(values)]
    sql(server, "SET vexec.mode=off; SET vexec.batch_rows=1024; "
                "CREATE TEMP TABLE fuzz (i int,t text); "
                "INSERT INTO fuzz VALUES " + ",".join(rows) + "; ANALYZE fuzz")
    comparisons = 0
    for pattern in patterns:
        query = (f"SELECT i,t LIKE '{pattern}',t NOT LIKE '{pattern}',"
                 f"CASE WHEN i%3=1 THEN t LIKE '{pattern}' END "
                 "FROM fuzz WHERE i%7<>0 ORDER BY i")
        sql(server, "SET vexec.mode=off")
        expected = sql(server, query)
        sql(server, "SET vexec.mode=force")
        for layout in ("datum", "view", "offsets"):
            sql(server, f"SET vexec.batch_varlena_layout={layout}")
            if sql(server, query) != expected:
                raise ValueError(f"LIKE mismatch for {pattern!r} in {layout} with seed {seed}")
            comparisons += 1
    print(f"Passed {comparisons} LIKE comparisons with seed {seed}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket", help="socket directory of a preloaded UTF-8 server")
    parser.add_argument("--seed", type=int, default=121219)
    args = parser.parse_args()
    with connect(args.socket) as server:
        check(server, args.seed)
