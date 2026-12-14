#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure one-key joins with the stock, experimental and disabled filters."""
import argparse
from contextlib import ExitStack
import csv
import json
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"))
from paired import connect, sql, nodes

p = argparse.ArgumentParser(description=__doc__)
p.add_argument("stock")
p.add_argument("blocked")
p.add_argument("--pairs", type=int, default=15)
p.add_argument("--cpu", type=int, default=6)
p.add_argument("--seed", type=int, default=13)
args = p.parse_args()
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(["build", "probe", "stride", "matches_pct", "round", "filter", "ms",
              "probe_rows_kept", "join_rows", "peak_join_kb"])
q = "SELECT count(*) FROM hp JOIN hb USING(k)"
explain = "EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, FORMAT JSON) "
with ExitStack() as stack:
    a, b = [stack.enter_context(connect(host)) for host in (args.stock, args.blocked)]
    for s in (a, b):
        os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
        sql(s, "SET jit=off; SET max_parallel_workers_per_gather=0; SET work_mem='256MB'")
    for n, m, pct in [(100000, 1000000, 0), (500000, 1000000, 0),
                      (1000000, 2000000, 0), (100000, 1000000, 50), (100000, 1000000, 90)]:
        for step in (1, 1024):
            key = f"(hashint8extended(j,{args.seed}) & ((1::bigint << 51)-1))*{step}"
            setup = f"""
            BEGIN;
            SET LOCAL vexec.mode=off;
            CREATE TEMP TABLE hb AS SELECT {key} k FROM generate_series(1,{n}) j;
            CREATE TEMP TABLE hp AS SELECT {key} k FROM
              (SELECT CASE WHEN (i-1)%100 < {pct} THEN (i-1)%{n}+1 ELSE {n}+i END j
               FROM generate_series(1,{m}) i) t;
            ANALYZE hb;
            ANALYZE hp;
            """
            for s in (a, b):
                sql(s, setup)
            actual = int(sql(a, q))
            if actual != m * pct // 100:
                raise ValueError("unexpected key collision")
            order = [("stock", a), ("blocked", b), ("disabled", a)]
            for i in range(-3, args.pairs):
                k = i % 3
                for case, s in order[k:] + order[:k]:
                    enable = "off" if case == "disabled" else "on"
                    sql(s, f"SET LOCAL vexec.mode=auto; SET LOCAL vexec.enable_join_filter={enable}")
                    if i == -3 and int(sql(s, q)) != actual:
                        raise ValueError(f"{case} differs from native")
                    doc = json.loads(sql(s, explain + q))[0]
                    plan = doc["Plan"]
                    if list(nodes(plan)) != ["VecAgg", "VecHashJoin", "VecScan", "VecScan"]:
                        raise ValueError(plan)
                    join = plan["Plans"][0]
                    kind = join.get("Keys Lent to Outer Scan")
                    if kind != (None if enable == "off" else "range and Bloom filter"):
                        raise ValueError(join)
                    probe = join["Plans"][0]
                    if (probe["Relation Name"] != "hp" or join["Actual Rows"] != actual
                            or join.get("Spilled Partitions", 0) != 0):
                        raise ValueError(join)
                    if i >= 0:
                        out.writerow([n, m, step, pct, i, case, doc["Execution Time"],
                                      probe["Actual Rows"], actual, join["Memory Usage"]])
            sys.stdout.flush()
            for s in (a, b):
                sql(s, "ROLLBACK")
