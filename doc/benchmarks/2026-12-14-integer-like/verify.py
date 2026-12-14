#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Validate the archived measurements and recompute the paired comparisons."""
from collections import defaultdict
import csv
import json
from pathlib import Path
from statistics import median
from math import comb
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
        if case == "exact" and name.startswith(("index", "probe", "repeat", "full-", "bits/")):
            scan = b["Plan"]["Plans"][0]
            assert scan["Node Type"] == "Index Scan" and "Index Cond" in scan and "Filter" in scan
        if name in ("suffix", "contains", "exact") and case == name:
            assert "Seq Scan" in left and "VecScan" in right
        if "/" not in name or name.startswith(("check/", "bits/")):
            print(name, case, describe(pairs), "/".join(left), "->", "/".join(right))
        if name.startswith("probe") and case == "exact":
            totals = [(x + float(samples[i]["old_plan_ms"]),
                       y + float(samples[i]["new_plan_ms"])) for i, (x, y) in enumerate(pairs)]
            print(name, "planning plus execution", describe(totals))


def controls(name, n):
    summary = {r["query"]: r for r in rows(name)}
    raw = defaultdict(dict)
    for row in rows(name + "-raw"):
        raw[row["query"]][int(row["round"])] = (float(row["old_ms"]), float(row["new_ms"]))
    assert raw.keys() == summary.keys()
    for key, r in summary.items():
        if r["old_plan"] != r["new_plan"]:
            assert key == "lazy" and r["old_plan"] == "VecAgg Seq Scan"
            assert r["new_plan"] == "VecAgg VecScan"
        assert set(raw[key]) == set(range(n))
        ratio = median(y/x for x, y in raw[key].values())
        assert float(r["paired_ratio"]) == round(ratio, 5)
    return {k: float(v["paired_ratio"]) for k, v in summary.items()}


def check_controls(prefix):
    for kind, count, pairs in (("general", 382, 13), ("spatial", 9, 31)):
        runs = [controls(prefix + kind + cpu, pairs) for cpu in "47"]
        assert len(runs[0]) == count and runs[0].keys() == runs[1].keys()
        flagged = {key for key in runs[0] if min(r[key] for r in runs) > 1.015}
        print(prefix, kind, count, "queries,", len(flagged), "flagged")
        if flagged:
            again = [controls(prefix + kind + "-recheck" + cpu, 81) for cpu in "47"]
            assert flagged == again[0].keys() == again[1].keys()
            print("Still over 1.5% slower on both CPUs",
                  sorted(key for key in flagged if min(r[key] for r in again) > 1.015))
        if prefix == "controls/":
            for cpu, run in zip("47", runs):
                print(cpu, "median across queries", median(run.values()))
    for name, n in (("sentinel", 151), ("catalog", 81)):
        for cpu in "47":
            print(prefix, name, cpu, controls(prefix + name + cpu, n))


