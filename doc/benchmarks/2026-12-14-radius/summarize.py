#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Validate the paired records and print the measurements used in README.md."""
from collections import defaultdict
import csv
import json
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def rows(name):
    return csv.DictReader(data.read(name + ".csv").decode().splitlines())


def describe(pairs):
    a, b = zip(*pairs)
    delta = 100 * (median(y/x for x, y in pairs) - 1)
    wins = sum(y < x for x, y in pairs)
    return f"{median(a):9.4f} -> {median(b):9.4f} {delta:+7.2f}%  {wins}/{len(a)}"


def sql_run(name):
    plans = json.loads(data.read(name + ".json"))
    cases = defaultdict(lambda: defaultdict(dict))
    for row in rows(name):
        key = tuple(row[k] for k in ("index", "anchors", "radius", "matches"))
        sample = cases[key][int(row["round"])]
        assert row["arm"] not in sample
        sample[row["arm"]] = float(row["execution_ms"])
    for (index, anchors, radius, matches), samples in cases.items():
        assert set(samples) == set(range(-3, 12))
        arms = samples[0].keys()
        assert all(v.keys() == arms for v in samples.values())
        for arm in sorted(arms - {"distance"}):
            base = "distance" if arm == "within" else "within"
            key = f"{index == '1'}-{anchors}-{radius}-{arm}"
            join = plans[key]["Plan"]["Plans"][0]
            assert int(join["Actual Rows"]) == int(matches)
            path = join.get("Custom Plan Provider", join["Node Type"])
            pairs = [(samples[i][base], samples[i][arm]) for i in range(12)]
            print(name, index, anchors, radius, matches, base, arm, describe(pairs),
                  path, join.get("Box Candidates", ""))


def trial(name, count):
    groups = defaultdict(dict)
    for row in rows(name):
        group, i = groups[row["case"]], int(row["round"])
        assert i not in group
        group[i] = float(row["old_ms"]), float(row["new_ms"])
    for key, records in groups.items():
        assert set(records) == set(range(-3, count))
        print(name, key, describe([records[i] for i in range(count)]))


def suites():
    manifest = {(r["suite"], r["mode"], r["round"]): int(r["files"])
                for r in rows("release/manifest")}
    for suite in ["postgres", "postgis"]:
        for mode in ["auto", "force", "off"]:
            records = defaultdict(dict)
            for row in rows("release/" + ("pg" if suite == "postgres" else mode)):
                if row["mode"] == mode:
                    records[int(row["round"])][int(row["server"][1:])] = row
            count = 2 if (suite, mode) == ("postgis", "off") else 6
            assert set(records) == set(range(count+1))
            for i, pair in records.items():
                assert manifest.pop((suite, mode, str(i))) == (243 if suite == "postgres" else 137)
                for k in ("tests", "failed", "failures", "skipped", "output_sha256"):
                    assert pair[0].get(k) == pair[1].get(k)
            print(suite, mode, "upstream diffs", records[0][0]["failed"],
                  describe([tuple(float(records[i][j]["wall_s"]) for j in (0, 1))
                            for i in range(1, count+1)]))
    assert not manifest


def checks():
    for directory, workload, count in [("sweeps", "general", 382), ("sweeps", "spatial", 9),
                                       ("followup", "general", 16)]:
        ratios = []
        for cpu in (5, 6):
            cases = list(rows(f"{directory}/{workload}{cpu}"))
            assert len(cases) == count and all(r["old_plan"] == r["new_plan"] for r in cases)
            ratios.append({r["query"]: float(r["paired_ratio"]) for r in cases})
        a, b = ratios
        print(directory, workload, median(a.values()), median(b.values()),
              "both >1.015", [k for k in a if min(a[k], b[k]) > 1.015])
    for cpu in (4, 7):
        for servers in ("f0-f1", "f0-s0", "f1-s1"):
            print(cpu, servers, {r["query"]: r["paired_ratio"]
                                 for r in rows(f"standalone/{servers}-{cpu}")})


if __name__ == "__main__":
    with ZipFile(Path(__file__).with_name("measurements.zip")) as data:
        for run in ("sql4", "sql7", "limits4", "limits7", "threshold4", "threshold7", "holdout", "grid"):
            sql_run(run)
        for run in ("trial4", "trial7", "arrow"):
            trial(run, 21)
        for cpu in (5, 6):
            trial(f"followup/fresh{cpu}", 101)
        for cpu in (4, 7):
            trial(f"standalone/final{cpu}", 41)
        checks()
        suites()
