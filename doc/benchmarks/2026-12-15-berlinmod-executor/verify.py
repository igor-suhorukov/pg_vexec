#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the captured BerlinMOD plans and summarize paired timings."""
from collections import defaultdict
import csv
import json
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def rows(archive, file):
    return csv.DictReader(archive.read(file).decode().splitlines())


def pairs(archive, file):
    data = defaultdict(lambda: (dict(), dict()))
    for row in rows(archive, file):
        trial = int(row["round"])
        if trial < 0:
            continue
        arm = data[row["case"]][int(row["arm"])]
        assert trial not in arm
        arm[trial] = float(row["exec_ms"])
    for before, after in data.values():
        assert before.keys() == after.keys()
    return data


def nodes(plan):
    yield plan
    for child in plan.get("Plans", []):
        yield from nodes(child)


def plan_nodes(archive, file):
    data = json.loads(archive.read(file))
    return list(nodes(data["Plan"]))


def print_pair(name, arms):
    before, after = arms
    ratio = median(after[i] / val for i, val in before.items())
    print(f"{name:<23} {median(before.values()):8.3f} -> {median(after.values()):7.3f} ms ({ratio - 1:+.2%})")


def verify(archive):
    cache = "trajectory-final/"
    temporal = "rq3-accepted/"
    sizes = {"rq17-unindexed": 23562, "rq17-indexed": 3814, "q15": 23562}
    cache_pairs = pairs(archive, cache + "times.csv")
    for query, hits in sizes.items():
        case = query + "-auto"
        candidate = plan_nodes(archive, cache + case + "-1.json")
        actual = [n for n in candidate if n.get("Custom Plan Provider") == "TrajectoryCache"]
        assert len(actual) == 1
        assert actual[0]["Trajectory Cache Hits"] == hits
        assert actual[0]["Trajectory Cache Misses"] == 154
        assert len(cache_pairs[case][0]) == 9
        print_pair(case, cache_pairs[case])

    time_pairs = pairs(archive, temporal + "times.csv")
    for mode in ("auto", "force"):
        case = "rq3-" + mode
        scans = plan_nodes(archive, temporal + case + "-1.json")
        assert any(n.get("Index Name") == "berlin_trip_gist" and
                   "span(i.instant)" in n.get("Index Cond", "") and
                   "valueattimestamp" in n.get("Filter", "") for n in scans)
        assert len(time_pairs[case][0]) == 9
        print_pair(case, time_pairs[case])

    manifest = list(rows(archive, "regression-final/manifest.csv"))
    for suite, count in (("postgres", 243), ("postgis", 137)):
        for mode in ("off", "auto", "force"):
            matches = [r for r in manifest if r["suite"] == suite and r["mode"] == mode]
            assert {int(r["round"]) for r in matches} == set(range(4))
            assert all(int(r["files"]) == count for r in matches)
    print("PostgreSQL and PostGIS matched the baseline in all three modes")

    click = pairs(archive, "click/all.csv")
    shapes = json.loads(archive.read("click/shapes.json"))
    assert len(click) == len(shapes) == 43
    assert all(arms[0] == arms[1] for arms in shapes.values())
    medians = [sum(median(values[i].values()) for values in click.values()) for i in range(2)]
    print(f"ClickBench 10M medians total {medians[0]:.3f} -> {medians[1]:.3f} ms")


if __name__ == "__main__":
    with ZipFile(Path(__file__).with_name("measurements.zip")) as archive:
        verify(archive)
