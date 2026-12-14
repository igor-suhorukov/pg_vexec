#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Alternate two builds on the same SQL, checking each pair of result sets."""
import argparse
from contextlib import ExitStack
import csv
import json
import os
from pathlib import Path
import sys

from radius import distance, grid, paired, points, setup, sql, verify, within

# Name, fixture, smaller sites table, index, predicate, expected box join.
DISTANCE = [
    ("local", setup, False, False, distance.format(r=5000), True),
    ("medium", setup, False, False, distance.format(r=50000), True),
    ("wide", setup, False, False, distance.format(r=300000), True),
    ("all", setup, False, False, distance.format(r=2000000), False),
    ("commuted", setup, False, False, "5000 >= ST_Distance(b.g,a.g)", True),
    ("grid", grid, False, False, distance.format(r=5000), True),
    ("grid_all", grid, False, False, distance.format(r=200000), False),
    ("indexed", setup, False, True, distance.format(r=5000), True),
]
SMALL = [
    ("small_distance", setup, True, False, distance.format(r=5000), True),
    ("small_within", setup, True, False, within.format(r=5000), True),
    ("small_medium", setup, True, False, within.format(r=50000), True),
    ("small_all", setup, True, False, within.format(r=2000000), False),
    ("small_index", setup, True, True, within.format(r=5000), True),
    ("small_grid", grid, True, False, within.format(r=5000), True),
]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("before")
    p.add_argument("after")
    p.add_argument("--cpu", type=int, default=4)
    p.add_argument("--pairs", type=int, default=12)
    p.add_argument("--reverse", action="store_true")
    p.add_argument("--stage", choices=["distance", "small", "both"], default="both")
    p.add_argument("--plans", type=Path, required=True)
    args = p.parse_args()
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow("case,round,first,matches,candidates,old_ms,new_ms,old_plan_ms,new_plan_ms".split(","))
    plans = {}
    cases = {"distance": DISTANCE, "small": SMALL, "both": DISTANCE + SMALL}[args.stage]
    with ExitStack() as stack:
        sessions = [stack.enter_context(paired["connect"](path)) for path in (args.before, args.after)]
        for s in sessions:
            os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
        for name, ddl, small, index, condition, tree in cases:
            matches = []
            query = points + condition
            count = "SELECT count(*) FROM sites a JOIN anchors b ON " + condition
            for s in sessions:
                sql(s, "BEGIN;" + ddl)
                if small:
                    sql(s, """DELETE FROM sites WHERE id > (SELECT id FROM sites
                           ORDER BY id OFFSET 4095 LIMIT 1); ANALYZE sites""")
                if index:
                    sql(s, "CREATE INDEX ON sites USING gist(g)")
                sql(s, "CREATE TEMP TABLE oracle AS " + query)
                matches.append(int(sql(s, "SELECT count(*) FROM oracle")))
                sql(s, "SET LOCAL vexec.mode=auto")
                verify(s, query)
                sql(s, "DROP TABLE oracle; SET LOCAL vexec.mode=auto")
                if int(sql(s, count)) != matches[0] or matches[0] != matches[-1]:
                    raise ValueError((name, matches))
            for i in range(-3, args.pairs):
                first = (i + args.reverse) % 2
                docs = [None, None]
                for j in (first, 1-first):
                    docs[j] = json.loads(sql(sessions[j], paired["EXPLAIN"] + count))[0]
                    if i == 0:
                        plans[f"{name}-{j}"] = docs[j]
                    join = docs[j]["Plan"]["Plans"][0]
                    if (join.get("Custom Plan Provider") == "SpatialBoxJoin") != (j == 1 and tree):
                        raise ValueError((name, j, join))
                    if int(join["Actual Rows"]) != matches[0]:
                        raise ValueError((name, join))
                out.writerow([name, i, first, matches[0], docs[1]["Plan"]["Plans"][0].get("Box Candidates", ""),
                              *(doc[k] for k in ("Execution Time", "Planning Time") for doc in docs)])
                sys.stdout.flush()
            for s in sessions:
                sql(s, "ROLLBACK")
    args.plans.write_text(json.dumps(plans, indent=1) + "\n")


if __name__ == "__main__":
    main()
