#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Time complete way assignment, including resolving both psql expressions."""
import argparse
import csv
import json
import os
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-14-plan-check"))
from assignment import COPY, CTAS, bounded, include, paired, sql

grouped = bounded.replace("&& :batch_extent", "&& ANY (:batch_extents)")
variants = {"original": CTAS, "box": CTAS, "extent": bounded, "grouped": grouped}
fixtures = {
    "compact": "",
    "outliers": """
        UPDATE staged SET linestring=ST_GeomFromText('LINESTRING(-170 -60,-169 -60)',4326)
          WHERE id=(SELECT min(id) FROM staged);
        UPDATE staged SET linestring=ST_GeomFromText('LINESTRING(170 60,171 60)',4326)
          WHERE id=(SELECT max(id) FROM staged);
    """,
    "clusters": "UPDATE staged SET linestring=ST_Translate(linestring,-120,-30) WHERE id%2=0",
    "single": """
        CREATE TABLE small AS SELECT * FROM staged ORDER BY id LIMIT 1;
        ALTER TABLE staged RENAME TO original;
        ALTER TABLE small RENAME TO staged;
    """,
}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("socket")
    p.add_argument("--cpu", type=int, default=5)
    p.add_argument("--pairs", type=int, default=17)
    p.add_argument("--memory", type=int, default=128)
    p.add_argument("--reverse", action="store_true")
    p.add_argument("--plans", type=Path)
    p.add_argument("--inputs", choices=["/input", "/inputs"], default="/inputs")
    args = p.parse_args()
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow("fixture,variant,round,rows,planning_ms,execution_ms,wall_ms".split(","))
    plans = {}
    with paired["connect"](args.socket) as s:
        os.sched_setaffinity(int(sql(s, "SELECT pg_backend_pid()")), {args.cpu})
        for name, change in fixtures.items():
            sql(s, COPY.replace("/inputs/", args.inputs + "/") +
                f"SET LOCAL work_mem='{args.memory}MB';" + change)
            sql(s, CTAS)
            expected = sorted(sql(s, "TABLE assigned").splitlines())
            sql(s, "DROP TABLE assigned; SET LOCAL vexec.mode=auto")
            for i in range(-3, args.pairs):
                arms = list(variants)
                k = i % len(arms)
                arms = arms[k:] + arms[:k]
                if (i // len(arms) + args.reverse) % 2:
                    arms.reverse()
                for arm in arms:
                    sql(s, "SET LOCAL enable_nestloop=" + ("off" if arm == "box" else "on"))
                    prefix = include if arm in ("extent", "grouped") else ""
                    start = time.perf_counter_ns()
                    doc = json.loads(sql(s, prefix + paired["EXPLAIN"] + variants[arm]))[0]
                    ms = round((time.perf_counter_ns() - start) / 1e6, 3)
                    if i in (-3, 0, args.pairs-1):
                        if sorted(sql(s, "TABLE assigned").splitlines()) != expected:
                            raise ValueError((name, arm, "ordered arrays differ from native"))
                    sql(s, "DROP TABLE assigned")
                    if i == 0:
                        plans[f"{name}-{arm}"] = doc
                    if i >= 0:
                        out.writerow([name, arm, i, len(expected), doc["Planning Time"],
                                      doc["Execution Time"], ms])
                sys.stdout.flush()
            sql(s, "ROLLBACK")
    if args.plans:
        args.plans.write_text(json.dumps(plans, indent=1) + "\n")


if __name__ == "__main__":
    main()
