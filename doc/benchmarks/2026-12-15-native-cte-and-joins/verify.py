#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
import csv
from collections import defaultdict
import json
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def read_rows(data, name):
    return list(csv.DictReader(data.read(name).decode().splitlines()))


def pairs(rows, key, arm, value, first=1, baseline="0", candidate="1"):
    rounds = defaultdict(dict)
    for row in rows:
        number = int(row["round"])
        if number >= first:
            rounds[row[key], number][row[arm]] = float(row[value])
    cases = defaultdict(list)
    for (key, _), times in sorted(rounds.items()):
        assert set(times) == {baseline, candidate}, (key, times)
        cases[key].append((times[baseline], times[candidate]))
    return cases


def summarize(label, case, samples):
    a, b = zip(*samples)
    change = 100 * (median(after / before for before, after in samples) - 1)
    faster = sum(after < before for before, after in samples)
    print(f"{label:<23} {case:<8} {median(a):10.3f} {median(b):10.3f} {change:+7.2f}% {faster}/{len(samples)}")


def tpc(data):
    runs = ("date-filter-screen", "force-screen", "nested-screen", "cte-isolated",
            "join-isolated", "join2-isolated", "rescan-isolated", "join3-combined",
            "agg-isolated", "combined-all", "combined-parallel", "combined-outliers", "combined-outliers-swap")
    for run in runs:
        rows = read_rows(data, f"tpc/{run}/time.csv")
        assert all(row["status"] == "ok" for row in rows), run
        cases = pairs(rows, "case", "arm", "ms")
        if run != "combined-all":
            for case, samples in cases.items():
                summarize(run, case, samples)
            continue
        for suite, total in (("h", 22), ("ds", 99)):
            selected = [samples for case, samples in cases.items() if case.startswith(suite + "-")]
            assert len(selected) == total and all(len(samples) == 2 for samples in selected)
            totals = [tuple(sum(times) for times in zip(*group)) for group in zip(*selected)]
            summarize(run, suite, totals)
        print("TPC changed static plans", [case for case in cases
            if data.read(f"tpc/{run}/{case}-0.plan") != data.read(f"tpc/{run}/{case}-1.plan")])
    assert data.read("tpc/edges.log").count(b" matched ") == 7


def click(data):
    fields = ("Node Type", "Custom Plan Provider", "Strategy", "Partial Mode",
              "Parallel Aware", "Workers Planned", "Join Type", "Relation Name",
              "Source", "Batch Format", "Group Key", "Partition Key", "Sort Key")

    def signature(plan):
        return {**{k: plan[k] for k in fields if k in plan},
                "Plans": [signature(child) for child in plan.get("Plans", [])]}

    for run in ("paired", "swapped-all"):
        cases = pairs(read_rows(data, f"click/{run}.csv"), "case", "arm", "exec_ms", 0)
        assert len(cases) == 43 and all(len(samples) == 9 for samples in cases.values())
        for case in cases:
            before, after = [signature(json.loads(data.read(f"click/{run}-{case}-{arm}.json"))["Plan"])
                             for arm in (0, 1)]
            assert before == after, (run, case)
        columns = zip(*(tuple(median(values) for values in zip(*samples)) for samples in cases.values()))
        print("ClickBench", run, "sum of medians", *(round(sum(column), 3) for column in columns))
    for run in ("confirm", "same", "swapped"):
        cases = pairs(read_rows(data, f"click/{run}.csv"), "case", "arm", "exec_ms", 0)
        for case, samples in cases.items():
            summarize("ClickBench " + run, case, samples)


def release(data):
    manifest = read_rows(data, "guards/manifest.csv")
    for suite, cardinality, before, after in (("postgres", 243, "p0", "p1"),
                                              ("postgis", 137, "r0", "r1")):
        for mode in ("off", "auto", "force"):
            entries = [row for row in manifest if (row["suite"], row["mode"]) == (suite, mode)]
            assert len(entries) == 4 and all(int(row["files"]) == cardinality for row in entries)
            file = "postgres" if suite == "postgres" else f"postgis-{mode}"
            rows = [row for row in read_rows(data, f"guards/{file}.csv") if row["mode"] == mode]
            assert len(rows) == 8
            for field in ("wall_s", "active_ms") if suite == "postgis" else ("wall_s",):
                samples = pairs(rows, "mode", "server", field, baseline=before, candidate=after)
                summarize(f"{suite} {field}", mode, samples[mode])
    core = data.read("guards/core.log")
    assert b"All 52 tests passed" in core and b"12 metamorphic cases passed" in core
    assert b"All 16 tests passed" in data.read("guards/pack.log")

    repeated = read_rows(data, "pg-repeat/repeat.csv")
    manifest = read_rows(data, "pg-repeat/manifest.csv")
    assert len(repeated) == 16 and len(manifest) == 8
    assert all(int(row["files"]) == 243 for row in manifest)
    stats = pairs(repeated, "mode", "server", "wall_s", baseline="p0", candidate="p1")
    summarize("PostgreSQL repeat", "force", stats["force"])

    repeated = read_rows(data, "gis-repeat/postgis-force-repeat.csv")
    assert len(repeated) == 12 and all(int(row["tests"]) == 139 for row in repeated)
    assert len({row["output_sha256"] for row in repeated}) == 1
    for field in ("wall_s", "active_ms"):
        stats = pairs(repeated, "mode", "server", field, baseline="r0", candidate="r1")
        summarize(f"PostGIS repeat {field}", "force", stats["force"])


with ZipFile(Path(__file__).with_name("measurements.zip")) as archive:
    tpc(archive)
    click(archive)
    release(archive)
