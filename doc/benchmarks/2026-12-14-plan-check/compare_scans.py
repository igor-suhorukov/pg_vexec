#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare automatic plans including cases where the scan node changes."""
import argparse
from contextlib import ExitStack
import csv
import json
import os
from pathlib import Path
import runpy
import statistics
import sys

base = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument("baseline")
p.add_argument("candidate")
p.add_argument("workload", choices=["general", "spatial", "width"])
p.add_argument("--pairs", type=int, default=21)
p.add_argument("--cpu", type=int, default=4)
p.add_argument("--reverse", action="store_true")
p.add_argument("--rows", type=int, default=150000)
p.add_argument("--layout", choices=["postgres", "arrow"], default="postgres")
p.add_argument("--workers", type=int, default=0)
p.add_argument("--queries", nargs="+")
p.add_argument("--mode", choices=["auto", "force", "off"], default="auto")
p.add_argument("--raw", type=Path)
p.add_argument("--candidate-convert-cost", type=float)
args = p.parse_args()
source = ("2026-12-13-duckdb-in/spatial.py" if args.workload == "spatial"
          else "2026-12-12-aggregate-kernels/bench.py")
paired = runpy.run_path(str(base / source))["paired"]
sql = paired.sql
setup = paired.SETUP.format(rows=args.rows, target=max(100, (args.rows+299)//300),
                            payload="repeat(md5(i::text),4)")
queries = {k: v for k, v in paired.ALL_QUERIES.items() if k not in paired.SMALLINT_SERIES}
if args.workload == "width":
    setup = f"""
    SET jit=off;
    SET vexec.mode=off;
    SET max_parallel_workers_per_gather={args.workers};
    BEGIN;
    CREATE TABLE sums AS SELECT i a,i%31 b,i%99 c,i%1001 d,i%17 e,
           i%71 f,i%113 g,i%541 h FROM generate_series(1,{args.rows}) i;
    ANALYZE sums;
    """
    queries = {f"sum{n}": "SELECT " + ",".join(f"sum({c})" for c in "abcdefgh"[:n]) +
               " FROM sums" for n in range(1, 9)}

with ExitStack() as stack:
    sessions = [stack.enter_context(paired.connect(s)) for s in (args.baseline, args.candidate)]
    for index, s in enumerate(sessions):
        if not args.workers:
            os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
        ddl = setup
        if args.workload == "width" and args.baseline == args.candidate:
            ddl = setup.replace("BEGIN;", f"BEGIN; CREATE SCHEMA arm{index}; "
                                f"SET LOCAL search_path=arm{index},public;")
        sql(s, ddl + f"SET vexec.batch_format={args.layout}; SET vexec.mode={args.mode}")
    if args.candidate_convert_cost is not None:
        if args.workload != "width":
            sql(sessions[1], "BEGIN")
        sql(sessions[1], f"SET LOCAL vexec.convert_cost={args.candidate_convert_cost}")
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["layout", "mode", "rows", "workers", "query", "pairs", "old_plan", "new_plan",
                  "old_ms", "new_ms", "paired_ratio", "wins", "old_planning_ms", "new_planning_ms"])
    if args.raw:
        raw = csv.writer(stack.enter_context(args.raw.open("w")), lineterminator="\n")
        raw.writerow(["query", "round", "first", "old_ms", "new_ms", "old_planning_ms",
                      "new_planning_ms", "old_cost", "new_cost"])
    for name in args.queries or queries:
        q = queries[name].format(rows=args.rows, point=max(1, args.rows // 2), groups=128)
        answers = [sorted(sql(s, q).splitlines()) for s in sessions]
        if answers[0] != answers[1]:
            raise ValueError(f"{name} differs between builds")
        plans = [set(), set()]
        timing = []
        for i in range(-3, args.pairs):
            first = (i + args.reverse) % 2
            docs = [None, None]
            for j in (first, 1-first):
                docs[j] = json.loads(sql(sessions[j], paired.EXPLAIN + q))[0]
                plans[j].add(" ".join(paired.nodes(docs[j]["Plan"])))
            if i >= 0:
                sample = [doc[key] for key in ("Execution Time", "Planning Time") for doc in docs]
                timing.append(sample)
                if args.raw:
                    raw.writerow([name, i, first, *sample, *(d["Plan"]["Total Cost"] for d in docs)])
        if args.workload == "width" or plans[0] != plans[1] or args.queries:
            sql(sessions[0], "SET vexec.mode=off")
            if sorted(sql(sessions[0], q).splitlines()) != answers[0]:
                raise ValueError(f"{name} differs from native")
            sql(sessions[0], f"SET vexec.mode={args.mode}")
        ratios = [b/a for a, b, *_ in timing if a]
        medians = list(map(statistics.median, zip(*timing)))
        out.writerow([args.layout, args.mode, args.rows, args.workers, name, args.pairs,
                      *("|".join(sorted(paths)) for paths in plans), *medians[:2],
                      round(statistics.median(ratios), 5), sum(r < 1 for r in ratios), *medians[2:]])
        sys.stdout.flush()
    if args.candidate_convert_cost is not None and args.workload != "width":
        sql(sessions[1], "ROLLBACK")
    if args.workload == "width":
        for s in sessions:
            sql(s, "ROLLBACK")
