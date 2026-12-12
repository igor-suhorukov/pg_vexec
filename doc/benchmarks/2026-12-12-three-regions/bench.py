#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare region_graph extracts, literal filters and H3 assignments."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import runpy
import statistics
import sys

paired = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                            "2026-12-12-expressions-and-aggregates/paired.py"))
sql = paired["sql"]


def statement(session, city, name):
    shape = "rect" if name == "rect" else "region"
    wkb = sql(session, f"SELECT encode(ST_AsBinary({shape}),'hex') FROM shapes "
                       f"WHERE city='{city.removesuffix('_sample')}'").strip()
    geom = f"ST_GeomFromWKB(decode('{wkb}','hex'),4326)"
    if name == "graph":
        return f"""WITH region AS (SELECT {geom} AS geom)
          SELECT w.id,w.tags,w.points,ST_AsBinary(w.linestring) FROM {city} w,region r
          WHERE (w.highway OR w.tags->'route' IS NOT NULL OR w.tags->'man_made'='pier'
            OR w.tags->'railway'='platform') AND w.linestring && r.geom
            AND ST_Intersects(w.linestring,r.geom) ORDER BY w.id"""
    if name in ("filter", "rect"):
        return f"SELECT id FROM {city} WHERE ST_Intersects(linestring,{geom})"
    if name == "bbox":
        return f"SELECT id FROM {city} WHERE linestring && {geom}"
    pairs = f"""SELECT w.id,h.id h3_3 FROM {city} w JOIN h3_3_bounds_complex h
        ON ST_Intersects(w.linestring,h.bounds)"""
    if name == "pairs":
        return pairs
    # The input has no existing assignments. Preserve the UNION branch.
    return f"""SELECT id,array_agg(h3_3 ORDER BY h3_3) FROM
        ({pairs} UNION SELECT id,unnest(NULL::smallint[]) FROM {city}) t GROUP BY id"""


def digest(session, query, mode):
    sql(session, "SET vexec.mode=" + mode)
    # Sort whole rows on the client to preserve duplicates across plan orders.
    rows = sorted(sql(session, query).splitlines())
    checksum = hashlib.sha256()
    for row in rows:
        checksum.update(row.encode() + b"\n")
    return len(rows), checksum.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("--cpu", type=int, default=4)
    parser.add_argument("--pairs", type=int, default=17)
    parser.add_argument("--cities", nargs="+", default=["berlin", "moscow_sample", "thailand"],
                        choices=["berlin", "moscow", "moscow_sample", "thailand"])
    parser.add_argument("--queries", nargs="+", default=["graph", "filter", "pairs", "assignment"],
                        choices=["graph", "filter", "rect", "bbox", "pairs", "assignment"])
    parser.add_argument("--layout", default="postgres", choices=["postgres", "arrow"])
    parser.add_argument("--mode", default="auto", choices=["auto", "force"])
    parser.add_argument("--after-min-rows", type=int,
                        help="override vexec.min_rows only on the second session")
    args = parser.parse_args()
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["before", "after", "cpu", "pairs", "layout", "mode", "city", "query",
                  "rows", "before_ms", "after_ms", "reduction_pct", "before_p10", "before_p90",
                  "after_p10", "after_p90", "before_plan", "after_plan", "sha256"])
    with paired["connect"](args.before) as a, paired["connect"](args.after) as b:
        for s in (a, b):
            os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
            sql(s, "SET jit=off; SET max_parallel_workers_per_gather=0; SET work_mem='128MB';"
                f"SET vexec.batch_format={args.layout}")
        if args.after_min_rows is not None:
            sql(b, f"SET vexec.min_rows={args.after_min_rows}")
        for city in args.cities:
            for name in args.queries:
                query = statement(a, city, name)
                expected = digest(a, query, "off")
                for s in (a, b):
                    if digest(s, query, args.mode) != expected:
                        raise ValueError(f"results changed for {city} {name}")
                times = [[], []]
                plans = [set(), set()]
                for i in range(-2, args.pairs):
                    for j in (i % 2, 1 - i % 2):
                        entry = json.loads(sql((a, b)[j], paired["EXPLAIN"] + query))[0]
                        plans[j].add(" ".join(paired["nodes"](entry["Plan"])))
                        if i >= 0:
                            times[j].append(entry["Execution Time"])
                x, y = map(statistics.median, times)
                out.writerow([args.before, args.after, args.cpu, args.pairs, args.layout, args.mode,
                              city, name, expected[0], x, y, round(100*(1-y/x), 2),
                              *paired["bounds"](times[0]), *paired["bounds"](times[1]),
                              *(" / ".join(sorted(p)) for p in plans), expected[1]])
                sys.stdout.flush()


if __name__ == "__main__":
    main()
