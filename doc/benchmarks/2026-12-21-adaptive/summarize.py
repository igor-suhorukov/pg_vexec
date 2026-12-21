# SPDX-License-Identifier: Apache-2.0
"""Verify paired coverage, then summarize the recorded regression timings."""
import csv
from collections import defaultdict
from pathlib import Path
from statistics import median

ROOT = Path(__file__).parent


def read(name):
    with (ROOT / name).open() as f:
        return list(csv.DictReader(f))


def summarize_suites():
    groups = defaultdict(list)
    for row in read("suites.csv"):
        assert row["before_failed"] == row["after_failed"]
        expected = 137 if row["suite"] == "postgis" else 243
        assert int(row["identical"]) + int(row["plan_only"]) == expected
        assert len(row["matched_sha256"]) == 64
        if int(row["round"]) > 0:
            groups[row["suite"], row["mode"]].append(row)
    for key, group in sorted(groups.items()):
        assert len(group) == 3
        for unit in ("s", "active_ms"):
            if group[0]["before_" + unit]:
                ratios = [float(r["after_" + unit]) / float(r["before_" + unit]) for r in group]
                print(*key, unit, f"{100*(median(ratios)-1):+.3f}%")


def summarize_clickbench():
    groups = defaultdict(lambda: defaultdict(list))
    checks = {(r["run"], r["mode"], r["query"]) for r in read("click-answers.csv")
              if len(r["matched_sha256"]) == 64}
    for row in read("clickbench.csv"):
        key = row["run"], row["mode"]
        assert (*key, row["query"]) in checks
        assert row["plan_equal"] == "True"
        if int(row["round"]) >= 0:
            groups[key][row["query"]].append((float(row["before_ms"]), float(row["after_ms"])))
    for key, queries in sorted(groups.items()):
        for q, pairs in queries.items():
            assert len(pairs) == {"final-click": 5, "more": 21, "long": 51}[key[0]]
            if key[0] != "final-click":
                ratios = [b/a for a,b in pairs]
                print(*key, q, f"{100*(median(ratios)-1):+.2f}%",
                      sum(r < 1 for r in ratios), "wins")
        if key[0] == "final-click":
            assert len(queries) == 43
            before, after = (sum(median(pair[arm] for pair in v) for v in queries.values())
                             for arm in (0, 1))
            print(*key, f"{before:.3f}", f"{after:.3f}", f"{100*(after/before-1):+.3f}%")


if __name__ == "__main__":
    results = read("job-answers.csv")
    assert len({r["query"] for r in results if len(r["matched_off_sha256"]) == 64}) == 113
    print("JOB plans changed", sum(r["plan_changed"] == "True" for r in results))
    summarize_suites()
    summarize_clickbench()
