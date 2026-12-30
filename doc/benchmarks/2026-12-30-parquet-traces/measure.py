#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare two local installations reading the same trace_spans files."""
import argparse
import csv
import json
import re
import subprocess
import sys
from contextlib import ExitStack


def sql(p, query):
    p.stdin.write(query + ";\n\\echo __done__\n")
    p.stdin.flush()
    result = []
    for line in p.stdout:
        if line == "__done__\n":
            return "".join(result)
        result.append(line)
    raise RuntimeError(query)


def session(stack, host, mode):
    p = stack.enter_context(subprocess.Popen(
        ["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-h", host],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True))
    sql(p, f"SET vexec.mode={mode}; SET vexec.batch_format=arrow; "
           "SET max_parallel_workers_per_gather=0; SET jit=off; "
           "SET work_mem='64MB'; SET timezone='UTC'")
    return p


def queries(reference):
    # Compute literals from the row reader so one capture works on any date.
    low, high = sql(reference, """SELECT
        quote_literal(min(start_time) + (max(start_time)-min(start_time))*0.2),
        quote_literal(min(start_time) + (max(start_time)-min(start_time))*0.8)
        FROM trace_spans""").strip().split("|")
    key = sql(reference, """SELECT encode(span_id,'hex') FROM trace_spans
        WHERE span_id IS NOT NULL LIMIT 1""").strip()
    if not re.fullmatch("[0-9a-f]{16}", key):
        raise ValueError("Expected an eight-byte span identifier")
    return {
        "types": "SELECT span_type,count(*) FROM trace_spans GROUP BY 1 ORDER BY 1",
        "window": f"""SELECT count(*) FROM trace_spans
            WHERE start_time >= {low} AND end_time < {high}""",
        "sizes": """SELECT sum(octet_length(span_id)),sum(length(parent_span_id))
            FROM trace_spans""",
        "lookup": f"""SELECT count(*) FROM trace_spans
            WHERE span_id=decode('{key}','hex')""",
        "nodes": f"""SELECT node_type,count(*),sum(ntuples)
            FROM trace_spans WHERE span_type=6 AND start_time >= {low}
            GROUP BY 1 ORDER BY 1""",
        "databases": """SELECT database_oid,count(*) FROM trace_spans
            GROUP BY 1 ORDER BY 1""",
        "control": "SELECT sum(ntuples) FROM trace_spans",
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", help="baseline PostgreSQL socket directory")
    parser.add_argument("after", help="candidate PostgreSQL socket directory")
    parser.add_argument("--groups", action="store_true",
                        help="also time text grouping with and without filters")
    parser.add_argument("--pairs", type=int, default=15)
    args = parser.parse_args()
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["query", "round", "arm", "execution_ms", "planning_ms"])
    with ExitStack() as stack:
        reference = session(stack, args.before, "off")
        arms = [session(stack, h, "auto") for h in (args.before, args.after)]
        workload = queries(reference)
        if args.groups:
            workload.update({
                "names": "SELECT name,count(*) FROM trace_spans GROUP BY 1 ORDER BY 1",
                "node_types": "SELECT node_type,count(*) FROM trace_spans GROUP BY 1 ORDER BY 1",
                "filtered_nodes": """SELECT node_type,count(*),sum(ntuples)
                    FROM trace_spans WHERE span_type=6 GROUP BY 1 ORDER BY 1""",
            })
        for name, query in workload.items():
            expected = sql(reference, query)
            for p in arms:
                if sql(p, query) != expected:
                    raise ValueError(f"{name} differs from the row executor")
            for i in range(-1, args.pairs):
                for arm in (i % 2, 1 - i % 2):
                    plan = json.loads(sql(arms[arm], "EXPLAIN (ANALYZE, TIMING OFF, "
                                                   "SUMMARY, FORMAT JSON) " + query))[0]
                    out.writerow([name, i, arm, plan["Execution Time"], plan["Planning Time"]])
            sys.stdout.flush()


if __name__ == "__main__":
    main()
