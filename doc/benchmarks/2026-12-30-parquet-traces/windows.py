#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure paired count(*) queries over progressively wider trace windows."""
import argparse
import csv
import json
import sys
from contextlib import ExitStack
from datetime import datetime

from measure import session, sql


def total(plan, field):
    return plan.get(field, 0) + sum(total(child, field) for child in plan.get("Plans", []))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", help="baseline PostgreSQL socket directory")
    parser.add_argument("after", help="candidate PostgreSQL socket directory")
    parser.add_argument("--pairs", type=int, default=25)
    args = parser.parse_args()
    if args.pairs < 1:
        parser.error("--pairs must be positive")
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["percent", "round", "arm", "count", "execution_ms", "planning_ms",
                  "units_from_statistics", "filter_batches_from_statistics"])
    with ExitStack() as stack:
        ref = session(stack, args.before, "off")
        servers = [session(stack, h, "auto") for h in (args.before, args.after)]
        bounds = sql(ref, "SELECT min(start_time), max(end_time) FROM trace_spans")
        start, end = (datetime.fromisoformat(x) for x in bounds.strip().split("|"))
        if end <= start:
            raise ValueError("Expected a positive time range")
        for pct in (1, 10, 30, 60, 90, 100):
            margin = (end - start) * (0.5 - pct / 200)
            query = (f"SELECT count(*) FROM trace_spans WHERE start_time >= '{start + margin}' "
                     f"AND end_time <= '{end - margin}'")
            expected = sql(ref, query)
            for server in servers:
                if sql(server, query) != expected:
                    raise ValueError(f"Count differs from row execution at {pct}%")
            for i in range(-1, args.pairs):
                for side in (i % 2, 1 - i % 2):
                    result = json.loads(sql(servers[side], "EXPLAIN (ANALYZE, VERBOSE, "
                                            "FORMAT JSON, TIMING OFF) " + query))[0]
                    plan = result["Plan"]
                    out.writerow([pct, i, side, int(expected),
                                  result["Execution Time"], result["Planning Time"],
                                  total(plan, "Units From Statistics"),
                                  total(plan, "Filter Batches From Statistics")])
            sys.stdout.flush()


if __name__ == "__main__":
    main()
