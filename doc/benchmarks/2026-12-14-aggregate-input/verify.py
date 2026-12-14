#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Validate the archived measurements and recompute the paired comparisons."""
from collections import defaultdict
import csv
import json
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def rows(name):
    return list(csv.DictReader(archive.read(name + ".csv").decode().splitlines()))


def describe(pairs):
    before, after = zip(*pairs)
    return (f"{len(pairs):3} pairs {median(before):10.4f} -> {median(after):10.4f} "
            f"{median(x/y for x, y in pairs):6.2f}x "
            f"{100 * (median(y/x for x, y in pairs)-1):+7.2f}%")


def nodes(plan):
    yield plan.get("Custom Plan Provider", plan["Node Type"])
    for child in plan.get("Plans", []):
        yield from nodes(child)


def targeted(name, n):
    plans = json.loads(archive.read(name + ".json"))
    results = defaultdict(dict)
    for row in rows(name):
        case, i = row["case"], int(row["round"])
        assert i not in results[case]
        results[case][i] = row
    assert results.keys() == plans.keys()
    for case, samples in results.items():
        assert set(samples) == set(range(-3, n))
        assert all(samples[i]["first"] != samples[i-1]["first"] for i in range(-2, n))
        pairs = [(float(samples[i]["old_ms"]), float(samples[i]["new_ms"])) for i in range(n)]
        a, b = plans[case]
        assert pairs[0] == (a["Execution Time"], b["Execution Time"])
        assert a["Plan"]["Actual Rows"] == b["Plan"]["Actual Rows"]
        left, right = (list(nodes(doc["Plan"])) for doc in (a, b))
        if name == "full-9999" or (case in ("minmax", "filtered", "g_uniq") and name != "screen"):
            assert left == right
        if (name, case) in (("plain", "counts"), ("groups", "g_sums"),
                             ("filters", "mask"), ("math", "g_revenue")):
            assert "Seq Scan" in left and "VecScan" in right and "VecAgg" in right
        print(name, case, describe(pairs), "/".join(left), "->", "/".join(right))


def controls(name, n):
    summary = {r["query"]: r for r in rows("controls/" + name)}
    raw = defaultdict(dict)
    for row in rows("controls/" + name + "-raw"):
        raw[row["query"]][int(row["round"])] = (float(row["old_ms"]), float(row["new_ms"]))
    assert raw.keys() == summary.keys()
    for key, r in summary.items():
        assert r["old_plan"] == r["new_plan"]
        assert set(raw[key]) == set(range(n))
        ratio = median(y/x for x, y in raw[key].values())
        assert float(r["paired_ratio"]) == round(ratio, 5)
    return {k: float(v["paired_ratio"]) for k, v in summary.items()}


def check_controls():
    for kind, count, pairs in (("general", 382, 13), ("spatial", 9, 31)):
        runs = [controls(kind + cpu, pairs) for cpu in "47"]
        assert len(runs[0]) == count and runs[0].keys() == runs[1].keys()
        flagged = {key for key in runs[0] if min(r[key] for r in runs) > 1.015}
        print(kind, count, "queries,", len(flagged), "flagged")
        if flagged:
            again = [controls(kind + "-recheck" + cpu, 81) for cpu in "47"]
            assert flagged == again[0].keys() == again[1].keys()
            print("Still over 1.5% slower on both CPUs",
                  sorted(key for key in flagged if min(r[key] for r in again) > 1.015))
    for name, cpus, n in (("sentinel", "47", 151), ("catalog", "47", 81), ("index", "56", 400)):
        for cpu in cpus:
            print(name, cpu, controls(name + cpu, n))


def releases():
    totals = defaultdict(list)
    for series, n, off in [("release", 4, 1), ("confirm", 6, 2), ("fresh", 6, 0)]:
        digests = {(r["suite"], r["mode"], int(r["round"])): r
                   for r in rows(series + "/manifest")}
        for suite, prefix, failures in [("postgres", "p", (0, 31, 86)),
                                         ("postgis", "r", (0, 3, 9))]:
            for mode, differences in zip(("off", "auto", "force"), failures):
                if series == "fresh" and (suite != "postgis" or mode != "auto"):
                    continue
                count = off if mode == "off" and suite == "postgis" else n
                server = "u" if series == "fresh" else prefix
                name = series + "/" + (mode if prefix == "r" else "pg")
                records = [r for r in rows(name) if r["mode"] == mode]
                assert len(records) == 2 * (count + 1)
                for i in range(count + 1):
                    a, b = sorted((r for r in records if int(r["round"]) == i),
                                  key=lambda r: r["server"])
                    assert [a["server"], b["server"]] == [server+"0", server+"4"]
                    assert int(a["failed"]) == int(b["failed"]) == differences
                    assert int(a["tests"]) == int(b["tests"]) == (243 if prefix == "p" else 139)
                    digest = digests.pop((suite, mode, i))
                    assert int(digest["files"]) == (243 if prefix == "p" else 137)
                    assert len(digest["matching_sha256"]) == 64
                    if prefix == "r":
                        assert a["output_sha256"] == b["output_sha256"]
                        assert a["skipped"] == b["skipped"] == "0"
                    else:
                        assert a["failures"] == b["failures"]
                    if i:
                        for key in ("wall_s", "active_ms"):
                            if key in a:
                                totals[suite, mode, key].append((float(a[key]), float(b[key])))
        assert not digests
    for case, pairs in totals.items():
        print(*case, describe(pairs), sum(a > b for a, b in pairs), "faster")
        if case[:2] == ("postgis", "auto"):
            print("Original clusters", describe(pairs[:10]))
            print("Fresh clusters", describe(pairs[10:]))


with ZipFile(Path(__file__).with_name("measurements.zip")) as archive:
    assert archive.testzip() is None
    assert b"All 52 tests passed" in archive.read("core.log")
    assert b"12 metamorphic cases passed" in archive.read("core.log")
    assert b"All 16 tests passed" in archive.read("pack.log")
    for layout in ("postgres", "arrow"):
        cases = archive.read(f"edges-{layout}.txt").decode().splitlines()
        assert len(cases) == 6 and all(line.endswith(" batch") for line in cases)
    for stage in ("plain", "groups", "filters", "math"):
        for suffix, pairs in (("", 21), ("-arrow", 21), ("-par", 15)):
            targeted(stage + suffix, pairs)
    for size in (9999, 10000, 150000):
        targeted(f"full-{size}", 17)
    targeted("skew", 16)
    targeted("screen", 9)
    targeted("expr-screen", 13)
    for file in sorted(archive.namelist()):
        if file.startswith("sizes/") and file.endswith(".json"):
            targeted(file[:-5], 9)
    check_controls()
    releases()
