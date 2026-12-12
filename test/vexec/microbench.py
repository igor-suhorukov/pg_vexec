#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Profile planning and execution separately on a running, preloaded server.

Uses psql and its PG* connection environment. All tables are temporary and
setup is excluded from timings. Example inside a vexec development container:

  PGHOST=/tmp/server/sock PGUSER=postgres PGDATABASE=postgres \
    python3 /src/test/vexec/microbench.py --output /tmp/before.json

Run again against the changed library with identical arguments. --prepared
measures cached plans; the default includes planning on each execution. Times
are EXPLAIN ANALYZE's milliseconds with per-tuple timing disabled. This is a
diagnostic benchmark, not a replacement for regression/correctness checks.
"""
import argparse
import json
from pathlib import Path
import statistics
import subprocess


QUERIES = {
    "point": "SELECT payload FROM vexec_bench_input WHERE id={point}",
    "scalar": "SELECT sum(id+7) FROM vexec_bench_input",
    "affine": "SELECT sum((id+7)*3) FROM vexec_bench_input",
    "series_affine": "SELECT sum((i+7)*3) FROM generate_series(1,{rows}) i",
    "integer": "SELECT sum((id+7)*(b::int+3)/(b::int+1)) FROM vexec_bench_input",
    "int8": "SELECT sum((id::bigint+7)*(b::bigint+3)/(b::bigint+1)) FROM vexec_bench_input",
    "divide": "SELECT sum(id/b::int) FROM vexec_bench_input",
    "modulo": "SELECT sum(id%b::int) FROM vexec_bench_input",
    "float4": "SELECT sum((f4+0.125::real)*(f4-0.5::real)) FROM vexec_bench_input",
    "float8": "SELECT sum((f8+0.125::float8)*(f8-0.5::float8)) FROM vexec_bench_input",
    "group": "SELECT g,sum(id),count(*) FROM vexec_bench_input GROUP BY g",
    "group_int": "SELECT id%{groups} AS k,sum(id) FROM vexec_bench_input GROUP BY 1",
    "filter_agg": "SELECT count(*) FILTER (WHERE b <= 15),sum(id) FILTER (WHERE b > 15) "
                  "FROM vexec_bench_input",
    "bool_agg": "SELECT bool_and(b>0),bool_or(b=27) FROM vexec_bench_input",
    "minmax": "SELECT min(id),max(id) FROM vexec_bench_input",
    "minmax_i2": "SELECT min(b),max(b) FROM vexec_bench_input",
    "minmax_f4": "SELECT min(f4),max(f4) FROM vexec_bench_input",
    "minmax_f8": "SELECT min(f8),max(f8) FROM vexec_bench_input",
    "series_min": "SELECT min(i),max(i) FROM generate_series(1,{rows}) i",
    "series_i8": "SELECT sum(i),avg(i) FROM generate_series(1::bigint,{rows}::bigint) i",
    "series_down": "SELECT sum(i) FROM generate_series({rows}::bigint*3,1,-3) i",
    "wide": "SELECT min(payload),max(payload) FROM vexec_bench_input",
    "fallback": "SELECT sum(length(reverse(payload))) FROM vexec_bench_input WHERE id%7=0",
    "lazy": "SELECT sum(id) FROM vexec_bench_input WHERE id::text LIKE '%7%'",
}
MARKER = "VEXEC_MICROBENCH "


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sizes", nargs="+", type=int, default=[1000, 10000, 100000, 1000000])
    parser.add_argument("--queries", nargs="+", choices=QUERIES, default=list(QUERIES))
    parser.add_argument("--modes", nargs="+", choices=["off", "auto", "force"],
                        default=["off", "auto", "force"])
    parser.add_argument("--reps", type=int, default=9)
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--workers", type=int, default=0)
    parser.add_argument("--groups", type=int, default=128)
    parser.add_argument("--work-mem", help="PostgreSQL work_mem for each measured query, e.g. 256MB")
    parser.add_argument("--prepared", action="store_true")
    parser.add_argument("--label", default="")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if min(args.sizes) < 1 or args.reps < 1 or args.groups < 1 or args.warmup < 0 or args.workers < 0:
        parser.error("sizes/reps/groups must be positive; warmup/workers must be nonnegative")

    sql = ["SET jit=off;", f"SET max_parallel_workers_per_gather={args.workers};",
           "SET plan_cache_mode=force_generic_plan;"]
    if args.work_mem is not None:
        sql.append("SET work_mem='" + args.work_mem.replace("'", "''") + "';")

    def explain(rows, name, mode, repetition, warmup, query):
        sql.append(f"SET vexec.mode={mode};")
        sql.append("\\echo " + MARKER + json.dumps(dict(
            rows=rows, query=name, mode=mode, repetition=repetition, warmup=warmup)))
        statement = f"EXECUTE vexec_bench_{mode}" if args.prepared else query
        sql.append(f"EXPLAIN (ANALYZE,BUFFERS,TIMING OFF,FORMAT JSON) {statement};")

    for rows in args.sizes:
        sql.extend([
            "SET vexec.mode=off;",
            "CREATE TEMP TABLE vexec_bench_input(id int PRIMARY KEY,b smallint,"
            "f4 real,f8 float8,g text,payload text);",
            "INSERT INTO vexec_bench_input SELECT i,(i%31+1)::smallint,"
            "i::real/8,i::float8/7,'g'||(i%128),repeat(md5(i::text),4) "
            f"FROM generate_series(1,{rows}) i;",
            "ANALYZE vexec_bench_input;",
        ])
        for name in args.queries:
            query = QUERIES[name].format(point=max(rows // 2, 1), rows=rows, groups=args.groups)
            for mode in args.modes:
                if args.prepared:
                    sql.append(f"PREPARE vexec_bench_{mode} AS {query};")
                for repetition in range(args.warmup):
                    explain(rows, name, mode, repetition, True, query)
            # Rotate modes so a mode does not always get the first/last run.
            for repetition in range(args.reps):
                offset = repetition % len(args.modes)
                for mode in args.modes[offset:] + args.modes[:offset]:
                    explain(rows, name, mode, repetition, False, query)
            if args.prepared:
                for mode in args.modes:
                    sql.append(f"DEALLOCATE vexec_bench_{mode};")
        sql.append("DROP TABLE vexec_bench_input;")

    run = subprocess.run(["psql", "-XqAt", "-v", "ON_ERROR_STOP=1"],
                         input="\n".join(sql) + "\n", text=True, capture_output=True)
    if run.returncode:
        raise SystemExit(run.stderr or run.stdout)
    samples = []
    context = None
    body = []

    def finish():
        if context is None:
            return
        plan = json.loads("\n".join(body))[0]
        samples.append(dict(context, planning_ms=plan["Planning Time"],
                            execution_ms=plan["Execution Time"], plan=plan["Plan"]))

    for line in run.stdout.splitlines():
        if line.startswith(MARKER):
            finish()
            context = json.loads(line[len(MARKER):])
            body = []
        else:
            body.append(line)
    finish()
    expected = len(args.sizes) * len(args.queries) * len(args.modes) * (args.reps + args.warmup)
    if len(samples) != expected:
        raise SystemExit(f"expected {expected} plans, received {len(samples)}")

    summary = []
    for rows in args.sizes:
        for name in args.queries:
            for mode in args.modes:
                values = [sample for sample in samples if not sample["warmup"] and
                          (sample["rows"], sample["query"], sample["mode"]) == (rows, name, mode)]
                summary.append(dict(rows=rows, query=name, mode=mode,
                                    planning_ms=statistics.median(v["planning_ms"] for v in values),
                                    execution_ms=statistics.median(v["execution_ms"] for v in values),
                                    total_ms=statistics.median(v["planning_ms"] + v["execution_ms"]
                                                               for v in values)))
    settings = vars(args).copy()
    settings["output"] = str(args.output)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(dict(settings=settings, summary=summary, samples=samples),
                                      indent=2) + "\n")
    print(f"{'rows':>9} {'query':10} {'mode':5} {'plan ms':>10} {'exec ms':>10} {'total ms':>10}")
    for row in summary:
        print(f"{row['rows']:9d} {row['query']:10s} {row['mode']:5s} "
              f"{row['planning_ms']:10.3f} {row['execution_ms']:10.3f} {row['total_ms']:10.3f}")


if __name__ == "__main__":
    main()
