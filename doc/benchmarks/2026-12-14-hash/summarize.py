#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Recheck the archive and report medians without any database dependencies."""
from collections import defaultdict
import csv
from io import TextIOWrapper
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def read(z, path):
    with z.open(path + ".csv") as f:
        return list(csv.DictReader(TextIOWrapper(f, encoding="utf8")))


def group(rows, key):
    result = defaultdict(list)
    for row in rows:
        result[row[key]].append(row)
    return result


def timing(a, b):
    change = 100 * (median(y/x for x, y in zip(a, b)) - 1)
    wins = sum(y < x for x, y in zip(a, b))
    return f"{median(a):.3f} -> {median(b):.3f} ({change:+.2f}%, {wins}/{len(a)} faster)"


def joins(z, path, n):
    for case, rows in group(read(z, path), "case").items():
        assert len(rows) == n and {int(r["round"]) for r in rows} == set(range(n))
        assert len({(r["rows"], r["sum"], r["old"], r["new"]) for r in rows}) == 1
        assert all(int(r["new_kb"]) <= int(r["old_kb"]) and
                   r["new_temp"] == r["old_temp"] for r in rows)
        first = rows[0]
        if first["old"] != first["new"]:
            assert first["old"] == "fingerprints" and first["new"] == "heads"
            assert int(first["new_slots"]) <= int(first["old_slots"]) * 2
        print(path, case, first["old"], first["new"],
              timing(*([float(r[t+"_ms"]) for r in rows] for t in ("old", "new"))))


def releases(z, prefix):
    manifest = read(z, prefix+"compare")
    modes = ["auto", "force"] if prefix else ["auto", "force", "off"]
    for file in ["pg"] + ["gis-"+m for m in modes]:
        pg = file == "pg"
        suite = "postgres" if pg else "postgis"
        for mode, rows in group(read(z, prefix+file), "mode").items():
            a, b = [], []
            for i, pair in group(rows, "round").items():
                x, y = sorted(pair, key=lambda r: r["server"])
                assert x["server"].endswith("0") and y["server"].endswith("1")
                assert x["tests"] == y["tests"] == ("243" if pg else "139")
                assert x["failed"] == y["failed"]
                key = "failures" if pg else "output_sha256"
                assert x[key] == y[key]
                matches = [r for r in manifest if r["suite"] == suite and r["mode"] == mode
                           and r["round"] == i and r["files"] == ("243" if pg else "137")]
                assert len(matches) == 1 and len(matches[0]["matching_sha256"]) == 64
                if int(i):
                    a.append(float(x["wall_s"]))
                    b.append(float(y["wall_s"]))
            assert len(a) == (2 if file == "gis-off" else 6)
            print(prefix+file, mode, timing(a, b))


def main():
    with ZipFile(Path(__file__).with_name("measurements.zip")) as z:
        if z.testzip() is not None:
            raise ValueError("Corrupt archive")
        for name in ["postgres", "arrow"]:
            joins(z, name, 17)
        for cpu in ["4", "7"]:
            joins(z, "controls"+cpu, 51)
            joins(z, "focused/controls"+cpu, 101)
            joins(z, "isolated/controls"+cpu, 61)
            joins(z, "deferred/controls"+cpu, 51)
            for pair in ["c0-c1", "c0-s0", "c1-s1"]:
                for n in ["150000", "1000000"]:
                    key = f"counts/{cpu}-{pair}-{n}"
                    row, = read(z, key)
                    assert row["query"] == "scan_count" and row["old_plan"] == row["new_plan"]
                    print(key, "paired ratio", row["paired_ratio"])
            for name in ["general", "spatial", "repeatgeneral", "repeatspatial",
                         "focused/repeatgeneral", "isolated/repeatgeneral"]:
                rows = read(z, name+cpu)
                assert all(r["old_plan"] == r["new_plan"] for r in rows)
                print(name+cpu, len(rows), "same plans, median paired ratio",
                      round(median(float(r["paired_ratio"]) for r in rows), 5))
        for prefix in ["", "fresh/"]:
            releases(z, prefix)


if __name__ == "__main__":
    main()
