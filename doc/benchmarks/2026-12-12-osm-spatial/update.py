#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Time the way assignment UPDATE in the supplied update_apply.sql."""
import argparse
import json
from pathlib import Path
import statistics

from load import COPY, paired, sql


def statements(update, materialize):
    if not materialize:
        return [update]
    head, query = update.split("FROM (", 1)
    query, tail = query.rsplit(") h", 1)
    return ["CREATE TEMP TABLE assigned ON COMMIT DROP AS " + query,
            head + "FROM assigned h" + tail]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("source", type=Path)
    parser.add_argument("--pairs", type=int, default=17)
    parser.add_argument("--memory", type=int, default=128)
    parser.add_argument("--page-cost", type=float, default=1.1)
    parser.add_argument("--materialize", action="store_true",
                        help="time assignment CTAS plus the UPDATE on the second server")
    parser.add_argument("--no-nestloop", action="store_true",
                        help="discourage nested loops only during the assignment CTAS")
    args = parser.parse_args()
    if args.no_nestloop and not args.materialize:
        parser.error("--no-nestloop requires --materialize")
    source = args.source.read_text()
    start = source.index("UPDATE osm_delta_ways p SET")
    update = source[start:source.index(";", start)]
    queries = ([update], statements(update, args.materialize))
    setup = COPY.replace("CREATE TABLE staged", "CREATE UNLOGGED TABLE staged")
    setup = setup.replace("staged", "osm_delta_ways") + f"""
        ANALYZE osm_delta_ways;
        SET LOCAL work_mem='{args.memory}MB';
        SET LOCAL random_page_cost={args.page_cost};
    """
    with paired["connect"](args.before) as a, paired["connect"](args.after) as b:
        # Start with the same physical input for every UPDATE.
        sessions = (a, b)
        plans = [set(), set()]

        def execute(j, mode, explain):
            sql(sessions[j], setup + f"SET LOCAL vexec.mode={mode}")
            elapsed = 0
            for query in queries[j]:
                tune = args.no_nestloop and query.startswith("CREATE")
                if tune:
                    sql(sessions[j], "SET LOCAL enable_nestloop=off")
                if explain:
                    entry = json.loads(sql(sessions[j], paired["EXPLAIN"] + query))[0]
                    plans[j].add(" ".join(paired["nodes"](entry["Plan"])))
                    elapsed += entry["Execution Time"]
                else:
                    sql(sessions[j], query)
                if tune:
                    sql(sessions[j], "SET LOCAL enable_nestloop=DEFAULT")
            return elapsed

        results = []
        for j, mode in [(0, "off"), (0, "auto"), (1, "auto")]:
            execute(j, mode, False)
            rows = sql(sessions[j], "SELECT id,h3_3_multi_regions FROM osm_delta_ways")
            results.append(sorted(rows.splitlines()))
            sql(sessions[j], "ROLLBACK")
        if results[0] != results[1] or results[0] != results[2]:
            raise ValueError("different updated cell arrays")
        times = [[], []]
        for i in range(-2, args.pairs):
            for j in (i % 2, 1 - i % 2):
                elapsed = execute(j, "auto", True)
                sql(sessions[j], "ROLLBACK")
                if i >= 0:
                    times[j].append(elapsed)
        print("ways", len(results[0]), "pairs", args.pairs, "work_mem_MB", args.memory,
              "random_page_cost", args.page_cost, "median_ms", *map(statistics.median, times),
              "p10_p90", *map(paired["bounds"], times))
        print("plans", *plans)


if __name__ == "__main__":
    main()
