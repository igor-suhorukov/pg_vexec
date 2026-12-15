#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Verify recorded answer hashes, checks, and timing summaries."""

from collections import defaultdict
import csv
import io
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def records(archive, name):
    with archive.open(name) as entry:
        return list(csv.DictReader(io.TextIOWrapper(entry, newline="")))


def direction_rows(archive, template):
    for direction in ("fwd", "rev"):
        for row in records(archive, template.format(direction=direction)):
            yield direction, row


def ssb(archive, comparison, measured_pairs, expected):
    times = defaultdict(lambda: [[], []])
    pairs = defaultdict(dict)
    for direction, row in direction_rows(archive, f"ssb/{comparison}-{{direction}}.csv"):
        query = row["query"]
        assert row["sha256"] == expected[query]
        round_no = int(row["round"])
        if round_no == 0:
            continue
        arm = int(row["arm"] == "candidate:auto") ^ int(direction == "rev")
        elapsed = float(row["execution_ms"])
        times[query][arm].append(elapsed)
        pairs[query, direction, round_no][arm] = elapsed
    assert times.keys() == expected.keys()
    assert len(pairs) == 2 * measured_pairs * len(expected)
    assert all(len(arms) == 2 for arms in pairs.values())
    print_ssb_summary(comparison, times)


def ssb_modes(archive, workers, expected):
    samples = defaultdict(dict)
    rows = records(archive, f"ssb/off-auto/times-{workers}.csv")
    for row in rows:
        query = row["query"]
        assert row["sha256"] == expected[query]
        assert row["arm"] in ("pg", "pg:auto")
        samples[query, row["arm"]][int(row["round"])] = float(row["execution_ms"])
    assert len(rows) == len(samples) * 8 == 16 * len(expected)
    assert all(set(rounds) == set(range(8)) for rounds in samples.values())
    times = {
        query: [[samples[query, arm][i] for i in range(1, 8)] for arm in ("pg", "pg:auto")]
        for query in expected
    }
    print_ssb_summary(f"SSB off versus auto, max parallel workers per gather {workers}", times)


def print_ssb_summary(comparison, times):
    total = [0, 0]
    print(comparison)
    for query, schedules in sorted(times.items()):
        before, after = map(median, schedules)
        total[0] += before
        total[1] += after
        print(f"  Q{query.replace('_', '.')}  {before:8.3f}  {after:8.3f}  {(after / before - 1):+8.2%}")
    print(f"  sum {total[0]:.3f} -> {total[1]:.3f} ms ({total[1] / total[0] - 1:+.2%})")


def click(archive, build, mode):
    pairs = defaultdict(dict)
    for direction, row in direction_rows(archive, f"click/{build}-{mode}-{{direction}}.csv"):
        key = row["query"], direction, int(row["round"])
        pairs[key][int(row["arm"])] = row
    times = defaultdict(lambda: [[], []])
    plan_diffs, answer_diffs = set(), set()
    for (query, _, round_no), arms in pairs.items():
        before, after = arms[0], arms[1]
        if before["plan"] != after["plan"]:
            plan_diffs.add(query)
        if before["answer_sha256"] != after["answer_sha256"]:
            answer_diffs.add(query)
        if round_no >= 0:
            times[query][0].append(float(before["execution_ms"]))
            times[query][1].append(float(after["execution_ms"]))
    assert len(times) == 43
    assert all(len(samples) == 14 for arms in times.values() for samples in arms)
    totals = [sum(median(arms[i]) for arms in times.values()) for i in range(2)]
    assert not plan_diffs, (build, mode, plan_diffs)
    print(f"ClickBench {build} {mode} {totals[0]:.3f} -> {totals[1]:.3f} ms "
          f"({totals[1] / totals[0] - 1:+.2%})")
    if answer_diffs:
        print(f"  original SQL returned different tied or unordered rows in {sorted(answer_diffs)}")


def click_answers(archive, name):
    checks = records(archive, f"click/{name}.csv")
    keys = {(row["mode"], row["query"]) for row in checks}
    assert len(keys) == len(checks) == 86
    assert all(row["baseline_sha256"] == row["candidate_sha256"] for row in checks)
    print(f"ClickBench {name} verified all 43 deterministic answers in auto and force")


