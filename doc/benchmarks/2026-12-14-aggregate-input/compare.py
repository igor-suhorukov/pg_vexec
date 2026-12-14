#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check against native SQL, then alternate two modes or two builds."""
import argparse
from contextlib import ExitStack
import csv
import json
import os
from pathlib import Path
import runpy
from statistics import median

base = Path(__file__).resolve().parents[1]
driver = runpy.run_path(str(base / "2026-12-12-expressions-and-aggregates/paired.py"))
sql = driver["sql"]

# Each value is the body between SELECT and FROM, with an optional grouping key.
plain = {
    "sums": "sum(a),sum(b),sum(c),sum(d)",
    "two": "avg(a),count(b)",
    "three": "min(a),avg(b),count(c)",
    "counts": "count(a),count(b),count(c),count(d)",
    "means": "avg(a),avg(b),avg(c),avg(d)",
    "bounds": "min(a),max(b),min(c),max(d)",
    "profile": "count(*),avg(a),min(b),max(c),sum(d)",
    "float_int": "sum(a),min(b),max(c),count(f)",
    "nullable": "count(*),sum(a),count(n),avg(m),min(l),max(c)",
    "wide": "count(*),avg(a),min(b),max(c),sum(d),avg(e),min(f),max(h),count(k)",
    "mask": "count(*) FILTER(WHERE a>0),sum(b) FILTER(WHERE c<350),max(d)",
    "mask_sparse": "count(*) FILTER(WHERE a<15),sum(b) FILTER(WHERE c=10),max(d)",
    "mask_empty": "count(*) FILTER(WHERE a<0),sum(b) FILTER(WHERE c<0),max(d)",
    "mask_null": "count(*) FILTER(WHERE n IS NULL),avg(b) FILTER(WHERE m IS NOT NULL),min(l)",
    "mask_many": "count(*) FILTER(WHERE a>0),count(*) FILTER(WHERE b<10),count(*) FILTER(WHERE c=1),count(*) FILTER(WHERE d>=3)",
    "mask_calc": "count(*) FILTER(WHERE a%8=0),sum(b) FILTER(WHERE c%2=1),max(d)",
    "revenue": "sum(b*c),sum(a*d)",
    "delta": "sum(a-b),sum(c-d)",
    "net": "sum(a-b),sum(c*d),count(*)",
    "arith_null": "sum(n*b),sum(a-c)",
    "calc": "sum(a+b),sum(c+d)",
    "lazy": "sum(a),count(a::text LIKE '1%'),min(b),max(c),sum(d)",
    "payload": "count(a),count(b),count(c),count(payload)",
    "single": "count(*)",
}
grouped = {
    "g_mask": ("k", "sum(b) FILTER(WHERE c<350),count(*) FILTER(WHERE a>12000),max(d)"),
    "g_revenue": ("k", "sum(b*c),sum(a*d)"),
    "g_sums": ("k", "sum(a),sum(b),sum(c),sum(d)"),
    "g_count": ("k", "count(*),sum(a),sum(b),sum(c)"),
    "g_profile": ("k", "count(*),avg(a),min(b),max(c),sum(d)"),
    "g_two": ("k", "sum(a)"),
    "g_null": ("nk", "count(*),sum(n),sum(m),sum(l)"),
    "g_big": ("e", "sum(a),sum(b),sum(c),sum(d)"),
    "g_uniq": ("a", "sum(b),sum(c),sum(d)"),
}
queries = {k: "SELECT "+v+" FROM bench" for k, v in plain.items()}
queries.update({k: f"SELECT {key},{aggs} FROM bench GROUP BY {key}" for k, (key, aggs) in grouped.items()})
queries["filtered"] = "SELECT count(a),avg(b),min(c),max(d) FROM bench WHERE a<=10"
queries["minmax"] = "SELECT min(a),max(a) FROM bench"
ddl = """
SET jit=off;
SET work_mem='{memory}kB';
SET vexec.mode=off;
SET max_parallel_workers_per_gather={workers};
SET vexec.batch_format={layout};
BEGIN;
CREATE {scope} TABLE bench AS
 SELECT i a, i%31 b, {c} c, i%17 d, i%{groups} e, (i%5000)::float8 f,
        (i%257)::smallint h, {key} k, repeat('x',35) payload,
        nullif(i%11,0) n, nullif(i%29,0)::smallint m,
        nullif(i%101,0)::bigint l, nullif(i%128,0) nk
 FROM generate_series(1,{rows}) AS i;
CREATE UNIQUE INDEX ON bench(a);
ANALYZE bench;
"""


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("before")
    p.add_argument("after")
    p.add_argument("output", type=Path)
    p.add_argument("--rows", type=int, default=150000)
    p.add_argument("--pairs", type=int, default=21)
    p.add_argument("--groups", type=int, default=10000)
    p.add_argument("--memory", type=int, default=4096)
    p.add_argument("--workers", type=int, default=0)
    p.add_argument("--cpu", type=int, default=4)
    p.add_argument("--layout", choices=["postgres", "arrow"], default="postgres")
    p.add_argument("--force", action="store_true")
    p.add_argument("--skew", action="store_true",
                   help="use a dominant group and null out 30 percent of c")
    p.add_argument("--reverse", action="store_true")
    p.add_argument("--queries", nargs="+", choices=queries)
    args = p.parse_args()
    plans = {}
    with ExitStack() as stack:
        out = csv.writer(stack.enter_context(args.output.with_suffix(".csv").open("w")), lineterminator="\n")
        out.writerow("case,round,first,old_ms,new_ms,old_plan_ms,new_plan_ms".split(","))
        sessions = [stack.enter_context(driver["connect"](s)) for s in (args.before, args.after)]
        for j, session in enumerate(sessions):
            if not args.workers:
                os.sched_setaffinity(int(sql(session, "SELECT pg_backend_pid()")), {args.cpu})
            setup = ddl.format(rows=args.rows, workers=args.workers, layout=args.layout,
                               groups=args.groups, memory=args.memory,
                               key="CASE WHEN i%10<>1 THEN 0 ELSE (i/10)%128 END" if args.skew else "i%128",
                               c="CASE WHEN i%10>=3 THEN i%1009 END" if args.skew else "i%1009",
                               scope="" if args.workers else "TEMP")
            if args.workers and args.before == args.after:
                setup = setup.replace("BEGIN;", f"BEGIN; CREATE SCHEMA arm{j}; SET LOCAL search_path=arm{j},public;")
            sql(session, setup)
        for case in args.queries or queries:
            q = queries[case]
            sql(sessions[0], "SET LOCAL vexec.mode=off")
            correct = sorted(sql(sessions[0], q).splitlines())
            for j, session in enumerate(sessions):
                mode = "force" if j and args.force else "auto"
                sql(session, "SET LOCAL vexec.mode=" + mode)
                if sorted(sql(session, q).splitlines()) != correct:
                    raise ValueError(f"{case}: server {j} differs from native")
            times = []
            for i in range(-3, args.pairs):
                first = (i + args.reverse) % 2
                docs = [None, None]
                for j in [first, 1-first]:
                    docs[j] = json.loads(sql(sessions[j], driver["EXPLAIN"] + q))[0]
                if i == 0:
                    plans[case] = docs
                sample = [doc[k] for k in ("Execution Time", "Planning Time") for doc in docs]
                out.writerow([case, i, first, *sample])
                if i >= 0:
                    times.append(sample)
            na, nb = (" ".join(driver["nodes"](d["Plan"])) for d in plans[case])
            print(case, *(round(median(v), 3) for v in list(zip(*times))[:2]),
                  round(median(a/b for a,b,*_ in times), 2), na, "->", nb, flush=True)
        for session in sessions:
            sql(session, "ROLLBACK")
    args.output.with_suffix(".json").write_text(json.dumps(plans, indent=1)+"\n")


if __name__ == "__main__":
    main()
