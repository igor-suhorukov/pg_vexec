#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Study H3 join selection across probe sizes on cloned regional fixtures."""
import argparse
import csv
import json
import os
from pathlib import Path
import runpy
import statistics
import sys

paired = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                            "2026-12-12-expressions-and-aggregates/paired.py"))
sql = paired["sql"]
QUERY = """SELECT t.id,h.id FROM t JOIN h3_3_bounds_complex h
           ON ST_Intersects(t.linestring,h.bounds)"""


def measure(sessions, args):
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["city", "n", "before_ms", "after_ms", "plan_before", "plan_after",
                  "est_build", "rows_build", "before_plan_ms", "after_plan_ms"])
    for s in sessions:
        os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
        sql(s, "SET synchronize_seqscans=off; SET max_parallel_workers_per_gather=0")
    for city in ("berlin", "moscow", "thailand"):
        for n in (1, 4, 16, 64, 256, 1024, 4096, 5292, 8192):
            if city == "berlin" and n > 5292:
                continue
            for s in sessions:
                # The same physical prefix of each cloned heap, in serial scan order.
                sql(s, f"""SET vexec.mode=off; DROP TABLE IF EXISTS pg_temp.t;
                        CREATE TEMP TABLE t AS SELECT * FROM {city} LIMIT {n};
                        ANALYZE t; SET vexec.mode=auto""")
            if args.lower_threshold:
                sql(sessions[1], "SET vexec.min_rows=1")
            sql(sessions[0], "SET vexec.mode=off")
            expected = sorted(sql(sessions[0], QUERY).splitlines())
            for s in sessions:
                sql(s, "SET vexec.mode=auto")
                if sorted(sql(s, QUERY).splitlines()) != expected:
                    raise ValueError(f"results changed for {city} {n}")
            execution = [[], []]
            planning = [[], []]
            plans = [None, None]
            for i in range(-2, args.pairs):
                for j in (i % 2, 1 - i % 2):
                    entry = json.loads(sql(sessions[j], paired["EXPLAIN"] + QUERY))[0]
                    plans[j] = entry["Plan"]
                    if i >= 0:
                        execution[j].append(entry["Execution Time"])
                        planning[j].append(entry["Planning Time"])
            inner = plans[1]["Plans"][1]
            out.writerow([city, n, *map(statistics.median, execution),
                          *(" ".join(paired["nodes"](node)) for node in plans),
                          inner["Plan Rows"], inner["Actual Rows"], *map(statistics.median, planning)])
            sys.stdout.flush()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("--cpu", type=int, default=5)
    parser.add_argument("--pairs", type=int, default=15)
    parser.add_argument("--lower-threshold", action="store_true")
    args = parser.parse_args()
    with paired["connect"](args.before) as a, paired["connect"](args.after) as b:
        measure((a, b), args)
