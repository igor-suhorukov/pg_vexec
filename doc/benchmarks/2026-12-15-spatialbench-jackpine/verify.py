#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the archived comparisons and print the paired medians."""
import csv
from collections import defaultdict
import io
import json
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def records(archive, name):
    return list(csv.DictReader(io.TextIOWrapper(archive.open(name), newline="")))


def pairs(rows, group, subject, value, first_round):
    trials = defaultdict(dict)
    for row in rows:
        trial = int(row["round"])
        if trial >= first_round:
            arms = trials[row[group], trial]
            arm = row[subject][-1]
            if arm in arms:
                raise ValueError(f"Duplicate benchmark row: {row}")
            arms[arm] = float(row[value])
    results = defaultdict(list)
    for (name, _), arms in trials.items():
        results[name].append((arms["0"], arms["1"]))
    return results


def print_pairs(results, unit):
    for case, trials in results.items():
        before, after = map(median, zip(*trials))
        change = 100 * (median(b / a for a, b in trials) - 1)
        print(f"{case}: {before:.3f} -> {after:.3f} {unit}, {change:+.2f}% ({len(trials)} pairs)")


def verify_shapes(archive, name):
    shapes = json.loads(archive.read(name))
    assert len(shapes) == 43
    for query, (before, after) in shapes.items():
        if before != after:
            raise ValueError(f"ClickBench Q{query}: plan shape differs")


def main():
    with ZipFile(Path(__file__).with_name("measurements.zip")) as archive:
        for name in ("jack-measured", "jack-btree", "spatial-nozone", "spatial-zone", "materialized-measured"):
            print_pairs(pairs(records(archive, name + "/times.csv"), "case", "arm", "exec_ms", 0), "ms")
        for label, name in (("first", "click"), ("repeat", "click/confirm"),
                            ("reversed", "click/reverse")):
            results = pairs(records(archive, name + "/all.csv"), "case", "arm", "exec_ms", 0)
            before, after = (sum(median(t[arm] for t in trials) for trials in results.values())
                             for arm in range(2))
            if label == "reversed":
                before, after = after, before
            print(f"ClickBench {label}: {before:.3f} -> {after:.3f} ms (sum of 43 medians)")
            verify_shapes(archive, name + "/shapes.json")
        for name in ("spatial-q6-auto", "spatial-q8-auto", "spatial-q9-auto", "q10-repeat"):
            print_pairs(pairs(records(archive, f"screen/{name}/times.csv"), "case", "arm", "exec_ms", 0), "ms")
        first_manifest = records(archive, "release-manifest.csv")
        assert len(first_manifest) == 30
        assert all(int(r["files"]) == {"postgres": 243, "postgis": 137}[r["suite"]] for r in first_manifest)
        repeated = records(archive, "release-repeat-manifest.csv")
        assert sum(r["suite"] == "postgres" and int(r["files"]) == 243 for r in repeated) == 12
        for suffix in ("pairs", "repeat"):
            name = f"pgsql-{suffix}.csv"
            print(name)
            print_pairs(pairs(records(archive, name), "mode", "server", "wall_s", 1), "s")
        for mode in ("off", "auto", "force"):
            name = f"gis-repeat-{mode}.csv"
            rows = records(archive, name)
            assert len(rows) == 10
            assert len({r["output_sha256"] for r in rows}) == 1
            assert all(int(r["tests"]) == 139 and int(r["skipped"]) == 0 for r in rows)
            print(name)
            print_pairs(pairs(rows, "mode", "server", "wall_s", 1), "s")
            print_pairs(pairs(rows, "mode", "server", "active_ms", 1), "active ms")
        print(archive.read("spatial-q12-full-check.txt").decode().strip())


if __name__ == "__main__":
    main()
