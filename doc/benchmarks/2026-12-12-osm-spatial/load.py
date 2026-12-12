#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the loader's assignment CTAS directly after COPY FREEZE."""
import argparse
import json
import statistics
import time

from bench import paired, sql

COPY = r"""
BEGIN;
SET LOCAL jit=off;
SET LOCAL vexec.mode=off;
SET LOCAL max_parallel_workers_per_gather=6;
SET LOCAL random_page_cost=1.1;
CREATE TABLE staged (LIKE preimport_ways_32767);
COPY staged(h3_3,h3_8,id,closed,building,highway,scale,centre,bbox,linestring,points,h3_8_regions,tags)
    FROM '/inputs/32767.tsv' DELIMITER E'\t' ESCAPE '\' NULL '\N' CSV FREEZE;
"""
CTAS = """
CREATE TABLE assigned AS
SELECT id, array_agg(h3_3 ORDER BY h3_3) h3_3_multi_regions
FROM (SELECT w.id, h.id h3_3 FROM staged w JOIN h3_3_bounds_complex h
      ON ST_Intersects(w.linestring,h.bounds)
      UNION SELECT w.id, unnest(w.h3_3_multi_regions) FROM staged w) a
GROUP BY id
"""


def trial(sessions, args, seed):
    for session in sessions:
        sql(session, COPY + f"SET LOCAL work_mem='{args.memory}MB'")
        if seed:
            # Add one existing cell twice so UNION has to remove duplicates.
            sql(session, """UPDATE staged w SET h3_3_multi_regions =
                ARRAY[h.h3_3_multi_regions[1], h.h3_3_multi_regions[1]]
                FROM loader h WHERE h.id=w.id""")
        if args.serial:
            sql(session, "SET LOCAL max_parallel_workers_per_gather=0")
        if args.no_nestloop:
            sql(session, "SET LOCAL enable_nestloop=off")
        if args.page_cost is not None:
            sql(session, f"SET LOCAL random_page_cost={args.page_cost}")
        if args.analyze:
            start = time.monotonic()
            sql(session, "ANALYZE staged")
            print("ANALYZE wall ms", round((time.monotonic() - start) * 1000, 3))
    results = []
    for j, mode in [(0, "off"), (0, "auto"), (1, "auto")]:
        sql(sessions[j], f"SET LOCAL vexec.mode={mode};" + CTAS)
        results.append(sorted(sql(sessions[j], "TABLE assigned").splitlines()))
        sql(sessions[j], "DROP TABLE assigned")
    if results[0] != results[1] or results[0] != results[2]:
        raise ValueError("different ordered cell arrays")
    times = [[], []]
    for i in range(-2, args.pairs):
        for j in (i % 2, 1 - i % 2):
            entry = json.loads(sql(sessions[j], paired["EXPLAIN"] + CTAS))[0]
            if i == -2:
                print(j, list(paired["nodes"](entry["Plan"])))
            sql(sessions[j], "DROP TABLE assigned")
            if i >= 0:
                times[j].append(entry["Execution Time"])
    print("seeded", seed, "ways", len(results[0]), "pairs", args.pairs,
          "work_mem_MB", args.memory, "median_ms", *map(statistics.median, times),
          "p10_p90", *map(paired["bounds"], times))
    for session in sessions:
        sql(session, "ROLLBACK")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("--pairs", type=int, default=17)
    parser.add_argument("--memory", type=int, default=128)
    parser.add_argument("--serial", action="store_true")
    parser.add_argument("--no-nestloop", action="store_true")
    parser.add_argument("--page-cost", type=float)
    parser.add_argument("--analyze", action="store_true")
    args = parser.parse_args()
    with paired["connect"](args.before) as a, paired["connect"](args.after) as b:
        for seed in (False, True):
            trial((a, b), args, seed)
