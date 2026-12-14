#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the implementation archive and report paired medians."""
from collections import defaultdict
import csv
import json
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def rows(name):
    return list(csv.DictReader(data.read(name + ".csv").decode().splitlines()))


def describe(pairs):
    a, b = zip(*pairs)
    relative = 100 * (median(y/x for x, y in pairs) - 1)
    speedup = median(x/y for x, y in pairs)
    return (f"{len(a):3} {median(a):10.4f} -> {median(b):10.4f} "
            f"{relative:+7.2f}% {speedup:7.2f}x")


def targets(name, count, rounds):
    plans = json.loads(data.read(name + ".json"))
    groups = defaultdict(dict)
    for row in rows(name):
        key, i = row["case"], int(row["round"])
        assert i not in groups[key]
        groups[key][i] = (float(row["old_ms"]), float(row["new_ms"]))
        for j in (0, 1):
            join = plans[f"{key}-{j}"]["Plan"]["Plans"][0]
            assert int(row["matches"]) == join["Actual Rows"]
        if row["candidates"]:
            assert int(row["candidates"]) == join.get("Box Candidates", 0)
    assert len(groups) == count
    for key, samples in groups.items():
        assert set(samples) == set(range(-3, rounds))
        print(name, key, describe([samples[i] for i in range(rounds)]))


def suites():
    totals = defaultdict(list)
    for series, n, off in [("release", 4, 1), ("confirm", 6, 2)]:
        digests = {(r["suite"], r["mode"], int(r["round"])): r
                   for r in rows(series + "/manifest")}
        for suite, prefix, failures in [("postgres", "p", (0, 31, 86)),
                                         ("postgis", "r", (0, 3, 9))]:
            for mode, differences in zip(("off", "auto", "force"), failures):
                count = off if mode == "off" and prefix == "r" else n
                name = series + "/" + (mode if prefix == "r" else "pg")
                records = [r for r in rows(name) if r["mode"] == mode]
                assert len(records) == 2 * (count + 1)
                for i in range(count + 1):
                    left, right = sorted((r for r in records if int(r["round"]) == i),
                                         key=lambda r: r["server"])
                    assert [left["server"], right["server"]] == [prefix+"0", prefix+"2"]
                    assert int(left["failed"]) == int(right["failed"]) == differences
                    assert int(left["tests"]) == int(right["tests"]) == (243 if prefix == "p" else 139)
                    digest = digests.pop((suite, mode, i))
                    assert len(digest["matching_sha256"]) == 64
                    assert int(digest["files"]) == (243 if prefix == "p" else 137)
                    if prefix == "r":
                        assert left["output_sha256"] == right["output_sha256"]
                        assert left["skipped"] == right["skipped"] == "0"
                    else:
                        assert left["failures"] == right["failures"]
                    if i:
                        for key in ("wall_s", "active_ms"):
                            if key in left:
                                totals[suite, mode, key].append((float(left[key]), float(right[key])))
        assert not digests
    for case, pairs in totals.items():
        print(*case, describe(pairs))


def control(name, pairs):
    summary = {r["query"]: r for r in rows(name)}
    raw = defaultdict(dict)
    for row in rows(name + "-raw"):
        raw[row["query"]][int(row["round"])] = (float(row["old_ms"]), float(row["new_ms"]))
    assert raw.keys() == summary.keys()
    for k, r in summary.items():
        assert r["old_plan"] == r["new_plan"]
        assert set(raw[k]) == set(range(pairs))
        assert float(r["paired_ratio"]) == round(median(y/x for x, y in raw[k].values()), 5)
    return {k: float(r["paired_ratio"]) for k, r in summary.items()}


def sweeps(folder):
    flagged = None
    for name, pairs, size in [("general", 13, 382), ("repeat", 81, None),
                              ("spatial", 31, 9), ("sentinel", 151, 5)]:
        runs = [control(f"{folder}/{name}{cpu}", pairs) for cpu in (4, 7)]
        assert runs[0].keys() == runs[1].keys()
        if size:
            assert len(runs[0]) == size
        else:
            assert runs[0].keys() == flagged
        flagged = {k for k in runs[0] if min(r[k] for r in runs) > 1.015}
        print(folder, name, len(runs[0]), [median(r.values()) for r in runs], sorted(flagged))


def focused():
    for cpu in (4, 7):
        print("retest", cpu, control(f"retest/check{cpu}", 151))
        for arm in ("02", "23", "03", "00", "22"):
            print(arm, cpu, control(f"focused/{arm}-{cpu}", 301))
        for arm in ("02", "23", "03", "00"):
            print("idle", arm, cpu, control(f"alone/{arm}-{cpu}", 201))


with ZipFile(Path(__file__).with_name("implementation.zip")) as data:
    assert data.testzip() is None
    assert b"All 51 tests passed" in data.read("core.log")
    assert b"12 metamorphic cases passed" in data.read("core.log")
    assert b"All 16 tests passed" in data.read("pack.log")
    for layout in ("postgres", "arrow"):
        assert data.read(f"edges-{layout}.txt").rstrip().endswith(b"ROLLBACK")
    targets("distance", 8, 12)
    targets("small", 6, 12)
    targets("both", 14, 12)
    targets("retest/trial", 10, 21)
    suites()
    for cpu in (4, 7):
        for arm in ("23", "02", "03", "22"):
            print("follow-up", arm, cpu, control(f"trial-controls/{arm}-{cpu}", 301))
    sweeps("controls")
    sweeps("trial-controls")
    focused()
