#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Pair the current build and the experimental point refinement on identical SQL."""
import argparse
from contextlib import ExitStack
import csv
import json
import os
from pathlib import Path
import sys

from radius import paired, points, setup, sql, verify, within

# Every case compares full pair IDs with the native predicate on each server.
# No distance rewrites or planner switches in the measured statements.
cases = {
    "zero": (points + within.format(r=0), False),
    "local": (points + within.format(r=5000), True),
    "medium": (points + within.format(r=50000), True),
    "wide": (points + within.format(r=300000), True),
    "reverse": (points + "ST_DWithin(b.g,a.g,50000)", True),
    "semi": ("SELECT a.id FROM sites a WHERE EXISTS (SELECT FROM anchors b "
             "WHERE ST_DWithin(a.g,b.g,50000))", True),
    "anti": ("SELECT a.id FROM sites a WHERE NOT EXISTS (SELECT FROM anchors b "
             "WHERE ST_DWithin(a.g,b.g,50000))", True),
    "polygon": (points + "ST_DWithin(a.g,b.poly,5000)", False),
    "intersection": (points + "ST_Intersects(a.g,b.poly)", False),
    "indexed": (points + within.format(r=5000), False),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("--cpu", type=int, default=4)
    parser.add_argument("--pairs", type=int, default=21)
    parser.add_argument("--layout", choices=["arrow", "postgres"], default="postgres")
    parser.add_argument("--reverse", action="store_true")
    parser.add_argument("--plans", type=Path, required=True)
    parser.add_argument("--cases", nargs="+", choices=cases)
    args = parser.parse_args()
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow("case,round,first,matches,candidates,decisions,old_ms,new_ms,old_plan_ms,new_plan_ms".split(","))
    plans = {}
    with ExitStack() as stack:
        sessions = [stack.enter_context(paired["connect"](path)) for path in (args.before, args.after)]
        for s in sessions:
            os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
            sql(s, setup + f""";
                SET vexec.batch_format={args.layout};
                ALTER TABLE anchors ADD COLUMN poly geometry(Polygon,3857);
                UPDATE anchors SET poly=ST_Expand(g,5000);
                ANALYZE anchors""")
        for name, (pairs, active) in cases.items():
            if args.cases and name not in args.cases:
                continue
            query = f"SELECT count(*) FROM ({pairs}) AS hits"
            counts = []
            for s in sessions:
                sql(s, "SET vexec.mode=off")
                if name == "indexed":
                    sql(s, "CREATE INDEX ON sites USING gist(g)")
                sql(s, "CREATE TEMP TABLE oracle AS " + pairs)
                counts.append(int(sql(s, "SELECT count(*) FROM oracle")))
                sql(s, "SET vexec.mode=auto")
                verify(s, pairs)
                sql(s, "DROP TABLE oracle; SET vexec.mode=auto")
                if int(sql(s, query)) != counts[0] or counts[0] != counts[-1]:
                    raise ValueError((name, counts))
            for i in range(-3, args.pairs):
                first = (i + args.reverse) % 2
                docs = [None, None]
                for j in (first, 1-first):
                    docs[j] = json.loads(sql(sessions[j], paired["EXPLAIN"] + query))[0]
                    if i == 0:
                        plans[f"{name}-{j}"] = docs[j]
                left, right = [doc["Plan"]["Plans"][0] for doc in docs]
                n = left.get("Box Candidates", 0)
                decisions = right.get("Radius Decisions", 0)
                if (n != right.get("Box Candidates", 0) or (decisions > 0) != active or
                        left.get("Exact Predicate Tests", 0) != right.get("Exact Predicate Tests", 0) + decisions or
                        list(paired["nodes"](left)) != list(paired["nodes"](right))):
                    raise ValueError((name, left, right))
                out.writerow([name, i, first, counts[0], n, decisions,
                              *(doc[k] for k in ("Execution Time", "Planning Time") for doc in docs)])
            sys.stdout.flush()
    args.plans.write_text(json.dumps(plans, indent=1) + "\n")


if __name__ == "__main__":
    main()
