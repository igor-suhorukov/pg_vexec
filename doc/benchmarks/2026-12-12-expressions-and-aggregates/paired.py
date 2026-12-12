#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Alternate two local pg_vexec builds on one CPU. See README.md."""
import argparse
import csv
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "test/vexec"))
from microbench import QUERIES

EXTRA = {
    "constant_sum": "SELECT sum(1) FROM generate_series(1,{rows}) i",
    "constant_avg": "SELECT avg(-11::int2),sum(2147483647) FROM vexec_bench_input",
    "constant_i8": "SELECT sum(9223372036854775807::bigint),avg(42::bigint) FROM generate_series(1,{rows}) i",
    "constant_filter": "SELECT sum(1) FILTER (WHERE b<=15),avg(7::bigint) FILTER (WHERE b>15) FROM vexec_bench_input",
    "constant_min": "SELECT count(*),min(-3),max('abc'::text),bool_and(true),bool_or(false) FROM vexec_bench_input",
    "cast24": "SELECT sum(b::int) FROM vexec_bench_input",
    "cast28": "SELECT sum(b::bigint) FROM vexec_bench_input",
    "cast48": "SELECT sum(id::bigint) FROM vexec_bench_input",
    "cast_series": "SELECT sum(i::bigint) FROM generate_series(1,{rows}) i",
    "narrow": "SELECT sum(i::int) FROM generate_series(1::bigint,{rows}::bigint) i",
    "narrow42": "SELECT sum(i::smallint) FROM generate_series(1,{rows}) i",
    "narrow82": "SELECT sum(i::smallint) FROM generate_series(1::bigint,{rows}::bigint) i",
    "case_mixed": "SELECT sum(CASE WHEN b<=15 THEN id ELSE -1 END) FROM vexec_bench_input",
    "case_null": "SELECT sum(CASE WHEN b<=15 THEN id END) FROM vexec_bench_input",
    "case_const": "SELECT sum(CASE WHEN b<=15 THEN 1 ELSE 0 END) FROM vexec_bench_input",
    "case_text": "SELECT count(CASE WHEN b<=15 THEN g ELSE payload END) FROM vexec_bench_input",
    "case_bool": "SELECT bool_and(CASE WHEN b<=15 THEN b<15 ELSE true END) FROM vexec_bench_input",
    "case_dense": "SELECT sum(CASE WHEN b>0 THEN f8 ELSE 0 END) FROM vexec_bench_input",
    "case_sparse": "SELECT sum(CASE WHEN b=7 THEN id END) FROM vexec_bench_input WHERE id%13=0",
    "nullif": "SELECT sum(nullif(b,15::smallint)) FROM vexec_bench_input",
    "coalesce": "SELECT sum(coalesce(b,0::smallint)) FROM vexec_bench_input",
    "is_null": "SELECT count(*) FILTER (WHERE b IS NULL),count(*) FILTER (WHERE b IS NOT NULL) FROM vexec_bench_input",
    "null_expr": "SELECT count(*) FILTER (WHERE nullif(b,7::smallint) IS NOT NULL) FROM vexec_bench_input",
    "null_series": "SELECT count(*) FILTER (WHERE i IS NOT NULL) FROM generate_series(1,{rows}) i",
    "distinct_int": "SELECT count(*) FILTER (WHERE b IS DISTINCT FROM 7) FROM vexec_bench_input",
    "distinct_cols": "SELECT count(*) FILTER (WHERE id IS NOT DISTINCT FROM b) FROM vexec_bench_input",
    "distinct_null": "SELECT count(*) FILTER (WHERE nullif(b,7::smallint) IS DISTINCT FROM nullif(b,9::smallint)) FROM vexec_bench_input",
    "distinct_text": "SELECT count(*) FILTER (WHERE g IS DISTINCT FROM 'g17') FROM vexec_bench_input",
    "like_two": "SELECT count(*) FROM vexec_bench_input WHERE payload LIKE 'a%f'",
    "like_many": "SELECT count(*) FROM vexec_bench_input WHERE payload LIKE '%ab%cd%ef%'",
    "like_short": "SELECT count(*) FROM vexec_bench_input WHERE g NOT LIKE 'g%7'",
    "like_any": "SELECT count(*) FILTER (WHERE g LIKE '%7%') FROM vexec_bench_input",
    "like_contains": "SELECT count(*) FILTER (WHERE payload NOT LIKE '%ab%') FROM vexec_bench_input",
    "like_prefix": "SELECT count(*) FILTER (WHERE g LIKE 'g1%') FROM vexec_bench_input",
    "like_sparse": "SELECT count(*) FILTER (WHERE g NOT LIKE '%0%') FROM vexec_bench_input WHERE b=7",
    "like_miss": "SELECT count(*) FILTER (WHERE payload LIKE '%xyz%') FROM vexec_bench_input",
    "like_general": "SELECT count(*) FROM vexec_bench_input WHERE g LIKE 'g_7'",
    "reverse_dense": "SELECT sum(length(reverse(payload))) FROM vexec_bench_input",
    "reverse_short": "SELECT sum(length(reverse(g))) FROM vexec_bench_input",
    "length": "SELECT sum(length(payload)) FROM vexec_bench_input",
    "length_short": "SELECT sum(length(g)) FROM vexec_bench_input",
}
ALL_QUERIES = QUERIES | EXTRA
SMALLINT_SERIES = {"narrow42", "narrow82"}
EXPLAIN = "EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON) "
SETUP = """
SET vexec.mode=off;
SET jit=off;
SET max_parallel_workers_per_gather=0;
CREATE TEMP TABLE vexec_bench_input(id int PRIMARY KEY,b smallint,
    f4 real,f8 float8,g text,payload text);
INSERT INTO vexec_bench_input SELECT i,(i%31+1)::smallint,
    i::real/8,i::float8/7,'g'||(i%128),{payload}
    FROM generate_series(1,{rows}) i;
-- Force a full sample on both servers for selective LIKE plans.
ALTER TABLE vexec_bench_input ALTER COLUMN b SET STATISTICS {target};
ANALYZE vexec_bench_input;
"""


