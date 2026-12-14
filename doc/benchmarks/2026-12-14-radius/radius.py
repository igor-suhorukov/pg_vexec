#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure inclusive planar point radius joins on OSM way centres or a grid."""
import argparse
import csv
import json
import os
from pathlib import Path
import runpy
import sys

root = Path(__file__).resolve().parents[1]
paired = runpy.run_path(str(root / "2026-12-12-expressions-and-aggregates/paired.py"))
sql = paired["sql"]
settings = """
SET jit=off;
SET max_parallel_workers_per_gather=0;
SET work_mem='4MB';
SET vexec.mode=off;
"""
setup = settings + """
CREATE TEMP TABLE sites AS
  SELECT id, ST_Transform(centre,3857)::geometry(Point,3857) AS g
  FROM preimport_ways_32767 ORDER BY id;
CREATE TEMP TABLE anchors AS SELECT * FROM sites ORDER BY id LIMIT 128;
ANALYZE sites;
ANALYZE anchors
"""
grid = settings + """
CREATE TEMP TABLE sites AS
  SELECT i AS id, ST_Point(1000*(i%128),1000*(i/128),3857)::geometry(Point,3857) AS g
  FROM generate_series(0,16383) i;
CREATE TEMP TABLE anchors AS
  SELECT i AS id, ST_Point(1000*i,1000*((i*37)%128),3857)::geometry(Point,3857) AS g
  FROM generate_series(0,127) i;
ANALYZE sites;
ANALYZE anchors
"""
points = "SELECT a.id AS site,b.id AS anchor FROM sites a JOIN anchors b ON "
distance = "ST_Distance(a.g,b.g) <= {r}"
within = "ST_DWithin(a.g,b.g,{r})"


def verify(session, query):
    sql(session, "CREATE TEMP TABLE actual AS " + query)
    # Compare projected pairs as bags, with the checker itself on native SQL.
    sql(session, "SET vexec.mode=off")
    if sql(session, """SELECT NOT EXISTS (
           (TABLE actual EXCEPT ALL TABLE oracle)
           UNION ALL (TABLE oracle EXCEPT ALL TABLE actual))""").strip() != "t":
        raise ValueError("changed matching pairs for " + query)
    sql(session, "DROP TABLE actual")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    parser.add_argument("--cpu", type=int, default=4)
    parser.add_argument("--pairs", type=int, default=12)
    parser.add_argument("--reverse", action="store_true")
    parser.add_argument("--plans", type=Path, required=True)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--controls", action="store_true",
                       help="test near-total overlap and the default auto row cutoff")
    group.add_argument("--threshold", action="store_true",
                       help="measure lowering min_rows locally on 4,096 sites")
    group.add_argument("--holdout", action="store_true",
                       help="use disjoint inputs and a different radius")
    group.add_argument("--grid", action="store_true",
                       help="generate an independent 128 by 128 grid without OSM files")
    args = parser.parse_args()
    plans = {}
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow("index,anchors,radius,matches,arm,round,position,planning_ms,execution_ms".split(","))
    with paired["connect"](args.socket) as s:
        os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
        sql(s, grid if args.grid else setup)
        scenarios = [(False, 128, [0, 5000, 50000, 300000]),
                     (True, 128, [5000, 50000, 300000]), (True, 1, [5000])]
        if args.grid:
            scenarios = [(False, 128, [5000, 200000]), (True, 128, [5000])]
        if args.holdout:
            scenarios = [(False, 128, [10000]), (True, 128, [10000])]
            sql(s, """TRUNCATE anchors;
                INSERT INTO anchors SELECT * FROM sites ORDER BY id DESC LIMIT 128;
                DELETE FROM sites WHERE id IN (SELECT id FROM anchors);
                ANALYZE sites; ANALYZE anchors""")
        if args.controls:
            scenarios = [(False, 128, [2000000]), (False, 128, [5000])]
        if args.threshold:
            scenarios = [(False, 128, [5000, 50000, 2000000]), (True, 128, [5000]),
                         (True, 1, [5000])]
            sql(s, "BEGIN; DELETE FROM sites WHERE id > "
                "(SELECT id FROM sites ORDER BY id OFFSET 4095 LIMIT 1); ANALYZE sites")
        for indexed, size, radii in scenarios:
            if args.controls and radii == [5000]:
                sql(s, "SET vexec.mode=off; DELETE FROM sites WHERE id > "
                    "(SELECT id FROM sites ORDER BY id OFFSET 4095 LIMIT 1); ANALYZE sites")
            if indexed and size == 128:
                sql(s, "CREATE INDEX ON sites USING gist(g)")
            if size == 1:
                sql(s, "DELETE FROM anchors WHERE id<>(SELECT min(id) FROM anchors); ANALYZE anchors")
            for radius in radii:
                arms = {"distance": ("auto", distance), "within": ("auto", within),
                        "native_within": ("off", within)}
                if args.controls and radius == 5000:
                    arms["force_within"] = ("force", within)
                if args.threshold:
                    arms = {"distance": ("auto", distance), "within": ("auto", within),
                            "local": ("auto", within)}

                def configure(name):
                    cmd = "SET vexec.mode=" + arms[name][0]
                    if args.threshold:
                        cmd += "; SET LOCAL vexec.min_rows=" + ("4096" if name == "local" else "10000")
                    sql(s, cmd)

                sql(s, "SET vexec.mode=off; CREATE TEMP TABLE oracle AS " +
                    points + distance.format(r=radius))
                matches = int(sql(s, "SELECT count(*) FROM oracle"))
                for arm, (_, expr) in arms.items():
                    configure(arm)
                    verify(s, points + expr.format(r=radius))
                sql(s, "DROP TABLE oracle")
                for i in range(-3, args.pairs):
                    order = list(arms)
                    k = i % len(order)
                    order = order[k:] + order[:k]
                    if (i // len(order) + args.reverse) % 2:
                        order.reverse()
                    for pos, arm in enumerate(order):
                        _, expr = arms[arm]
                        configure(arm)
                        query = "SELECT count(*) FROM sites a JOIN anchors b ON " + expr.format(r=radius)
                        if i == -3 and int(sql(s, query)) != matches:
                            raise ValueError((arm, radius, "count mismatch"))
                        doc = json.loads(sql(s, paired["EXPLAIN"] + query))[0]
                        if i == 0:
                            plans[f"{indexed}-{size}-{radius}-{arm}"] = doc
                        out.writerow([int(indexed), size, radius, matches, arm, i, pos,
                                      doc["Planning Time"], doc["Execution Time"]])
                    sys.stdout.flush()
        if args.threshold:
            sql(s, "ROLLBACK")
    args.plans.write_text(json.dumps(plans, indent=1) + "\n")


if __name__ == "__main__":
    main()
