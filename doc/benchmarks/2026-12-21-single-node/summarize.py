#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Recompute the regression and ClickBench comparisons from their paired samples."""
import csv
from collections import defaultdict
from pathlib import Path
from statistics import median


def records(name):
    with Path(__file__).with_name(name).open() as stream:
        yield from csv.DictReader(stream)


def change(before, after):
    return 100 * (after / before - 1)


def suites():
    groups = defaultdict(list)
    for row in records("suites.csv"):
        if int(row["round"]) > 0:
            groups[row["run"], row["suite"], row["mode"]].append(row)
    for label, rows in groups.items():
        for unit in ("s", "active_ms"):
            if rows[0]["before_" + unit]:
                ratios = [change(float(row["before_" + unit]), float(row["after_" + unit]))
                          for row in rows]
                print(*label, unit, len(rows), f"{median(ratios):+.3f}%")


def clickbench():
    groups = defaultdict(lambda: defaultdict(list))
    for row in records("clickbench.csv"):
        if int(row["round"]) >= 0:
            groups[row["run"], row["mode"]][row["query"]].append(
                (float(row["before_ms"]), float(row["after_ms"])))
    answers = {(row["run"], row["mode"], row["query"]) for row in records("answers.csv")}
    for label, queries in groups.items():
        assert len(queries) == 43 and all((*label, q) in answers for q in queries)
        pairs, = {len(rows) for rows in queries.values()}
        before, after = (sum(median(pair[arm] for pair in rows) for rows in queries.values())
                         for arm in (0, 1))
        print(*label, pairs, f"{before:.3f}", f"{after:.3f}", f"{change(before, after):+.3f}%")


def followups():
    for name in ("followup.csv", "long.csv"):
        ratios = defaultdict(list)
        for row in records(name):
            if int(row["round"]) >= 0:
                ratios[row["mode"], row["query"]].append(
                    change(float(row["before_ms"]), float(row["after_ms"])))
        for label, changes in ratios.items():
            print(name, *label, len(changes), f"{median(changes):+.2f}%",
                  sum(c < 0 for c in changes), "wins")


if __name__ == "__main__":
    suites()
    clickbench()
    followups()
