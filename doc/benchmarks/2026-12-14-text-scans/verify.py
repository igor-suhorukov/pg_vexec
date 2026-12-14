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
        if name not in ("screen", "initial"):
            assert "VecScan" in left and "VecScan" in right
        print(name, case, describe(pairs), "/".join(left), "->", "/".join(right))


def controls(name, n):
    summary = {r["query"]: r for r in rows(name)}
    raw = defaultdict(dict)
    for row in rows(name + "-raw"):
        samples = raw[row["query"]]
        i = int(row["round"])
        assert i not in samples
        samples[i] = (float(row["old_ms"]), float(row["new_ms"]))
    assert raw.keys() == summary.keys()
    for key, r in summary.items():
        assert r["old_plan"] == r["new_plan"]
        assert set(raw[key]) == set(range(n))
        assert sum(x > y for x, y in raw[key].values()) == int(r["wins"])
        assert median(x for x, _ in raw[key].values()) == float(r["old_ms"])
        assert median(y for _, y in raw[key].values()) == float(r["new_ms"])
        ratio = median(y/x for x, y in raw[key].values())
        assert float(r["paired_ratio"]) == round(ratio, 5)
        if name.startswith("complete/controls/sentinel") or name.startswith("complete/repeat/"):
            print(name, key, describe(list(raw[key].values())), r["wins"], "faster")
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
        for cpu, run in zip("47", runs):
            print(cpu, "median across queries", median(run.values()))
    for name, n in (("sentinel", 151), ("catalog", 81)):
        for cpu in "47":
            print(prefix, name, cpu, controls(prefix + name + cpu, n))


def releases(folder, after, series_list):
    totals = defaultdict(list)
    print("Upstream comparison against build", after)
    for series, server_label, pg_pairs, gis_pairs, off_pairs in series_list:
        digests = {(r["suite"], r["mode"], int(r["round"])): r
                   for r in rows(folder + series + "/manifest")}
        for suite, prefix, failures in [("postgres", "p", (0, 31, 86)),
                                         ("postgis", "r", (0, 3, 9))]:
            for mode, differences in zip(("off", "auto", "force"), failures):
                if suite == "postgres":
                    count = pg_pairs if series != "pg-repeat" or mode == "auto" else 0
                else:
                    count = off_pairs if mode == "off" else gis_pairs
                if count == 0:
                    continue
                server = server_label or prefix
                name = folder + series + "/" + (mode if prefix == "r" else "pg")
                records = [r for r in rows(name) if r["mode"] == mode]
                assert len(records) == 2 * (count + 1)
                for i in range(count + 1):
                    a, b = sorted((r for r in records if int(r["round"]) == i),
                                  key=lambda r: r["server"])
                    assert [a["server"], b["server"]] == [server+"0", server+after]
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
        if case[0] == "postgis" and len(pairs) > 11:
            print("  first two runs", describe(pairs[:11]))
            print("  isolated run  ", describe(pairs[11:]))
        if case[0] == "postgres" and len(pairs) > 8:
            print("  first run     ", describe(pairs[:8]))
            print("  isolated run  ", describe(pairs[8:]))
        if len(pairs) >= 6:
            # Conservative two-sided sign interval for the population median.
            ratios = sorted(100*(y/x-1) for x, y in pairs)
            n = len(ratios)
            k = 0
            while sum(comb(n, i) for i in range(k+2)) / 2**n <= .025:
                k += 1
            print(f"  95% interval [{ratios[k]:+.2f}%, {ratios[-k-1]:+.2f}%]")


with ZipFile(Path(__file__).with_name("measurements.zip")) as archive:
    assert archive.testzip() is None
    for folder in ("", "final/", "complete/"):
        assert b"All 52 tests passed" in archive.read(folder + "core.log")
        assert b"12 metamorphic cases passed" in archive.read(folder + "core.log")
        assert b"All 16 tests passed" in archive.read(folder + "pack.log")
        for fmt in ("postgres", "arrow"):
            assert archive.read(folder + f"edges-postgres-{fmt}.txt").strip() == b"UTF8|743|306"
            assert archive.read(folder + f"edges-latinchecks-{fmt}.txt").strip() == b"LATIN1|227|132"
        check_controls(folder + "controls/")
    assert b"30 projections matched in both layouts" in archive.read("complete/projections.log")
    assert b"All 1 tests passed" in archive.read("wide/heap.log")
    assert b"All 2 tests passed" in archive.read("focus5-repeat.log")
    for server in "uks":
        for cpu in "47":
            print("Quiet", server, cpu, controls("quiet/" + server + cpu, 201))
    for stage, sources in (("widths", "50"), ("direct", "50"), ("both", "50"),
                           ("wide", "80"), ("single", "90")):
        for source in sources:
            for cpu in "47":
                print(stage, source, cpu, controls(stage + "/" + source + cpu, 101))
    for cpu in "47":
        print("Wide repeats", cpu, controls("wide/again" + cpu, 201))
        print("One to eight columns", cpu, controls("wide/counts" + cpu, 101))
        for root in ("", "final/", "complete/"):
            print("Further controls", root, cpu, controls(root + "repeat/general" + cpu, 301))
    for stage in ("firstA/first", "first", "second", "pair", "pattern",
                  "groupingA/grouping", "groupingB/grouping", "grouping"):
        for suffix in ("", "-arrow"):
            targeted(stage + suffix, 21)
    targeted("screen", 21)
    targeted("initial", 5)
    for cpu in "47":
        targeted("full" + cpu, 31)
        targeted("force" + cpu, 41)
        targeted("filtered" + cpu, 101)
        targeted("arrow" + cpu, 151)
    targeted("million", 13)
    for root in ("final/", "complete/"):
        for cpu in "47":
            targeted(root + "full" + cpu, 31)
            targeted(root + "force" + cpu, 41)
        targeted(root + "million", 31)
    for cpu in "47":
        targeted("complete/large" + cpu, 51)
        for layout in ("postgres", "arrow"):
            targeted("complete/" + layout + cpu, 151)
            targeted("complete/select-" + layout + cpu, 301)
    releases("", "5", [("release", "", 8, 6, 1), ("fresh", "k", 0, 5, 0),
                       ("idle", "u", 0, 6, 0)])
    releases("final/", "8", [("release", "", 8, 6, 1), ("fresh", "j", 0, 5, 0)])
    releases("complete/", "10", [("release", "", 8, 6, 1), ("fresh", "w", 0, 5, 0),
                                 ("idle", "y", 0, 6, 0), ("pg-repeat", "", 6, 0, 0)])
