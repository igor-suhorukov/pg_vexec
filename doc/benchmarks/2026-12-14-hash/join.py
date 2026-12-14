#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare private integer hash joins on two PostgreSQL installations."""
import argparse
from contextlib import ExitStack
import csv
import json
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"))
from paired import connect, sql

# Name, rows, copies, stride, last key override, memory in KiB, filter hit target.
# -1 disables the scan filter. Otherwise vary misses inside the build range.
CASES = [
    ("dense", 80000, 1, 1, None, 131072, -1),
    ("stride2", 80000, 1, 2, None, 131072, -1),
    ("stride3", 80000, 1, 3, None, 131072, -1),
    ("outlier", 80000, 1, 1, 240000, 131072, -1),
    ("limit", 80000, 1, 1, 262143, 131072, -1),
    ("over", 80000, 1, 1, 262144, 131072, -1),
    ("stride8", 80000, 1, 8, None, 131072, -1),
    ("ranges", 80000, 4, 1, None, 131072, -1),
    ("copies", 80000, 4, 12, None, 131072, -1),
    ("spill", 80000, 1, 3, None, 1024, -1),
    ("tight", 80000, 1, 3, None, 1820, -1),
    ("small", 1000, 1, 3, None, 131072, -1),
    ("rounded", 90000, 1, 5, None, 131072, -1),
    ("large", 400000, 1, 4, None, 131072, -1),
    *[(f"filter{hit}", 80000, 1, 3, None, 131072, hit) for hit in (0, 10, 50, 100)],
]


def setup(s, args, case):
    _, n, copies, stride, last, memory, hit = case
    k = f"j*{stride}"
    if last is not None:
        k = f"CASE WHEN j={n-1} THEN {last} ELSE {k} END"
    probe = k
    if hit >= 0:
        probe = f"({k}) + CASE WHEN (hashint4(j)%100+100)%100<{hit} THEN 0 ELSE 1 END"
    sql(s, f"""
        BEGIN; SET LOCAL vexec.mode=off; SET LOCAL work_mem='{memory}kB';
        SET LOCAL hash_mem_multiplier=2; SET LOCAL vexec.batch_format={args.layout};
        SET LOCAL vexec.enable_join_filter={'on' if hit >= 0 else 'off'};
        CREATE TEMP TABLE hb AS SELECT {k} k, i FROM
          (SELECT i, (i::bigint*7919%{n//copies})::int j FROM generate_series(1,{n}) i) t;
        CREATE TEMP TABLE hp AS SELECT {probe} k FROM
          (SELECT (i::bigint*3571%{n//copies})::int j FROM generate_series(1,{max(400000,n*5)}) i) t;
        ANALYZE hb; ANALYZE hp;
    """)


def measure(s, query, rows):
    doc = json.loads(sql(s, "EXPLAIN (ANALYZE,VERBOSE,BUFFERS,TIMING OFF,FORMAT JSON) " + query))[0]
    p = doc["Plan"]
    j = p["Plans"][0]
    if (j.get("Custom Plan Provider") != "VecHashJoin" or
            j["Plans"][1].get("Relation Name") != "hb" or j["Actual Rows"] != rows):
        raise ValueError(doc)
    branch = ("spill" if j.get("Spilled Partitions") else
              "ranges" if j.get("Contiguous Build Row IDs") else
              "heads" if j.get("Direct Integer Slots") else
              "fingerprints" if j.get("Hash Fingerprint Slots") else "chains")
    return doc, [branch, j.get("Direct Integer Slots", j.get("Hash Fingerprint Slots", 0)),
                 j["Memory Usage"], p["Temp Written Blocks"], doc["Execution Time"]]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("--pairs", type=int, default=17)
    parser.add_argument("--cpu", type=int, default=4)
    parser.add_argument("--reverse", action="store_true")
    parser.add_argument("--layout", choices=["postgres", "arrow"], default="postgres")
    parser.add_argument("--cases", nargs="+", choices=[c[0] for c in CASES])
    parser.add_argument("--plans", type=Path)
    args = parser.parse_args()
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow("case,round,first,rows,sum,old,old_slots,old_kb,old_temp,old_ms,new,new_slots,new_kb,new_temp,new_ms".split(","))
    plans = {}
    q = "SELECT count(*), sum(i) FROM hp JOIN hb USING(k)"
    with ExitStack() as stack:
        sessions = [stack.enter_context(connect(sock)) for sock in (args.before, args.after)]
        for s in sessions:
            os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
            sql(s, "SET jit=off; SET max_parallel_workers_per_gather=0")
        for case in CASES:
            name = case[0]
            if args.cases and name not in args.cases:
                continue
            for s in sessions:
                setup(s, args, case)
            expected = sql(sessions[0], q).strip()
            rows, total = expected.split("|")
            for s in sessions:
                sql(s, "SET LOCAL vexec.mode=auto")
                if sql(s, q).strip() != expected:
                    raise ValueError((name, "native mismatch"))
            for i in range(-2, args.pairs):
                first = (i + args.reverse) % 2
                values = [None, None]
                for j in (first, 1-first):
                    doc, values[j] = measure(sessions[j], q, int(rows))
                    if i == 0:
                        plans[f"{name}-{j}"] = doc
                if i >= 0:
                    out.writerow([name, i, first, rows, total, *values[0], *values[1]])
            for s in sessions:
                sql(s, "ROLLBACK")
            sys.stdout.flush()
    if args.plans:
        args.plans.write_text(json.dumps(plans, indent=1) + "\n")


if __name__ == "__main__":
    main()
