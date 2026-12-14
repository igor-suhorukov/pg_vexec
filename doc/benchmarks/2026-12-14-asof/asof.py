#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Time complete top-level SELECTs on one candidate backend, alternating arms."""
import argparse
import csv
import json
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"))
from paired import connect, sql, nodes

QUERY = """SELECT t.*, q.price FROM trades t LEFT JOIN LATERAL
    (SELECT price FROM quotes q WHERE q.symbol=t.symbol AND q.ts<=t.ts
     ORDER BY q.ts DESC LIMIT 1) q ON true"""
EXPLAIN = "EXPLAIN (ANALYZE, VERBOSE, BUFFERS, TIMING OFF, FORMAT JSON) "
# name, probe, build, symbols, probe order, memory kB, eligible
CASES = [
    ("time", 100000, 20000, 128, "i", 16384, True),
    ("shuffled", 100000, 20000, 128, "hashint4(i)", 16384, True),
    ("by_key", 100000, 20000, 128, "1+(i-1)%128,i", 16384, True),
    ("one_key", 100000, 20000, 1, "i", 16384, True),
    ("many_keys", 100000, 20000, 4096, "i", 16384, True),
    ("sparse", 100000, 2000, 128, "i", 16384, True),
    ("dense", 100000, 100000, 128, "hashint4(i)", 16384, True),
    ("small", 500, 20000, 128, "i", 16384, False),
    ("low_mem", 100000, 20000, 128, "i", 128, False),
    ("no_index", 12000, 128, 8, "i", 16384, False),
]


def trial(s, args, out, plans, case):
    name, n, m, keys, order, memory, eligible = case
    ddl = "" if name == "no_index" else "CREATE UNIQUE INDEX q_idx ON quotes(symbol,ts);"
    sql(s, f"""
      BEGIN; SET LOCAL vexec.mode=off;
      CREATE TEMP TABLE trades(id int, symbol int NOT NULL, ts bigint NOT NULL);
      CREATE TEMP TABLE quotes(symbol int NOT NULL, ts bigint NOT NULL, price int);
      INSERT INTO trades SELECT i,(i-1)%{keys},i FROM generate_series(1,{n}) i ORDER BY {order};
      INSERT INTO quotes SELECT (i-1)%{keys}, i::bigint*{n}/{m},
          CASE WHEN i%19<>0 THEN i END FROM generate_series(1,{m}) i;
      {ddl}
      ANALYZE trades; ANALYZE quotes;
      SET LOCAL work_mem='{memory}kB'
    """)
    expected = sorted(sql(s, QUERY).splitlines())
    if len(expected) != n:
        raise ValueError(name)
    sql(s, "SET LOCAL vexec.mode=auto")
    for i in range(-2, args.pairs):
        for flag in (["off", "on"] if (i + args.reverse) % 2 == 0 else ["on", "off"]):
            sql(s, f"SET LOCAL vexec.enable_asof_join={flag}")
            if i in (-2, args.pairs-1) and sorted(sql(s, QUERY).splitlines()) != expected:
                raise ValueError((name, flag, "wrong rows"))
            d = json.loads(sql(s, EXPLAIN + QUERY))[0]
            p = d["Plan"]
            active = p.get("ASOF Search") == "batched upper bound"
            if active != (eligible and flag == "on") or p["Actual Rows"] != n:
                raise ValueError((name, flag, d))
            if eligible:
                probe = p["Plans"][0] if active else p
                if "Index Scan" not in list(nodes(probe)):
                    raise ValueError((name, "missing index"))
            if i == 0:
                plans[f"{name}-{flag}"] = d
            if i >= 0:
                out.writerow([name,n,m,keys,memory,i,flag,d["Execution Time"],d["Planning Time"],
                              p.get("Quote Array Bytes", 0), p.get("Probe Batches", 0),
                              p["Local Hit Blocks"], p["Temp Written Blocks"], " ".join(nodes(p))])
        sys.stdout.flush()
    sql(s, "ROLLBACK")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    parser.add_argument("--pairs", type=int, default=13)
    parser.add_argument("--cpu", type=int, default=4)
    parser.add_argument("--reverse", action="store_true")
    parser.add_argument("--layout", choices=["postgres", "arrow"], default="postgres")
    args = parser.parse_args()
    plans = {}
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(("case,trades,quotes,keys,work_mem_kb,round,flag,ms,plan_ms,quote_bytes,"
                  "batches,local_hits,temp_written,plan").split(","))
    with connect(args.socket) as s:
        os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
        sql(s, f"SET jit=off; SET max_parallel_workers_per_gather=0; SET vexec.batch_format={args.layout}")
        for case in CASES:
            trial(s, args, out, plans, case)
    Path(f"asof-{args.layout}.json").write_text(json.dumps(plans, indent=1))