def release(archive, build):
    root = f"release/{build}"
    manifest = records(archive, f"{root}/manifest.csv")
    for mode in ("off", "auto", "force"):
        for suite, files, arms, logs, metrics in [
            ("postgres", 243, ("p0", "p1"), "postgres.csv", ("wall_s",)),
            ("postgis", 137, ("r0", "r1"), f"postgis-{mode}.csv", ("wall_s", "active_ms")),
        ]:
            checked = [row for row in manifest if row["suite"] == suite and row["mode"] == mode]
            assert {int(row["round"]) for row in checked} == set(range(4))
            assert all(int(row["files"]) == files and len(row["matching_sha256"]) == 64 for row in checked)
            pairs = defaultdict(dict)
            for row in records(archive, f"{root}/{logs}"):
                if row["mode"] == mode:
                    pairs[int(row["round"])][row["server"]] = row
            assert set(pairs) == set(range(4))
            for pair in pairs.values():
                before, after = (pair[arm] for arm in arms)
                assert before["failed"] == after["failed"]
                if suite == "postgis":
                    assert before["tests"] == after["tests"] == "139"
                    assert before["failed"] == {"off": "0", "auto": "3", "force": "9"}[mode]
                    assert before["output_sha256"] == after["output_sha256"]
                else:
                    assert before["tests"] == after["tests"] == "243"
                    assert before["failures"] == after["failures"]
            changes = {
                metric: median(
                    float(pairs[i][arms[1]][metric]) / float(pairs[i][arms[0]][metric]) - 1
                    for i in range(1, 4)
                )
                for metric in metrics
            }
            print(f"{build} {suite} {mode} " +
                  ", ".join(f"{metric} {value:+.2%}" for metric, value in changes.items()))


def postgres_repeat(archive):
    root = "release/local-final"
    manifest = records(archive, f"{root}/postgres-clean-manifest.csv")
    samples = records(archive, f"{root}/postgres-clean.csv")
    for mode in ("auto", "force"):
        checks = [row for row in manifest if row["mode"] == mode]
        assert len(checks) == 5 and all(row["files"] == "243" for row in checks)
        times = defaultdict(dict)
        for row in samples:
            if row["mode"] == mode:
                times[int(row["round"])][row["server"]] = float(row["wall_s"])
        assert set(times) == set(range(5))
        change = median(times[r]["p1"] / times[r]["p0"] - 1 for r in range(1, 5))
        print(f"PostgreSQL repeat {mode} {change:+.2%}")


def click_q10(archive):
    for name, count in (("q10-same-binary", 21), ("q10-workers-fwd", 17), ("q10-workers-rev", 17)):
        rows = [r for r in records(archive, f"click/{name}.csv") if int(r["round"]) >= 0]
        times = [[float(r["execution_ms"]) for r in rows if int(r["arm"]) == i] for i in range(2)]
        assert all(len(values) == count for values in times)
        if name != "q10-same-binary":
            assert all(r["workers"] == "[16, 16]" for r in rows)
        print(f"ClickBench Q10 {name} {median(times[0]):.3f} -> {median(times[1]):.3f} ms")


def main():
    path = Path(__file__).with_name("measurements.zip")
    with ZipFile(path) as archive:
        baseline = records(archive, "ssb/baseline.csv")
        answers = {row["query"]: row["sha256"] for row in baseline if row["arm"] == "pg"}
        assert len(answers) == 13
        for workers in (0, 2):
            ssb_modes(archive, workers, answers)
        for name, pairs in (
            ("final-multi", 5),
            ("final-cost", 5),
            ("final-all", 7),
            ("final-offset", 5),
            ("final-local-workers", 5),
            ("shipped-serial", 7),
            ("shipped-local-workers", 5),
            ("local-final-iso", 5),
            ("local-final-all", 5),
            ("local-final-serial", 2),
        ):
            ssb(archive, name, pairs, answers)
        for build in ("multi-final", "combo-final", "final", "local-final"):
            release(archive, build)
            for mode in ("auto", "force"):
                click(archive, build, mode)
        click_answers(archive, "answers")
        click_answers(archive, "local-answers")
        postgres_repeat(archive)
        click_q10(archive)


if __name__ == "__main__":
    main()
