#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check fresh Thailand CTAS, including the cost of gathering line statistics."""
import argparse
from contextlib import ExitStack
import csv
import json
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-osm-spatial"))
from load import COPY, CTAS, paired, sql


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("--pairs", type=int, default=13)
    args = parser.parse_args()
    # Independent transactions keep statistics and settings local to each arm.
    cases = [("before", args.before), ("after", args.after),
             ("no_loop", args.after), ("line_stats", args.after)]
    with ExitStack() as stack:
        sessions = {}
        expected = None
        for case, host in cases:
            s = stack.enter_context(paired["connect"](host))
            sessions[case] = s
            # Each session creates its own permanent staging tables in the
            # transaction, just as the loader does. Avoid catalog lock waits.
            setup = COPY.replace("BEGIN;", f"BEGIN; CREATE SCHEMA bench_{case}; "
                                 f"SET LOCAL search_path=bench_{case},public;")
            sql(s, setup + "SET LOCAL work_mem='128MB'")
            if expected is None:
                sql(s, CTAS)
                expected = sorted(sql(s, "TABLE assigned").splitlines())
                sql(s, "DROP TABLE assigned")
            sql(s, "SET LOCAL vexec.mode=auto")
            if case == "line_stats":
                sql(s, "ANALYZE staged(linestring)")
            if case == "no_loop":
                sql(s, "SET LOCAL enable_nestloop=off")
            sql(s, CTAS)
            if sorted(sql(s, "TABLE assigned").splitlines()) != expected:
                raise ValueError(f"{case} differs from native PostGIS")
            sql(s, "DROP TABLE assigned")
        out = csv.writer(sys.stdout, lineterminator="\n")
        out.writerow(["case", "round", "rows", "stats_wall_ms", "planning_ms",
                      "execution_ms", "total_wall_ms", "plan"])
        for i in range(-2, args.pairs):
            order = list(sessions)
            if i % 2:
                order.reverse()
            for case in order:
                s = sessions[case]
                start = time.monotonic_ns()
                stats = 0
                if case == "line_stats":
                    sql(s, "ANALYZE staged(linestring)")
                    stats = (time.monotonic_ns() - start) / 1e6
                result = sql(s, paired["EXPLAIN"] + CTAS)
                elapsed = (time.monotonic_ns() - start) / 1e6
                entry = json.loads(result)[0]
                sql(s, "DROP TABLE assigned")
                if i >= 0:
                    out.writerow([case, i, len(expected), round(stats, 3), entry["Planning Time"],
                                  entry["Execution Time"], round(elapsed, 3),
                                  " ".join(paired["nodes"](entry["Plan"]))])
            sys.stdout.flush()
        for s in sessions.values():
            sql(s, "ROLLBACK")


if __name__ == "__main__":
    main()
