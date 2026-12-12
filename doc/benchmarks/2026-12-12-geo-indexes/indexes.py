#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Time complete spatial queries, alternating pinned backends on cloned fixtures."""
import argparse
from contextlib import ExitStack
import csv
import json
import os
from pathlib import Path
import runpy
from statistics import median
import sys

HERE = Path(__file__).resolve().parent
osm = runpy.run_path(str(HERE.parent / "2026-12-12-osm-spatial/bench.py"))
paired = osm["paired"]
sql = paired["sql"]


SHAPES = {"horizontal": "shuffled", "vertical": "shuffled", "strip": "strip",
          "shifted": "shifted", "spans": "spans",
          "hprobe": "shuffled", "vprobe": "shuffled"}
TILES = {t + suffix: t + "_tiles" for t in ("square", "decimal")
         for suffix in ("", "_centres", "_radius")}


def walk(node):
    yield node
    for child in node.get("Plans", []):
        yield from walk(child)


def measure(sessions, args, case, query, mode="auto", memory=128):
    for s in sessions:
        sql(s, f"SET work_mem='{memory}MB'; SET vexec.mode={mode}")
    a = sessions[0]
    sql(a, "SET vexec.mode=off")
    # Give native PostGIS a GiST path for the reference. Remove it before timing.
    ref = None
    if query.startswith("TABLE tree_"):
        ref = {"uniform": "mesh", "skew": "clustered", "wide": "wide", **SHAPES, **TILES}.get(case, "shuffled")
    elif case in osm["CONTROLS"]:
        ref = "tile"
    if ref:
        sql(a, f"BEGIN; CREATE INDEX ON {ref} USING gist(g)")
    native = sorted(sql(a, query).splitlines())
    if ref:
        sql(a, "ROLLBACK")
    sql(a, f"SET vexec.mode={mode}")
    for s in sessions:
        if native != sorted(sql(s, query).splitlines()):
            raise ValueError(f"{case} disagrees with native PostGIS")
    times = [[] for _ in sessions]
    plans = [set() for _ in sessions]
    for r in range(-2, args.pairs):
        for j in ((0, 1) if r % 2 == 0 else (1, 0)):
            entry = json.loads(sql(sessions[j], paired["EXPLAIN"] + query))[0]
            nodes = list(walk(entry["Plan"]))
            field = {k: v for node in nodes for k, v in node.items()}
            plans[j].add((" ".join(paired["nodes"](entry["Plan"])),
                          field.get("Extent Index", field.get("Index Name", "")),
                          field.get("Extent Index Searches", 0),
                          field.get("Box Candidates", ""), field.get("Exact Predicate Tests", ""),
                          field.get("Grid Blocks", ""), field.get("Hilbert Blocks", "")))
            if r >= 0:
                times[j].append(entry["Execution Time"])
    if any(len(plan) != 1 for plan in plans):
        raise RuntimeError(f"{case} changed plans during measurement")
    before, after = map(median, times)
    return [case, mode, memory, len(native), before, after, round(100*(1-after/before), 2),
            *paired["bounds"](times[0]), *paired["bounds"](times[1]),
            *plans[0].pop(), *plans[1].pop()]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("--cpu", type=int, required=True)
    parser.add_argument("--pairs", type=int, default=15)
    parser.add_argument("--layout", choices=["postgres", "arrow"], default="postgres")
    parser.add_argument("--test", choices=["indexes", "trees", "builds", "shapes", "tiles"], default="indexes")
    parser.add_argument("--side", type=int, choices=(64, 128, 256), default=128,
                        help="Number of tiles per axis for --test tiles")
    parser.add_argument("--queries", nargs="+")
    args = parser.parse_args()
    if args.pairs < 1:
        parser.error("--pairs must be positive")
    out = csv.writer(sys.stdout, lineterminator="\n")
    metrics = ["plan", "index", "searches", "candidates", "exact", "grid", "hilbert"]
    out.writerow(["before", "after", "cpu", "pairs", "layout", "case", "mode", "memory_mb",
                  "rows", "before_ms", "after_ms", "saved_pct", "before_p10", "before_p90",
                  "after_p10", "after_p90", *("before_" + k for k in metrics),
                  *("after_" + k for k in metrics)])
    with ExitStack() as stack:
        sessions = [stack.enter_context(paired["connect"](h)) for h in (args.before, args.after)]
        for s in sessions:
            os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
            sql(s, f"SET jit=off; SET max_parallel_workers_per_gather=0;"
                   f"SET vexec.batch_format={args.layout}; SET vexec.mode=off")

        def run(name, query, **kwargs):
            if args.queries and name not in args.queries:
                return
            out.writerow([args.before, args.after, args.cpu, args.pairs, args.layout,
                          *measure(sessions, args, name, query, **kwargs)])
            sys.stdout.flush()

        if args.test in ("shapes", "tiles"):
            for s in sessions:
                if args.test == "shapes":
                    sql(s, (HERE / "trees.sql").read_text())
                setup = (HERE / f"{args.test}.sql").read_text()
                sql(s, setup.format(side=args.side))
            for name in (SHAPES if args.test == "shapes" else TILES):
                run(name, f"TABLE tree_{name}")
            return

        if args.test == "builds":
            for s in sessions:
                sql(s, (HERE / "trees.sql").read_text())
            for name in ("uniform", "scattered", "skew", "wide", "radius", "diagonal"):
                run(name, f"TABLE tree_{name}", memory=8)
            return

        if args.test == "trees":
            for s in sessions:
                sql(s, (HERE / "trees.sql").read_text())
                sql(s, (HERE.parent / "2026-12-12-osm-spatial/controls.sql").read_text())
            for name in ("uniform", "scattered", "skew", "wide", "radius", "diagonal", "dense"):
                run(name, f"TABLE tree_{name}")
            for name in ("pairs", "fresh", "loader", "centres", "pt", "scratch", "mids"):
                run(name, osm["QUERIES"][name])
            run("spill", osm["QUERIES"]["pairs"], memory=4)
            return

        # Take DDL locks in the same order even in the reverse comparison.
        ordered = sorted(zip((args.before, args.after), sessions), key=lambda pair: pair[0])
        for index in ("spgist", "gist", "both"):
            for _, s in ordered:
                sql(s, "BEGIN; SET LOCAL lock_timeout='30s'")
                if index == "spgist":
                    sql(s, "DROP INDEX h3_3_bounds_bbox_complex_bounds_idx")
                if index != "gist":
                    sql(s, "CREATE INDEX sp_cells ON h3_3_bounds_complex USING spgist(bounds)")
            for name in ("pairs", "loader", "centres"):
                run(index + "_" + name, osm["QUERIES"][name])
            if index == "spgist":
                run("spgist_spill", "TABLE pairs", memory=4)
                run("spgist_force", "TABLE pairs", mode="force")
                run("spgist_off", "TABLE pairs", mode="off")
            for s in sessions:
                sql(s, "ROLLBACK")


if __name__ == "__main__":
    main()
