# SPDX-License-Identifier: Apache-2.0
"""Compare two cloned JOB installations. Pass libpq database names or URIs."""
import argparse
import csv
import hashlib
import json
import subprocess
import tarfile
from pathlib import Path

ARCHIVE = (Path(__file__).resolve().parent.parent /
           "2026-12-18-job-regression-fixes/03-off-auto-measurements.tar.gz")
FLAGS = ("SET vexec.enable_adaptive_join=on; SET vexec.enable_batch_lookup=on; "
         "SET vexec.enable_robust_transfer=on;")
EXPLAIN = "EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, SETTINGS, VERBOSE, FORMAT JSON) "


def run(database, candidate, query):
    setup = "SET vexec.mode=auto; SET statement_timeout=180000; "
    if candidate:
        setup += FLAGS
    return subprocess.check_output(
        ["psql", "-XqAt", "-vON_ERROR_STOP=1", "-d", database],
        input=setup + "\n" + query + ";\n", text=True, timeout=200)


def signature(node):
    ignored = {"Startup Cost", "Total Cost", "Plan Rows", "Plan Width", "Plans", "Disabled Nodes"}
    return {k: v for k, v in node.items() if k not in ignored} | {
        "Plans": [signature(child) for child in node.get("Plans", [])]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline")
    parser.add_argument("candidate")
    parser.add_argument("--queries", nargs="+", default=["6d", "17a", "17b"])
    parser.add_argument("--pairs", type=int, default=3)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir()
    databases = [args.baseline, args.candidate]
    with tarfile.open(ARCHIVE) as archive:
        reference = {r["query"]: r["off"]["csv"] for r in map(
            json.loads, archive.extractfile("final-off-auto-4241ecd/answers.jsonl"))}
        queries = {q: archive.extractfile(f"queries/{q}.sql").read().decode().strip().rstrip(";")
                   for q in reference}
    assert len(queries) == 113
    with (args.output / "answers.csv").open("w") as f:
        answers = csv.writer(f)
        answers.writerow(["query", "plan_changed", "matched_off_sha256"])
        for q in sorted(queries, key=lambda name: (int(name[:-1]), name[-1])):
            sql = queries[q]
            explain = "EXPLAIN (SETTINGS, VERBOSE, FORMAT JSON) " + sql
            plans = [signature(json.loads(run(db, arm, explain))[0]["Plan"])
                     for arm, db in enumerate(databases)]
            raw = run(args.candidate, True,
                      f"COPY ({sql}) TO STDOUT WITH (FORMAT CSV, FORCE_QUOTE *)")
            assert raw == reference[q], q
            answers.writerow([q, plans[0] != plans[1], hashlib.sha256(raw.encode()).hexdigest()])
    with (args.output / "samples.csv").open("w") as f:
        times = csv.writer(f)
        times.writerow(["query", "round", "arm", "execution_ms", "planning_ms"])
        for i, q in enumerate(args.queries):
            for r in range(-1, args.pairs):
                first = (i + r) % 2
                for arm in (first, 1 - first):
                    plan = json.loads(run(databases[arm], arm, EXPLAIN + queries[q]))[0]
                    times.writerow([q, r, arm, plan["Execution Time"], plan["Planning Time"]])


if __name__ == "__main__":
    main()
