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
    runs = ("project-isolated", "compact-isolated", "encode-isolated",
            "q12-nospill", "q12-materialized", "combined-all", "combined-parallel",
            "project-followup", "parallel-confirm")
    runs += tuple(name.split("/")[1] for name in data.namelist()
                  if name.startswith("tpc/combined-outliers") and name.endswith("/time.csv"))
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
    assert data.read("tpc/numeric-edges.log").count(b"43 Numeric result groups matched") == 2
    assert data.read("tpc/numeric-direct.log").count(b"66963 Numeric binary representations matched") == 2
    q12 = "tpc/compact-isolated/h-q12-"
    assert b"Spilled Partitions: 32" in data.read(q12 + "0.plan")
    assert b"Spilled Partitions" not in data.read(q12 + "1.plan")
    q67 = "tpc/project-isolated/ds-67-"
    assert b"Sort Method: external merge" in data.read(q67 + "0.plan")
    assert b"Vec HashAggregate" in data.read(q67 + "1.plan")


def click(data):
    fields = ("Node Type", "Custom Plan Provider", "Strategy", "Partial Mode",
              "Parallel Aware", "Workers Planned", "Join Type", "Relation Name",
              "Source", "Batch Format", "Group Key", "Partition Key", "Sort Key")

    def signature(plan):
        return {**{k: plan[k] for k in fields if k in plan},
                "Plans": [signature(child) for child in plan.get("Plans", [])]}

    for run in ("paired", "swapped-all", "control-all"):
        cases = pairs(read_rows(data, f"click/{run}.csv"), "case", "arm", "exec_ms", 0)
        assert len(cases) == 43 and all(len(samples) == 9 for samples in cases.values())
        for case in cases:
            before, after = [signature(json.loads(data.read(f"click/{run}-{case}-{arm}.json"))["Plan"])
                             for arm in (0, 1)]
            assert before == after, (run, case)
        columns = zip(*(tuple(median(values) for values in zip(*samples)) for samples in cases.values()))
        print("ClickBench", run, "sum of medians", *(round(sum(column), 3) for column in columns))
    runs = ("confirm", "same", "swapped", "confirm-heavy", "focus-base",
            "focus-project", "focus-encode", "focus-compact", "focus-combined")
    for run in runs:
        cases = pairs(read_rows(data, f"click/{run}.csv"), "case", "arm", "exec_ms", 0)
        for case, samples in cases.items():
            summarize("ClickBench " + run, case, samples)
    crossover = []
    for block in range(1, 7):
        name = f"crossover-{block}"
        cases = pairs(read_rows(data, f"click/{name}.csv"), "case", "arm", "exec_ms", 0)
        samples = cases["10"]
        assert len(samples) == 11
        summarize("ClickBench " + name, "10", samples)
        crossover.extend(samples)
    summarize("ClickBench crossover", "10", crossover)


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
            if suite == "postgis":
                assert all(int(row["tests"]) == 139 for row in rows)
                assert len({row["output_sha256"] for row in rows}) == 1
            for field in ("wall_s", "active_ms") if suite == "postgis" else ("wall_s",):
                samples = pairs(rows, "mode", "server", field, baseline=before, candidate=after)
                summarize(f"{suite} {field}", mode, samples[mode])
    source_diff = data.read("core-repeat/source-1.diff").splitlines()
    changes = [line for line in source_diff
               if line.startswith((b"+ ", b"- "))]
    assert changes == [b"-   Memory Usage: 110 kB", b"+   Memory Usage: 62 kB"]
    assert b"All 52 tests passed" in data.read("core-final/core.log")
    assert b"12 metamorphic cases passed" in data.read("core-final/metamorphic.log")
    assert b"All 16 tests passed" in data.read("core-final/pack.log")

    repeats = (
        ("gis-repeat/postgis-auto-repeat.csv", "auto repeat", "r0", "r1", 5),
        ("gis-force-repeat/postgis-force-repeat.csv", "force repeat", "r0", "r1", 5),
        ("gis-force-control/postgis-force-control.csv", "force control", "r1", "r0", 4),
        ("gis-force-control/postgis-force-swapped.csv", "force swapped", "r1", "r0", 5),
    )
    for name, label, before, after, count in repeats:
        rows = read_rows(data, name)
        assert len(rows) == (count + 1) * 2 and all(int(row["tests"]) == 139 for row in rows)
        assert len({row["output_sha256"] for row in rows}) == 1
        for field in ("wall_s", "active_ms"):
            samples = pairs(rows, "mode", "server", field, baseline=before, candidate=after)
            summarize(f"PostGIS {field}", label, samples[label.split()[0]])



with ZipFile(Path(__file__).with_name("measurements.zip")) as archive:
    tpc(archive)
    click(archive)
    release(archive)
