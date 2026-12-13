#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Show parent-first timings and the distribution of paired release changes."""
import csv
from collections import defaultdict
from pathlib import Path
from statistics import median, quantiles

HERE = Path(__file__).resolve().parent


def read(stem):
    with (HERE / (stem + ".csv")).open() as f:
        yield from csv.DictReader(f)


def queries():
    runs = defaultdict(dict)
    for r in read("measurements"):
        a, b = float(r["before_ms"]), float(r["after_ms"])
        if int(Path(r["before"]).name[1:]) > int(Path(r["after"]).name[1:]):
            a, b = b, a
        runs[r["run"]][r["query"]] = (a, b)
    for run, names in {
        "cal2": ["d_year", "d_doy", "by_month"],
        "iso": ["d_week", "t_isoyear", "by_week"],
        "shift": ["t_minute", "t_second", "by_hour"],
        "signed7": ["recent_minute", "recent_second"],
        "epoch12s": ["recent_num_epoch", "old_num_epoch"],
        "weekday13": ["t_isodow", "weekday"],
    }.items():
        for name in names:
            print(f"{run:11} {name:17}", end="")
            for label in (run, run + "rev"):
                a, b = runs[label][name]
                print(f"  {a:.3f} -> {b:.3f} ms  {100 * (b / a - 1):+5.1f}%", end="")
            print()
    for name in ("self", "combined", "combinedrev", "recent", "recentrev", "million",
                 "general", "generalrev", "spatial", "spatialrev", "geoauto", "geoforce"):
        ratios = [b / a for a, b in runs[name].values()]
        print(f"{name:12} {len(ratios):3} queries   median ratio {median(ratios):.4f}")


def report(mode, *files, column="wall_s"):
    pairs = defaultdict(dict)
    for stem in files:
        for row in read(stem):
            if row["mode"] == mode and row["round"] != "0":
                pair = pairs[(stem, row["round"])]
                build = row["server"][1:]
                if build in pair:
                    raise ValueError(f"Duplicate build in {stem} round {row['round']}")
                pair[build] = float(row[column]) / (1000 if column == "active_ms" else 1)
    a = [p["0"] for p in pairs.values()]
    b = [p["13"] for p in pairs.values()]
    changes = [100 * (y / x - 1) for x, y in zip(a, b)]
    lo, mid, hi = quantiles(changes, n=4, method="inclusive") if len(changes) > 1 else changes * 3
    print(f"{'+'.join(files):16} {column:10} {mode:5} {len(changes):2} pairs"
          f"  {median(a):.3f} -> {median(b):.3f} s  {mid:+.2f}%  [{lo:+.2f}%, {hi:+.2f}%]")


if __name__ == "__main__":
    queries()
    for m in ("auto", "force"):
        report(m, "pg13")
        report(m, "pgrepeat")
        report(m, "pg13", "pgrepeat")
        report(m, m + "13")
        for runs in (("active" + m,), ("quiet" + m,), ("active" + m, "quiet" + m)):
            report(m, *runs)
            report(m, *runs, column="active_ms")
    report("off", "pg13")
    report("off", "off13")
