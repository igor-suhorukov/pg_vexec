#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Interleave spatial window queries on identical copies of the OSM polygon heap."""
import argparse
import csv
import json
import os
import random
import statistics
import sys
from indexes import sql, paired

WINDOWS = {"city": "98,12,102,16", "region": "72,1,114,23", "broad": "-90,-70,90,70"}
METHODS = {"none": None, "gist": "gist(bounds)", "spgist": "spgist(bounds)",
           "brin16": "brin(bounds) WITH (pages_per_range=16)",
           "brin128": "brin(bounds) WITH (pages_per_range=128)"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    parser.add_argument("--cpu", type=int, required=True)
    parser.add_argument("--rounds", type=int, default=19)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["socket", "cpu", "rounds", "order", "index", "index_bytes", "window",
                  "rows", "median_ms", "p10", "p90", "plan", "rechecks_removed", "local_blocks"])
    rng = random.Random(1949)
    with paired["connect"](args.socket) as s:
        os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
        sql(s, "SET jit=off; SET max_parallel_workers_per_gather=0; SET work_mem='128MB'")
        for order, key in (("random", "hashint4(id),id"), ("geometry", "bounds,id")):
            sql(s, "SET vexec.mode=off")
            tables = {}
            for method, ddl in METHODS.items():
                name = f"cells_{order}_{method}"
                sql(s, f"CREATE TEMP TABLE {name} AS SELECT id,bounds FROM h3_3_bounds_complex"
                       f" ORDER BY {key}; ALTER TABLE {name} ALTER COLUMN bounds SET STATISTICS 200")
                size = 0
                if ddl:
                    sql(s, f"CREATE INDEX {name}_idx ON {name} USING {ddl}")
                    size = int(sql(s, f"SELECT pg_relation_size('{name}_idx')"))
                sql(s, f"VACUUM ANALYZE {name}")
                tables[method] = name, size
            for window, coords in WINDOWS.items():
                sql(s, "SET vexec.mode=off")
                query = "SELECT id FROM {} WHERE ST_Intersects(bounds,ST_MakeEnvelope(" + coords + ",4326))"
                reference = sorted(sql(s, query.format(tables["none"][0])).splitlines())
                sql(s, "SET vexec.mode=auto")
                for name, size in tables.values():
                    if sorted(sql(s, query.format(name)).splitlines()) != reference:
                        raise ValueError(f"{name} disagrees with PostGIS")
                times = {k: [] for k in tables}
                plans = {}
                for r in range(-2, args.rounds):
                    for k in rng.sample(list(tables), len(tables)):
                        entry = json.loads(sql(s, paired["EXPLAIN"] + query.format(tables[k][0])))[0]
                        plan = entry["Plan"]
                        plans[k] = (" ".join(paired["nodes"](plan)),
                                    plan.get("Rows Removed by Index Recheck", 0),
                                    plan["Local Hit Blocks"] + plan["Local Read Blocks"])
                        if r >= 0:
                            times[k].append(entry["Execution Time"])
                for k, vals in times.items():
                    out.writerow([args.socket, args.cpu, args.rounds, order, k, tables[k][1], window,
                                  len(reference), statistics.median(vals), *paired["bounds"](vals), *plans[k]])
                sys.stdout.flush()


if __name__ == "__main__":
    main()
