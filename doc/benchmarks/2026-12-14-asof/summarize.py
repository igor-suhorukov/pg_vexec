#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Recompute medians and check the archived measurements without a server."""
from collections import defaultdict
from csv import DictReader
from io import TextIOWrapper
from pathlib import Path
from statistics import median, quantiles
from zipfile import ZipFile


def read(archive, name):
    with archive.open(name + ".csv") as data:
        return list(DictReader(TextIOWrapper(data, encoding="utf8")))


def groups(rows, *keys):
    by = defaultdict(list)
    for row in rows:
        by[tuple(row[k] for k in keys)].append(row)
    return by


def report(samples, key, arms, unit):
    cases = groups(samples, key)
    for arm in arms:
        rows = cases[arm,]
        assert len(rows) == 13 and len({r["round"] for r in rows}) == 13
        print(f" {arm} {median(float(r[unit]) for r in rows):.3f}", end="")
    print()


def releases(z):
    tests = read(z, "compare")
    for name in ["pg", "gis-auto", "gis-reverse", "gis-force", "gis-off", "gis-off-reverse"]:
        raw = read(z, name)
        for (mode,), rows in groups(raw, "mode").items():
            before = {}
            after = {}
            for (i,), pair in groups(rows, "round").items():
                a, b = sorted(pair, key=lambda x: x["server"])
                assert a["failed"] == b["failed"] and a["tests"] == b["tests"]
                if name != "pg":
                    assert a["output_sha256"] == b["output_sha256"]
                else:
                    assert a["failures"] == b["failures"]
                suite = "postgres" if name == "pg" else "postgis"
                manifest = read(z, "reverse-compare") if name.endswith("-reverse") else tests
                assert any(r["suite"] == suite and r["mode"] == mode and r["round"] == i
                           and int(r["files"]) == (243 if suite == "postgres" else 137)
                           for r in manifest)
                if int(i):
                    before[i], after[i] = float(a["wall_s"]), float(b["wall_s"])
            q = quantiles([100*(after[i]/before[i]-1) for i in before], n=4, method="inclusive")
            print(name, mode, len(before), "pairs", a["failed"], "upstream diffs per build",
                  f"{median(before.values()):.3f} -> {median(after.values()):.3f} s",
                  "paired % P25/50/75", *(f"{v:+.2f}" for v in q))


def main():
    with ZipFile(Path(__file__).with_name("measurements.zip")) as z:
        if z.testzip() is not None:
            raise ValueError("Archive checksum failed")
        for file in ["isolated/asof-postgres", "asof-arrow", "asof-postgres"]:
            for (case,), rows in groups(read(z, file), "case").items():
                print(file, case, end="")
                report(rows, "flag", ["off", "on"], "ms")
        for file in ["general4", "general7", "spatial4", "spatial7", "repeat4", "repeat7",
                     "isolated/general", "isolated/spatial"]:
            rows = read(z, file)
            assert all(r["old_plan"] == r["new_plan"] for r in rows)
            print(file, len(rows), "unchanged node lists, median paired ratio",
                  round(median(float(r["paired_ratio"]) for r in rows), 5))
        releases(z)


if __name__ == "__main__":
    main()
