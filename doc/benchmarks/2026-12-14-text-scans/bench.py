#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Time LIKE and text scans against independent builds and a native oracle."""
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
SET vexec.mode=off;
SET jit=off;
SET vexec.batch_format={layout};
SET max_parallel_workers_per_gather=0;
SET default_statistics_target={target};
BEGIN;
CREATE TEMP TABLE v AS
SELECT i AS id, (i%31+1)::smallint b, i::real/8 AS f4, i::float8/7 AS f8,
       'g'||(i%128) AS g, repeat(md5(i::text),4) AS payload
FROM generate_series(1,{rows}) i;
CREATE TEMP TABLE mix AS
SELECT (id%97)::smallint k, CASE WHEN id%83>0 THEN g END tag,
       CASE WHEN id%11>0 THEN payload END body FROM v;
CREATE TEMP TABLE lead AS SELECT g, payload, id FROM v;
ANALYZE v;
ANALYZE mix;
ANALYZE lead;
"""

cases = {
    "fixed": "SELECT count(id) FROM v",
    "fixed_sum": "SELECT sum(id) FROM v",
    "first": "SELECT count(g) FROM v",
    "length": "SELECT sum(length(g)) FROM v",
    "lead": "SELECT sum(length(g)) FROM lead",
    "tag": "SELECT sum(length(tag)) FROM mix",
    "group_null": "SELECT tag,count(*),sum(k) FROM mix GROUP BY tag",
    "two_keys": "SELECT g,b,count(*) FROM v GROUP BY g,b",
    "group_int": "SELECT b,count(*),sum(id) FROM v GROUP BY b",
    "group_only": "SELECT g,count(*) FROM v GROUP BY g",
    "like_general": "SELECT count(*) FROM v WHERE g LIKE 'g_7'",
    "second": "SELECT count(payload) FROM v",
    "payload": "SELECT sum(length(payload)) FROM v",
    "body": "SELECT sum(length(body)) FROM mix",
    "like_many": "SELECT count(*) FROM v WHERE payload LIKE '%ab%cd%ef%'",
    "long": "SELECT count(*) FROM v WHERE payload LIKE '%abc%def%'",
    "reverse": "SELECT sum(length(reverse(payload))) FROM v",
    "two_text": "SELECT sum(length(g)),sum(length(payload)) FROM v",
    "group": "SELECT g,sum(id),count(*) FROM v GROUP BY g",
    "pair": "SELECT sum(id),sum(length(g)) FROM v",
    "pair2": "SELECT sum(b),count(payload) FROM v",
    "pair8": "SELECT sum(f8),count(g) FROM v",
    "pairnull": "SELECT sum(k),count(tag) FROM mix",
    "under": "SELECT count(*) FILTER(WHERE g LIKE 'g_7') FROM v",
    "middle": "SELECT count(*) FROM v WHERE g LIKE '_1_'",
    "notlike": "SELECT count(*) FROM v WHERE g NOT LIKE 'g__'",
    "general": "SELECT count(*) FROM v WHERE g LIKE 'g_%7'",
    "simple": "SELECT count(*) FROM v WHERE g LIKE 'g1%'",
    "filter": "SELECT sum(length(g)) FROM v WHERE b=7",
    "sparse": "SELECT sum(length(payload)) FROM v WHERE b<>7",
}
# The generated columns in v are non-null. These alternatives have identical
# answers on this fixture and help separate extraction and matching costs.
screen = {
    "first": cases["fixed"],
    "second": cases["fixed"],
    "like_general": "SELECT count(*) FROM v WHERE g IN (" +
                    ",".join(f"'g{i}7'" for i in range(1, 10)) + ")",
    "group": "SELECT 'g'||(id%128),sum(id),count(*) FROM v GROUP BY id%128",
}
stages = {
    "first": "first length lead tag group_only like_general second group",
    "second": "second payload body like_many long reverse two_text first",
    "pair": "group pair pair2 pair8 pairnull two_text group_only second",
    "grouping": "group group_only group_null two_keys group_int pair",
    "pattern": "like_general under middle notlike general simple group",
}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("before")
    p.add_argument("after")
    p.add_argument("name", type=Path)
    p.add_argument("--stage", default="all", choices=["all", "screen", *stages])
    p.add_argument("--queries", nargs="+", choices=cases)
    p.add_argument("--pairs", type=int, default=21)
    p.add_argument("--rows", type=int, default=150000)
    p.add_argument("--layout", choices=["postgres", "arrow"], default="postgres")
    p.add_argument("--mode", choices=["auto", "force"], default="auto")
    p.add_argument("--cpu", type=int, default=4)
    p.add_argument("--reverse", action="store_true")
    args = p.parse_args()
    if args.stage == "screen":
        tests = list(screen)
    elif args.stage == "all":
        tests = args.queries or list(cases)
    else:
        tests = stages[args.stage].split() + ["fixed", "fixed_sum", "filter", "sparse"]
    plans = {}
    with ExitStack() as stack:
        sessions = [stack.enter_context(driver["connect"](s)) for s in (args.before, args.after)]
        for session in sessions:
            os.sched_setaffinity(int(sql(session, "SELECT pg_backend_pid()")), {args.cpu})
            sql(session, setup.format(layout=args.layout, rows=args.rows,
                                      target=max(100, (args.rows+299)//300)))
        out = csv.writer(stack.enter_context(args.name.with_suffix(".csv").open("w")),
                         lineterminator="\n")
        out.writerow("case,round,first,old_ms,new_ms,old_plan_ms,new_plan_ms".split(","))
        for k in tests:
            queries = [cases[k]]*2
            if args.stage == "screen":
                queries[1] = screen[k]
            sql(sessions[0], "SET LOCAL vexec.mode=off")
            expected = sorted(sql(sessions[0], queries[0]).splitlines())
            for j, session in enumerate(sessions):
                sql(session, f"SET LOCAL vexec.mode={args.mode}")
                if sorted(sql(session, queries[j]).splitlines()) != expected:
                    raise ValueError((j, k, "differs from native"))
            samples = []
            for i in range(-3, args.pairs):
                first = (i + args.reverse) % 2
                docs = [None, None]
                for j in (first, 1-first):
                    docs[j] = json.loads(sql(sessions[j], driver["EXPLAIN"] + queries[j]))[0]
                if i == 0:
                    plans[k] = docs
                values = [doc[key] for key in ("Execution Time", "Planning Time") for doc in docs]
                out.writerow([k, i, first, *values])
                if i >= 0:
                    samples.append(values)
            print(k, *(round(median(v), 3) for v in list(zip(*samples))[:2]),
                  round(median(x/y for x, y, *_ in samples), 3),
                  *("/".join(driver["nodes"](d["Plan"])) for d in plans[k]), flush=True)
        for session in sessions:
            sql(session, "ROLLBACK")
    args.name.with_suffix(".json").write_text(json.dumps(plans, indent=1)+"\n")


if __name__ == "__main__":
    main()
