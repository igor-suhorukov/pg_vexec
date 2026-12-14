#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Print the tables from the measured runs, including warmup-free suite changes."""
import argparse
from collections import defaultdict
import csv
from io import TextIOWrapper
from pathlib import Path
from statistics import median, quantiles
from zipfile import ZipFile


def records(file):
    with TextIOWrapper(samples.open(file + ".csv")) as stream:
        return list(csv.DictReader(stream))


def assignments():
    print("Assignment wall milliseconds and wins against default")
    for file in sorted(samples.namelist()):
        if not file.startswith("assign-"):
            continue
        times = defaultdict(dict)
        for row in records(file[:-4]):
            times[row["case"]][row["round"]] = float(row["wall_ms"])
        default = times["default"]
        for case, rounds in times.items():
            if rounds.keys() != default.keys():
                raise ValueError(file)
            wins = sum(t < default[i] for i, t in rounds.items())
            print(file, case, round(median(rounds.values()), 4), wins, "/", len(rounds))


def scans(experiments):
    focus = (("focus-postgres", "focus-arrow", "million", "local-general-x",
              "local-general-y", "local-width-x", "local-width-y") if experiments else
             ("serial", "partial", "heap-x-0", "heap-x-2", "heap-y-0", "heap-y-2",
              "length-x", "length-y",
              "confirm-x", "confirm-y", "width-x", "width-y"))
    for file in focus:
        for row in records(file):
            print(file, row["query"], row["old_ms"], row["new_ms"], row["wins"], "/", row["pairs"])
    repeats = []
    files = ["general4", "general7", "repeat-x", "repeat-y"]
    if not experiments:
        files.extend(["confirm-x", "confirm-y"])
    for file in files + ["spatial4", "spatial7"]:
        rows = records(file)
        changes = [r["query"] for r in rows if r["old_plan"] != r["new_plan"]]
        ratios = [float(r["paired_ratio"]) for r in rows]
        repeats.append({r["query"] for r, ratio in zip(rows, ratios) if ratio > 1.015})
        print(file, len(rows), "median ratio", median(ratios), "changed plans", changes)
    print("Slower by >1.5% in both sweeps", sorted(set.intersection(*repeats[:2])))
    print("Also in both repeats", sorted(set.intersection(*repeats[:4])))
    if not experiments:
        print("Also in both confirmations", sorted(set.intersection(*repeats[:6])))
    edges = records("edges")
    if len(edges) != 32 or any(r["off"] != r["baseline"] or r["off"] != r["prototype"] for r in edges):
        raise ValueError("edge case mismatch")


def joins():
    for file in ("join13", "join17"):
        times = defaultdict(lambda: defaultdict(list))
        for row in records(file):
            key = (row["build"], row["stride"], row["matches_pct"])
            times[key][row["filter"]].append(float(row["ms"]))
        print(file, "build stride match% stock blocked disabled (ms)")
        for key, arms in times.items():
            print(*key, *(median(arms[f]) for f in ("stock", "blocked", "disabled")))


def release(candidate):
    print("Release suite medians, paired % change and inclusive interquartile range")
    for suite, file, reverse in (("postgres", "pg", "pg-reverse"),
                                 ("postgis", "gis-{}", "{}-reverse")):
        for mode in ("off", "auto", "force"):
            pairs = []
            runs = [file, reverse]
            if suite == "postgis" and mode == "auto" and candidate == "7":
                runs.append("auto-fresh")
            for run in runs:
                rounds = defaultdict(dict)
                for row in records(run.format(mode)):
                    if row["mode"] == mode and int(row["round"]) > 0:
                        rounds[int(row["round"])][row["server"][-1]] = row
                for pair in rounds.values():
                    a, b = pair["0"], pair[candidate]
                    for key in ("tests", "failed", "failures", "skipped", "output_sha256"):
                        if a.get(key) != b.get(key):
                            raise ValueError((run, mode, key))
                    pairs.append((a, b))
            for metric in (["wall_s", "active_ms"] if suite == "postgis" else ["wall_s"]):
                x, y = zip(*[(float(a[metric]), float(b[metric])) for a, b in pairs])
                change = [100 * (b/a - 1) for a, b in zip(x, y)]
                spread = quantiles(change, n=4, method="inclusive")[::2] if len(change) > 1 else []
                print(suite, mode, metric, len(pairs), round(median(x), 4), round(median(y), 4),
                      round(median(change), 3), [round(v, 3) for v in spread])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--experiments", action="store_true", help="read the earlier prototypes")
    earlier = parser.parse_args().experiments
    archive = "measurements.zip" if earlier else "implementation.zip"
    with ZipFile(Path(__file__).with_name(archive)) as samples:
        assignments()
        scans(earlier)
        if earlier:
            joins()
        release("1" if earlier else "7")