def connect(socket):
    return subprocess.Popen(["psql", "-XqAt", "-vON_ERROR_STOP=1", "-h", socket],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)


def sql(session, query):
    session.stdin.write(query + ";\n\\echo _end_\n")
    session.stdin.flush()
    result = []
    for line in session.stdout:
        if line == "_end_\n":
            return "".join(result)
        result.append(line)
    raise RuntimeError(f"psql exited during {query}")


def nodes(plan):
    yield plan.get("Custom Plan Provider", plan["Node Type"])
    for child in plan.get("Plans", []):
        yield from nodes(child)


def bounds(times):
    ordered = sorted(times)
    return ordered[(len(times) - 1) // 10], ordered[(9 * len(times) - 1) // 10]


def run(args, sessions):
    target = min(10000, max(100, (args.rows + 299) // 300))
    payload = {
        "ascii": "repeat(md5(i::text),4)",
        "unicode": "repeat('Ж',64)",
        "short": "'Жж'",
        "mixed": "repeat('a',7)||'Ж'||repeat('a',119)",
    }[args.payload]
    setup = SETUP.format(rows=args.rows, target=target, payload=payload)
    for session in sessions:
        if args.cpu is not None:
            os.sched_setaffinity(int(sql(session, "SELECT pg_backend_pid()")), {args.cpu})
        sql(session, setup + f"SET vexec.batch_format={args.layout}")
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["before", "after", "cpu", "layout", "mode", "query", "rows", "pairs",
                  "plan", "before_ms", "after_ms", "reduction_pct", "before_p10", "before_p90",
                  "after_p10", "after_p90", "payload"])
    for name in args.queries:
        query = ALL_QUERIES[name].format(rows=args.rows, point=max(1, args.rows // 2), groups=128)
        for mode in args.modes:
            for session in sessions:
                sql(session, f"SET vexec.mode={mode}")
            results = [sorted(sql(session, query).splitlines()) for session in sessions]
            if results[0] != results[1]:
                raise ValueError(f"results changed for {name} in {mode}")
            times = [[], []]
            plans = set()
            for i in range(-3, args.pairs):
                for j in (i % 2, 1 - i % 2):
                    plan = json.loads(sql(sessions[j], EXPLAIN + query))[0]
                    plans.add(" ".join(nodes(plan["Plan"])))
                    if i >= 0:
                        times[j].append(plan["Execution Time"])
            if len(plans) != 1:
                raise ValueError(f"plan changed for {name} in {mode}: {plans}")
            before, after = map(statistics.median, times)
            reduction = round(100 * (1 - after / before), 1) if before else ""
            out.writerow([args.before, args.after, args.cpu, args.layout, mode, name, args.rows,
                          args.pairs, plans.pop(), before, after, reduction,
                          *bounds(times[0]), *bounds(times[1]), args.payload])
            sys.stdout.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", help="socket directory of baseline server")
    parser.add_argument("after", help="socket directory of candidate server")
    parser.add_argument("--rows", type=int, default=150000)
    parser.add_argument("--pairs", type=int, default=31)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--payload", choices=["ascii", "unicode", "short", "mixed"], default="ascii")
    parser.add_argument("--layout", choices=["postgres", "arrow"], default="postgres")
    parser.add_argument("--modes", nargs="+", choices=["auto", "force"], default=["auto", "force"])
    parser.add_argument("--queries", nargs="+", choices=ALL_QUERIES)
    args = parser.parse_args()
    if min(args.rows, args.pairs) <= 0:
        parser.error("rows and pairs must be positive")
    if args.queries is None:
        args.queries = [q for q in ALL_QUERIES if args.rows <= 32767 or q not in SMALLINT_SERIES]
    elif args.rows > 32767 and SMALLINT_SERIES.intersection(args.queries):
        parser.error("narrow42 and narrow82 require at most 32767 rows")
    with connect(args.before) as before, connect(args.after) as after:
        run(args, [before, after])


if __name__ == "__main__":
    main()
