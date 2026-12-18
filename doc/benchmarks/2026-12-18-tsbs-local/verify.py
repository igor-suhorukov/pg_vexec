#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the archived answers and compute the local benchmark medians."""
import csv
import json
from collections import defaultdict
from pathlib import Path
import re
import statistics
import sys

median = statistics.median
data = Path(sys.argv[1])
guards = data / "study/guard/base-final"


def records(path):
    with path.open() as stream:
        return list(csv.DictReader(stream))


def show(label, before, after):
    print(f"{label:50s} {before:10.3f} {after:10.3f} {before/after:7.3f}x")


def tsbs(filename):
    expected = {(r["query"], int(r["window"])): (int(r["rows"]), r["sha256"])
                for r in records(data / "fixture/expected.csv")}
    by_query = defaultdict(dict)
    for line in (data / filename).read_text().splitlines():
        sample = json.loads(line)
        name, i = sample["query"], sample["window"]
        assert (sample["rows"], sample["sha256"]) == expected[name, i]
        key = (i, sample["repeat"], sample["build"])
        assert key not in by_query[name]
        by_query[name][key] = sample
    if filename == "combined.jsonl":
        assert set(by_query) == {"lastpoint", "high-cpu-all", "cpu-max-all-32-24"}
    else:
        assert len(by_query) == 1
    for name, samples in sorted(by_query.items()):
        arms = sorted(set(key[2] for key in samples) - {"base"})
        assert len(arms) == 1
        repeats = 13 if name == "lastpoint" else 3
        assert len(samples) == 6 * repeats * 2
        for field, label in [("server_ms", "first"), ("server_ms", "warm"), ("client_ms", "warm")]:
            keys = [(i, j) for i in range(1, 7) for j in range(repeats) if (j == 0) == (label == "first")]
            totals = [median(samples[i, j, arm][field] for i, j in keys) for arm in ("base", *arms)]
            show(f"{filename} {name} {label} {field}", *totals)


def against_postgres():
    data_rows = [json.loads(line) for line in (data / "vs-off.jsonl").read_text().splitlines()]
    by_key = {(r["query"], r["pair"], r["mode"]): r for r in data_rows}
    assert len(by_key) == 42
    for q in sorted({r["query"] for r in data_rows}):
        for i in range(7):
            assert len({(by_key[q, i, mode]["rows"], by_key[q, i, mode]["sha256"])
                        for mode in ("off", "auto")}) == 1
        show(f"Final off / auto {q} server_ms",
             *(median(by_key[q, i, mode]["server_ms"] for i in range(1, 7))
               for mode in ("off", "auto")))


def execution():
    for workers in (0, 7):
        times = []
        for arm in ("base", "num"):
            plans = (data / f"engine-{arm}.log").read_text()
            values = re.findall(rf"^[1-6] {workers} [012]\n.*?Execution Time: ([0-9.]+)", plans, re.S | re.M)
            assert len(values) == 18
            times.append(median(map(float, values)))
        show(f"CPU filter, {workers} workers, EXPLAIN ms", *times)


def suites():
    for file, n in [("pg", 12), ("pg-force", 7)]:
        rows = records(guards / (file + ".csv"))
        manifest = records(guards / (file + "-manifest.csv"))
        assert len(rows) == 2 * len(manifest) == 2 * n
        assert all(r["files"] == "243" and len(r["matching_sha256"]) == 64 for r in manifest)
        for mode in sorted({r["mode"] for r in rows}):
            selected = [r for r in rows if r["mode"] == mode]
            assert len({(r["tests"], r["failed"], r["failures"]) for r in selected}) == 1
            timed = [r for r in selected if int(r["round"]) > 0]
            show(f"{file} {mode}, wall seconds", *(median(float(r["wall_s"]) for r in timed
                 if r["server"] == arm) for arm in ("base", "candidate")))
    manifest = records(guards / "postgis-manifest.csv")
    assert len(manifest) == 24 and len({r["normalized_sha256"] for r in manifest}) == 1
    assert all(r["outputs"] == "137" for r in manifest)
    for mode in ("off", "auto", "force"):
        rows = records(guards / f"gis-{mode}.csv")
        assert len(rows) == 8 and len({r["output_sha256"] for r in rows}) == 1
        assert len({(r["tests"], r["failed"], r["skipped"], r["returncode"]) for r in rows}) == 1
        assert all(r["tests"] == "139" and r["skipped"] == "0" for r in rows)
        assert all(len(r["plan_name_diffs"].split()) == int(rows[0]["failed"])
                   for r in manifest if r["mode"] == mode)
        for field in ("wall_s", "active_ms"):
            show(f"PostGIS {mode} {field}", *(median(float(r[field]) for r in rows
                 if r["server"] == arm and int(r["round"]) > 0) for arm in ("gis0", "gis1")))


def clickbench(folder, label, count=6):
    assert (guards.parent / "base-base/click-rows.log").read_text().strip() == "10000000"
    answers = records(folder / "click-answers.csv")
    assert len(answers) == 86 and all(r["baseline_sha256"] == r["candidate_sha256"] for r in answers)
    for mode in ("auto", "force"):
        times = defaultdict(list)
        plans = defaultdict(set)
        for direction in ("fwd", "rev"):
            for r in records(folder / f"click-{mode}-{direction}.csv"):
                # measure.py labels logical arms, including after the server swap.
                plans[r["query"]].add(r["plan"])
                if int(r["round"]) >= 0:
                    times[r["query"], r["arm"]].append(float(r["execution_ms"]))
        assert len(times) == 86 and all(len(v) == count for v in times.values())
        assert all(len(v) == 1 for v in plans.values())
        pairs = {q: [median(times[q, arm]) for arm in ("0", "1")] for q in sorted(plans)}
        show(f"ClickBench {label} {mode}, sum of medians ms", *map(sum, zip(*pairs.values())))
        show(f"ClickBench {label} {mode}, geometric mean ms",
             *map(statistics.geometric_mean, zip(*pairs.values())))
        print("  Largest per-query time increases (ms)",
              sorted(((round(b-a, 2), q) for q, (a, b) in pairs.items()), reverse=True)[:5])


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("Assertions are required for digest checks")
    assert "All 55 tests passed" in (data / "icu/results.log").read_text()
    assert "12 metamorphic cases passed" in (data / "icu/results.log").read_text()
    assert "All 16 tests passed" in (data / "postgis-extcheck.log").read_text()
    for file in ["num.jsonl", "batch.jsonl", "batch-v2.jsonl", "probe.jsonl", "combined.jsonl"]:
        tsbs(file)
    against_postgres()
    execution()
    suites()
    clickbench(guards.parent / "base-base", "control")
    clickbench(guards, "candidate")
    clickbench(guards.parent / "control-candidate", "pinned", 12)
