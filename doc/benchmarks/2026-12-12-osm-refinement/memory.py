#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure prepared polygon reuse as work_mem changes."""
import argparse
import csv
import json
import os
from pathlib import Path
import runpy
import sys

base = Path(__file__).resolve().parent.parent / "2026-12-12-osm-spatial"
bench = runpy.run_path(str(base / "bench.py"))
sql = bench["sql"]
paired = bench["paired"]


def metrics(plan):
    if plan.get("Custom Plan Provider") == "SpatialBoxJoin":
        return [plan[key] for key in ("Prepared Build Rows", "Prepared Bytes", "Exact Predicate Tests")]
    for child in plan.get("Plans", []):
        found = metrics(child)
        if found:
            return found


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("--cpu", type=int, required=True)
    parser.add_argument("--pairs", type=int, default=21)
    args = parser.parse_args()
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["before", "after", "cpu", "pairs", "query", "work_mem_mb",
                  "before_ms", "after_ms", "reduction_pct", "before_p10", "before_p90",
                  "after_p10", "after_p90", "before_rows", "before_bytes", "before_exact",
                  "after_rows", "after_bytes", "after_exact"])
    with paired["connect"](args.before) as a, paired["connect"](args.after) as b:
        for session in (a, b):
            os.sched_setaffinity(int(sql(session, "SELECT pg_backend_pid()")), {args.cpu})
            sql(session, "SET jit=off; SET max_parallel_workers_per_gather=0")
            sql(session, (base / "controls.sql").read_text())
            sql(session, """UPDATE tile SET g=ST_Buffer(
                ST_SetSRID(ST_Point(id*4+1,1),4326),1,16); ANALYZE tile""")
        for name in ("pt", "mids"):
            query = bench["QUERIES"][name]
            for memory in (12, 16, 24):
                values = bench["compare"]((a, b), query, memory, args)
                counts = []
                for session in (a, b):
                    counts.extend(metrics(json.loads(sql(session, paired["EXPLAIN"] + query))[0]["Plan"]))
                out.writerow([args.before, args.after, args.cpu, args.pairs, name, memory,
                              *values[:7], *counts])
                sys.stdout.flush()


if __name__ == "__main__":
    main()
