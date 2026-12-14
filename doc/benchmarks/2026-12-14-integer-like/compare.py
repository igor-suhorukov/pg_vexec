#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Paired integer LIKE measurements with native result checks."""
from contextlib import ExitStack
import argparse
import csv
import json
import os
from pathlib import Path
import runpy
from statistics import median

base = Path(__file__).resolve().parents[1]
driver = runpy.run_path(str(base / "2026-12-12-expressions-and-aggregates/paired.py"))
sql = driver["sql"]
setup = """
SET jit=off;
SET vexec.mode=off;
SET vexec.batch_format={layout};
SET max_parallel_workers_per_gather={workers};
BEGIN;
CREATE {scope} TABLE ints AS
SELECT i AS id, (i%65536-32768)::int2 AS s, i%37 AS w,
       CASE WHEN i%13<>0 THEN i*100000000003::bigint-81100000011371 END AS b,
       CASE WHEN i%17<>0 THEN i-{mid} END AS n, repeat(md5(i::text),4) payload
FROM generate_series(1,{rows}) i;
CREATE UNIQUE INDEX ON ints(id);
ANALYZE ints;
"""

# Equivalent SQL alternatives on the positive id fixture only.
screen = {
    "suffix": ("id::text LIKE '%7'", "id%10=7"),
    "suffix3": ("id::text LIKE '%123'", "id%1000=123"),
    "exact": ("id::text LIKE '77123'", "id=77123"),
    "contains": ("id::text LIKE '%7%'", " OR ".join(f"id/{10**i}%10=7" for i in range(7))),
}
queries = {k: f"SELECT sum(id) FROM ints WHERE {pair[0]}" for k, pair in screen.items()}
for name, pattern in [("suffix", "%07"), ("contains", "%07%"), ("exact", "-17")]:
    for col in ("s", "n", "b"):
        queries[name+"_"+col] = f"SELECT sum(w) FROM ints WHERE {col}::text LIKE '{pattern}'"
    queries[name+"_not"] = f"SELECT sum(w) FROM ints WHERE n::text NOT LIKE '{pattern}'"
    queries[name+"_expr"] = f"SELECT count(*) FILTER(WHERE n::text LIKE '{pattern}') FROM ints"
    queries[name+"_negative"] = "SELECT sum(id) FROM ints WHERE n::text LIKE '" + {
        "suffix": "%17", "contains": "%17%", "exact": "-177"}[name] + "'"
queries.update({
    "contains3": "SELECT sum(id) FROM ints WHERE id::text LIKE '%123%'",
    "prefix": "SELECT sum(id) FROM ints WHERE id::text LIKE '12%'",
    "prefix_neg": "SELECT sum(w) FROM ints WHERE n::text LIKE '-1%'",
    "complex": "SELECT sum(id) FROM ints WHERE id::text LIKE '%7x%'",
    "wild": "SELECT sum(id) FROM ints WHERE id::text LIKE '%7_1%'",
    "text": "SELECT count(*) FROM ints WHERE payload LIKE '%abc%'",
    "modulo": "SELECT sum(id) FROM ints WHERE id%1000=123",
    "scan": "SELECT sum(id) FROM ints",
    "lookup": "SELECT sum(w) FROM ints WHERE id=77123",
})


def nodes(doc):
    return "/".join(driver["nodes"](doc["Plan"]))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("before")
    p.add_argument("after")
    p.add_argument("output", type=Path)
    p.add_argument("--cpu", type=int, default=4)
    p.add_argument("--workers", type=int, default=0)
    p.add_argument("--pairs", type=int, default=21)
    p.add_argument("--rows", type=int, default=150000)
    p.add_argument("--layout", choices=["postgres", "arrow"], default="postgres")
    p.add_argument("--reverse", action="store_true")
    p.add_argument("--queries", choices=queries, nargs="+")
    p.add_argument("--full-stats", action="store_true",
                   help="raise statistics target to sample the whole 150k-row fixture")
    p.add_argument("--stage", choices=["screen", "suffix", "contains", "exact", "all"], default="all")
    args = p.parse_args()
    cases = [k for k in queries if args.stage == "all" or k.startswith(args.stage)
             or k in ("prefix", "prefix_neg", "complex", "wild", "text", "modulo", "scan", "lookup")]
    if args.stage == "screen":
        assert args.rows < 10000000
        cases = list(screen)
    if args.queries:
        assert args.stage == "all"
        cases = args.queries
    plans = {}
    with ExitStack() as stack:
        sessions = [stack.enter_context(driver["connect"](s)) for s in (args.before, args.after)]
        for session in sessions:
            if args.full_stats:
                sql(session, f"SET default_statistics_target={max(100, (args.rows+299)//300)}")
            if not args.workers:
                os.sched_setaffinity(int(sql(session, "SELECT pg_backend_pid()")), {args.cpu})
            sql(session, setup.format(rows=args.rows, mid=args.rows//2, layout=args.layout,
                                      workers=args.workers, scope="" if args.workers else "TEMP"))
        out = csv.writer(stack.enter_context(args.output.with_suffix(".csv").open("w")), lineterminator="\n")
        out.writerow("case,round,first,old_ms,new_ms,old_plan_ms,new_plan_ms".split(","))
        for k in cases:
            q = [queries[k]] * 2
            if args.stage == "screen":
                q[1] = "SELECT sum(id) FROM ints WHERE " + screen[k][1]
            sql(sessions[0], "SET LOCAL vexec.mode=off")
            native = sql(sessions[0], q[0])
            for j, session in enumerate(sessions):
                sql(session, "SET LOCAL vexec.mode=auto")
                if sql(session, q[j]) != native:
                    raise ValueError((k, j, "differs from native"))
            times = []
            for i in range(-3, args.pairs):
                first = (i + args.reverse) % 2
                docs = [None, None]
                for j in (first, 1-first):
                    docs[j] = json.loads(sql(sessions[j], driver["EXPLAIN"]+q[j]))[0]
                if i == 0:
                    plans[k] = docs
                sample = [d[key] for key in ("Execution Time", "Planning Time") for d in docs]
                out.writerow([k, i, first, *sample])
                if i >= 0:
                    times.append(sample)
            print(k, *(round(median(x), 3) for x in list(zip(*times))[:2]),
                  round(median(a/b for a,b,*_ in times), 2), *map(nodes, plans[k]), flush=True)
        for session in sessions:
            sql(session, "ROLLBACK")
    args.output.with_suffix(".json").write_text(json.dumps(plans, indent=1)+"\n")


if __name__ == "__main__":
    main()
