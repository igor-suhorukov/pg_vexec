#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure the full assignment CTAS on one fresh COPY FREEZE input."""
import argparse
import csv
import json
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-osm-spatial"))
from load import COPY, CTAS, paired, sql

# Retain the existing fixture query. Include the cost of resolving its
# extent expression in each timed invocation, even for single-row batches.
helper = Path(__file__).resolve().parents[3] / "modules/vexec_postgis/batch_extent.sql"
include = f"\\set extent_relation staged\n\\set extent_column linestring\n\\i '{helper}'\n"
bounded = CTAS.replace("ON ST_Intersects", "ON h.bounds && :batch_extent AND ST_Intersects")
if CTAS == bounded:
    raise ValueError("assignment fixture has changed")
cases = {"default": CTAS, "box": CTAS, "extent": bounded, "native": CTAS, "native_extent": bounded}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("socket")
    p.add_argument("--pairs", type=int, default=16)
    p.add_argument("--memory", type=int, default=128)
    p.add_argument("--rows", type=int)
    p.add_argument("--seed", action="store_true")
    p.add_argument("--outliers", action="store_true")
    p.add_argument("--cases", nargs="+", choices=cases, default=list(cases))
    p.add_argument("--plans", type=Path)
    args = p.parse_args()
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(["memory_mb", "seed", "rows", "case", "round", "planning_ms",
                     "execution_ms", "wall_ms", "plan"])
    plans = {}
    with paired["connect"](args.socket) as s:
        sql(s, COPY + f"SET LOCAL work_mem='{args.memory}MB'")
        if args.rows:
            sql(s, f"""CREATE TABLE small AS SELECT * FROM staged ORDER BY id LIMIT {args.rows};
                       ALTER TABLE staged RENAME TO original;
                       ALTER TABLE small RENAME TO staged""")
        if args.outliers:
            # Two short lines far from the other ways expand the overall extent.
            sql(s, """UPDATE staged SET linestring=ST_GeomFromText('LINESTRING(-170 -60,-169 -60)',4326)
                        WHERE id=(SELECT min(id) FROM staged);
                      UPDATE staged SET linestring=ST_GeomFromText('LINESTRING(170 60,171 60)',4326)
                        WHERE id=(SELECT max(id) FROM staged)""")
        if args.seed:
            sql(s, """UPDATE staged w SET h3_3_multi_regions =
                      ARRAY[h.h3_3_multi_regions[1],h.h3_3_multi_regions[1]]
                      FROM loader h WHERE h.id=w.id""")
        sql(s, CTAS)
        expected = sorted(sql(s, "TABLE assigned").splitlines())
        sql(s, "DROP TABLE assigned; SET LOCAL vexec.mode=auto")
        for i in range(-3, args.pairs):
            # Rotate the starting case and reverse direction every full cycle.
            k = i % len(args.cases)
            order = args.cases[k:] + args.cases[:k]
            if (i // len(order)) % 2:
                order.reverse()
            for case in order:
                loops = "off" if case == "box" else "on"
                mode = "off" if case.startswith("native") else "auto"
                sql(s, f"SET LOCAL vexec.mode={mode}; SET LOCAL enable_nestloop={loops}")
                start = time.perf_counter_ns()
                prefix = include if case.endswith("extent") else ""
                doc = json.loads(sql(s, prefix + paired["EXPLAIN"] + cases[case]))[0]
                elapsed = round((time.perf_counter_ns() - start) / 1e6, 3)
                if i in (-3, args.pairs - 1):
                    if sorted(sql(s, "TABLE assigned").splitlines()) != expected:
                        raise ValueError(f"{case} differs from native")
                sql(s, "DROP TABLE assigned")
                if i >= 0:
                    plans.setdefault(case, doc)
                    writer.writerow([args.memory, args.seed, len(expected), case, i,
                                     doc["Planning Time"], doc["Execution Time"], elapsed,
                                     " ".join(paired["nodes"](doc["Plan"]))])
            sys.stdout.flush()
        sql(s, "ROLLBACK")
    if args.plans:
        args.plans.write_text(json.dumps(plans, indent=2) + "\n")


if __name__ == "__main__":
    main()
