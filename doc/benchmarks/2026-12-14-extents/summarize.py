#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Recompute median assignment times and polygon counts from the archive."""
from csv import DictReader
from io import TextIOWrapper
import json
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def polygons(plan):
    if plan.get("Relation Name") == "h3_3_bounds_complex":
        yield int(plan["Actual Rows"]), int(plan["Actual Loops"])
    for child in plan.get("Plans", []):
        yield from polygons(child)


def main():
    with ZipFile(Path(__file__).with_name("measurements.zip")) as z:
        if z.testzip() is not None:
            raise ValueError("Corrupt archive")
        for path in ["full", "low", "recheck/full", "recheck/low"]:
            docs = json.loads(z.read(path+".json"))
            with z.open(path+".csv") as f:
                data = list(DictReader(TextIOWrapper(f, encoding="utf8")))
            for name in ["compact", "outliers", "clusters", "single"]:
                print(path, name)
                times = {}
                for arm in ["original", "box", "extent", "grouped"]:
                    rows = [r for r in data if r["fixture"] == name and r["variant"] == arm]
                    assert len(rows) == 17 and {int(r["round"]) for r in rows} == set(range(17))
                    assert all(int(r["rows"]) == (1 if name == "single" else 12710) for r in rows)
                    times[arm] = {int(r["round"]): float(r["wall_ms"]) for r in rows}
                    print(" ", arm, median(times[arm].values()), "ms",
                          list(polygons(docs[f"{name}-{arm}"]["Plan"])), "rows per loop, loops",
                          docs[f"{name}-{arm}"]["Plan"]["Temp Written Blocks"], "temp blocks written")
                print("  grouped wins over single", sum(t < times["extent"][i]
                                                       for i, t in times["grouped"].items()))


if __name__ == "__main__":
    main()
