#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Time the OSM way assignment on two local servers. See README.md."""
import argparse
import csv
import json
import os
from pathlib import Path
import runpy
import statistics
import sys

HERE = Path(__file__).resolve().parent
paired = runpy.run_path(str(HERE.parent / "2026-12-12-expressions-and-aggregates/paired.py"))
sql = paired["sql"]
CONTROLS = ("scratch", "mids", "pt")
QUERIES = {
    "pairs": "TABLE pairs",
    "loader": "TABLE loader",
    "centres": """SELECT w.id,h.id FROM preimport_ways_32767 w
                  JOIN h3_3_bounds_complex h ON ST_Intersects(h.bounds,w.centre)""",
    "bbox": """SELECT count(*) FROM preimport_ways_32767 w
               WHERE w.linestring && ST_MakeEnvelope(96,10,99,15,4326)""",
    "coord": "SELECT avg(ST_X(centre)),avg(ST_Y(centre)) FROM preimport_ways_32767",
}
for name, table in (("fresh", "unanalysed"), ("delta", "preimport_ways_32767")):
    where = " WHERE h3_3=32767" if name == "delta" else ""
    QUERIES[name] = f"""SELECT wl.id, h3b.id h3_3 FROM {table} wl
        JOIN h3_3_bounds_complex h3b ON ST_Intersects(wl.linestring,h3b.bounds){where}"""
    QUERIES[name + "_loader"] = f"""SELECT id,array_agg(h3_3 ORDER BY h3_3)
        FROM ({QUERIES[name]} UNION SELECT id,unnest(h3_3_multi_regions)
              FROM {table}{where}) a GROUP BY id"""
for name in CONTROLS:
    QUERIES[name] = f"SELECT count(*) FROM tile a JOIN {name} b ON ST_Intersects(a.g,b.g)"


def compare(sessions, query, memory, args):
    results = []
    for session in sessions:
        sql(session, f"SET work_mem='{memory}MB'; SET vexec.mode=auto")
        results.append(sorted(sql(session, query).splitlines()))
    sql(sessions[0], "SET vexec.mode=off")
    native = sorted(sql(sessions[0], query).splitlines())
    sql(sessions[0], "SET vexec.mode=auto")
    if any(result != native for result in results):
        raise ValueError(f"result differs from native execution for {query}")

    times = [[], []]
    plans = [set(), set()]
    for i in range(-2, args.pairs):
        for j in (i % 2, 1 - i % 2):
            entry = json.loads(sql(sessions[j], paired["EXPLAIN"] + query))[0]
            plans[j].add(" ".join(paired["nodes"](entry["Plan"])))
            if i >= 0:
                times[j].append(entry["Execution Time"])
    before, after = map(statistics.median, times)
    return [before, after, round(100 * (1 - after / before), 2),
            *paired["bounds"](times[0]), *paired["bounds"](times[1]),
            *(" / ".join(sorted(nodes)) for nodes in plans)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("--cpu", type=int, required=True)
    parser.add_argument("--pairs", type=int, default=25)
    parser.add_argument("--layout", choices=["postgres", "arrow"], default="postgres")
    parser.add_argument("--queries", nargs="+", default=list(QUERIES),
                        help="query names with optional work_mem in MB, e.g. loader:4")
    args = parser.parse_args()
    if args.pairs < 1:
        parser.error("pairs must be positive")
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["before", "after", "cpu", "pairs", "query", "before_ms", "after_ms",
                  "reduction_pct", "before_p10", "before_p90", "after_p10", "after_p90",
                  "before_plan", "after_plan"])
    with paired["connect"](args.before) as a, paired["connect"](args.after) as b:
        for session in (a, b):
            os.sched_setaffinity(int(sql(session, "SELECT pg_backend_pid()")), {args.cpu})
            sql(session, "SET jit=off; SET max_parallel_workers_per_gather=0;"
                f"SET vexec.batch_format={args.layout}")
            if any(q.partition(":")[0] in CONTROLS for q in args.queries):
                sql(session, (HERE / "controls.sql").read_text())
        for key in args.queries:
            name, _, memory = key.partition(":")
            values = compare((a, b), QUERIES[name], int(memory or 128), args)
            out.writerow([args.before, args.after, args.cpu, args.pairs, key, *values])
            sys.stdout.flush()


if __name__ == "__main__":
    main()
