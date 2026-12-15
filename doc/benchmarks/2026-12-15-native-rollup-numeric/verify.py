#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0

import csv
from collections import defaultdict
import json
from pathlib import Path
from statistics import median
from zipfile import ZipFile

archive = Path(__file__).with_name("measurements.zip")


def csv_rows(data, path):
    return list(csv.DictReader(data.read(path).decode().splitlines()))


def pairs(rows, key, arm, value, baseline, candidate, first=1):
    samples = defaultdict(dict)
    for row in rows:
        if int(row["round"]) >= first:
            samples[row[key], int(row["round"])][row[arm]] = float(row[value])
    by_case = defaultdict(list)
    for (case, _), sample in sorted(samples.items()):
        assert set(sample) == {baseline, candidate}, (case, sample)
        by_case[case].append((sample[baseline], sample[candidate]))
    return by_case


def stats(comparisons):
    before, after = zip(*comparisons)
    return (median(before), median(after),
            100 * (median(b / a for a, b in comparisons) - 1),
            sum(b < a for a, b in comparisons), len(comparisons))


def print_cases(label, by_case):
    for case, comparisons in by_case.items():
        a, b, change, faster, total = stats(comparisons)
        print(f"{label:20} {case:8} {a:9.3f} {b:9.3f} {change:+7.2f}% {faster}/{total}")


def verify_tpc(data):
    for label in ("rollup-screen", "rollup-confirm", "rollup-mem128",
                  "rollup-mem16", "numeric-screen", "numeric-confirm",
                  "combined-all", "combined-outliers", "combined-parallel",
                  "rollup-parallel", "rollup-parallel2", "rollup-parallel-final",
                  "rollup-parallel2-final", "combined-final"):
        rows = csv_rows(data, f"tpc/{label}/time.csv")
        assert all(row["status"] == "ok" for row in rows), label
        by_case = pairs(rows, "case", "arm", "ms", "0", "1")
        if label not in ("combined-all", "combined-final"):
            print_cases(label, by_case)
            continue
        for suite, total in (("h", 22), ("ds", 99)):
            selected = [values for case, values in by_case.items() if case.split("-")[0] == suite]
            assert len(selected) == total
            rounds = [(sum(a for a, _ in arm), sum(b for _, b in arm))
                      for arm in zip(*selected)]
            print_cases(label, {suite: rounds})
        changed = [case for case in by_case
                   if data.read(f"tpc/{label}/{case}-0.plan") !=
                   data.read(f"tpc/{label}/{case}-1.plan")]
        print("TPC static plans changed", changed)


def verify_click(data, folder, full_series):
    fields = ("Node Type", "Custom Plan Provider", "Strategy", "Partial Mode",
              "Parallel Aware", "Workers Planned", "Join Type", "Relation Name",
              "Source", "Batch Format", "Group Key", "Partition Key", "Sort Key")

    def shape(plan):
        return {**{key: plan[key] for key in fields if key in plan},
                "Plans": [shape(child) for child in plan.get("Plans", [])]}

    for run in full_series:
        rows = csv_rows(data, f"{folder}/{run}.csv")
        by_case = pairs(rows, "case", "arm", "exec_ms", "0", "1", 0)
        assert len(by_case) == 43 and all(len(values) == 9 for values in by_case.values())
        for case in by_case:
            a, b = [shape(json.loads(data.read(f"{folder}/{run}-{case}-{arm}.json"))["Plan"])
                    for arm in (0, 1)]
            assert a == b, case
        totals = [sum(stats(values)[i] for values in by_case.values()) for i in (0, 1)]
        print(folder, run, "cases", len(by_case), "sum of medians", *[round(t, 3) for t in totals])
    for label in ("confirm", "same", "swapped"):
        rows = csv_rows(data, f"{folder}/{label}.csv")
        print_cases(f"{folder} {label}", pairs(rows, "case", "arm", "exec_ms", "0", "1", 0))
        q2 = [row for row in rows if row["case"] == "02" and 0 <= int(row["round"]) < 30]
        by_position = [[median(float(row["exec_ms"]) for row in q2
                               if row["arm"] == arm and row["pos"] == pos)
                        for pos in ("0", "1")] for arm in ("0", "1")]
        print(f"{folder} {label} Q2 first and second execution medians", by_position)


def verify_guards(data, folder, rounds):
    core = data.read(f"{folder}/core.log")
    assert b"All 52 tests passed" in core and b"12 metamorphic cases passed" in core
    assert b"All 16 tests passed" in data.read(f"{folder}/pack.log")
    manifests = csv_rows(data, f"{folder}/manifest.csv")
    for suite, names, total in (("postgres", ("p0", "p1"), 243),
                                ("postgis", ("r0", "r1"), 137)):
        for mode in ("off", "auto", "force"):
            manifest = [row for row in manifests if (row["suite"], row["mode"]) == (suite, mode)]
            assert len(manifest) == rounds and all(int(row["files"]) == total for row in manifest)
            csv_name = "postgres" if suite == "postgres" else f"postgis-{mode}"
            rows = [row for row in csv_rows(data, f"{folder}/{csv_name}.csv") if row["mode"] == mode]
            assert len(rows) == 2 * rounds
            print_cases(f"{folder} {suite} wall seconds", pairs(rows, "mode", "server", "wall_s", *names))
            if suite == "postgis":
                assert all(int(row["tests"]) == 139 for row in rows)
                print_cases(f"{folder} {suite} active ms", pairs(rows, "mode", "server", "active_ms", *names))
    if folder != "guards":
        return
    repeat = csv_rows(data, "guards/postgis-auto-repeat.csv")
    assert len(repeat) == 16 and all(int(row["tests"]) == 139 for row in repeat)
    assert len({row["output_sha256"] for row in repeat}) == 1
    for field in ("wall_s", "active_ms"):
        print_cases("PostGIS repeat " + field, pairs(repeat, "mode", "server", field, "r0", "r1"))


def verify_postgres_repeat(data):
    rows = csv_rows(data, "pg-repeat/repeat.csv")
    manifest = csv_rows(data, "pg-repeat/manifest.csv")
    assert len(rows) == 24 and len(manifest) == 12
    assert all(int(row["files"]) == 243 for row in manifest)
    print_cases("PostgreSQL final repeat", pairs(rows, "mode", "server", "wall_s", "p0", "p1"))


with ZipFile(archive) as data:
    verify_tpc(data)
    verify_click(data, "click", ("paired",))
    verify_click(data, "click-final", ("paired", "swapped-all"))
    verify_guards(data, "guards", 5)
    verify_guards(data, "guards-final", 4)
    verify_postgres_repeat(data)