def releases():
    totals = defaultdict(list)
    for series, ver, n, off in [("release", "4", 4, 1), ("confirm", "4", 6, 2),
                                ("final", "12", 7, 2), ("fresh", "12", 7, 0),
                                ("last", "13", 8, 2), ("reversed", "13", 5, 0),
                                ("pg-repeat", "13", 6, 0), ("bits-release", "14", 6, 1),
                                ("bits-fresh", "14", 5, 0)]:
        digests = {(r["suite"], r["mode"], int(r["round"])): r
                   for r in rows(series + "/manifest")}
        for suite, prefix, failures in [("postgres", "p", (0, 31, 86)),
                                         ("postgis", "r", (0, 3, 9))]:
            for mode, differences in zip(("off", "auto", "force"), failures):
                if series == "pg-repeat":
                    if suite != "postgres" or mode != "force":
                        continue
                elif not off and (suite != "postgis" or mode == "off"):
                    continue
                count = off if mode == "off" and suite == "postgis" else n
                server = {"fresh": "u", "reversed": "j", "bits-fresh": "k"}.get(series, prefix)
                name = series + "/" + (mode if prefix == "r" else "pg")
                records = [r for r in rows(name) if r["mode"] == mode]
                assert len(records) == 2 * (count + 1)
                for i in range(count + 1):
                    a, b = sorted((r for r in records if int(r["round"]) == i),
                                  key=lambda r: r["server"])
                    assert [a["server"], b["server"]] == [server+"0", server+ver]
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
                                totals[ver, suite, mode, key].append((float(a[key]), float(b[key])))
        assert not digests
    for case, pairs in totals.items():
        print(*case, describe(pairs), sum(a > b for a, b in pairs), "faster")
        if case[0] in ("13", "14") and len(pairs) >= 6:
            # Conservative two-sided sign interval for the population median.
            ratios = sorted(100*(y/x-1) for x, y in pairs)
            n = len(ratios)
            k = 0
            while sum(comb(n, i) for i in range(k+2)) / 2**n <= .025:
                k += 1
            print(f"  95% interval [{ratios[k]:+.2f}%, {ratios[-k-1]:+.2f}%]")


with ZipFile(Path(__file__).with_name("measurements.zip")) as archive:
    assert archive.testzip() is None
    for prefix in ("", "four/", "twelve/", "thirteen/"):
        assert b"All 52 tests passed" in archive.read(prefix + "core.log")
        assert b"12 metamorphic cases passed" in archive.read(prefix + "core.log")
        assert b"All 16 tests passed" in archive.read(prefix + "pack.log")
        for layout in ("postgres", "arrow"):
            assert archive.read(prefix + f"edges-{layout}.txt").strip() == b"468"
        check_controls(prefix + "controls/")
        if prefix != "four/":
            assert b"permission checks passed" in archive.read(prefix + "permissions.txt")
        if not prefix:
            continue
        if prefix != "four/":
            for mode in ("auto", "force", "off"):
                for cpu in "56":
                    controls(prefix + "modes/" + mode + cpu, 51)
        for cpu in "56":
            targeted(prefix + "repeat" + cpu, 101)
        targeted(prefix + "full-150000", 31)
        targeted(prefix + "full-1000000", 11)
    for stage in ("trial1/suffix", "suffix", "contains", "exact", "index"):
        for suffix in ("", "-arrow"):
            targeted(stage + suffix, 21)
    targeted("screen", 15)
    for cpu in "56":
        targeted("probe" + cpu, 301)
    for trial, n in (("isolated", 91), ("densechange", 61), ("outofline", 61),
                     ("dense", 61), ("pairs", 61), ("split", 61), ("dispatch", 61),
                     ("separate", 51), ("cursor", 61), ("shared", 61), ("handoff", 81),
                     ("single", 251), ("onedense", 101), ("onechange", 151)):
        cpus = "47" if trial in ("isolated", "outofline", "dense", "pairs",
                                 "single", "onedense", "onechange") else "56"
        for cpu in cpus:
            ratios = controls(trial + "/general" + cpu, n)
            if trial == "onedense":
                controls(trial + "/spatial" + cpu, 51)
            if trial not in ("single", "onedense", "onechange"):
                targeted(trial + "/prefix" + cpu, n)
            print(trial, cpu, ratios)
    for cpu in "47":
        print("Longer runs", cpu, controls("check/general" + cpu, 151))
        print("Spatial", cpu, controls("check/spatial" + cpu, 91))
        targeted("check/control" + cpu, 101)
        targeted("check/large" + cpu, 31)
        targeted("check/stats" + cpu, 251)
        targeted("check/quiet" + cpu, 151)
        print("Final fixed columns", cpu, controls("bits/general" + cpu, 91))
        targeted("bits/against" + cpu, 101)
        targeted("bits/parent" + cpu, 101)
        targeted("bits/full" + cpu, 41)
    targeted("bits/million", 17)
    releases()
