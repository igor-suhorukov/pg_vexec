#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Verify the extracted fleet measurements and print paired timing summaries."""
import csv
from collections import defaultdict
import json
from pathlib import Path
from statistics import median, geometric_mean
import sys

data = Path(sys.argv[1])
if not __debug__:
    raise RuntimeError("Digest checks require assertions")


def rows(path):
    with path.open() as stream:
        return list(csv.DictReader(stream))


def report(title, a, b):
    print(f"{title:50} {a:9.3f} {b:9.3f} {a / b:6.3f}x {(b/a-1)*100:+6.2f}%")


def fleet():
    expected = {int(r["window"]): (int(r["rows"]), r["sha256"])
                for r in rows(data / "fixture/expected.csv")}
    total = 0
    for file, before, after, windows, workers in [
        ("ints", "base", "ints", 6, 7),
        ("time", "ints", "time", 6, 7),
        ("small", "time", "small", 6, 7),
        ("full", "base", "final", 6, 7),
        ("serial", "final", "serial", 2, 0),
        ("wall7", "base", "local", 6, 7),
        ("wall0", "base", "local", 6, 0),
    ]:
        samples = {}
        for line in (data / (file + ".jsonl")).read_text().splitlines():
            sample = json.loads(line)
            assert sample["query"] == "high-cpu-all"
            assert (sample["rows"], sample["sha256"]) == expected[sample["window"]]
            plan = sample["plan"]
            assert plan["Node Type"] == ("Gather" if workers else "Bitmap Heap Scan")
            assert plan.get("Workers Launched", 0) == workers
            key = sample["window"], sample["repeat"], sample["build"]
            assert key not in samples
            samples[key] = sample
        assert len(samples) == 6 * windows
        total += len(samples)
        for stage, reps in (("first", [0]), ("warm", [1, 2])):
            pairs = [(samples[i, j, before], samples[i, j, after])
                     for i in range(1, windows + 1) for j in reps]
            for metric in ("server_ms", "client_ms", "wall_ms"):
                if metric == "wall_ms" and not file.startswith("wall"):
                    continue
                wins = sum(a[metric] > b[metric] for a, b in pairs)
                report(f"{file} {stage} {metric} ({wins}/{len(pairs)} faster)",
                       median(a[metric] for a, b in pairs), median(b[metric] for a, b in pairs))
    print(f"Verified {total} complete outputs against the reference hashes")


def upstream(folder):
    pg = rows(folder / "pg.csv")
    pg_manifest = rows(folder / "pg-manifest.csv")
    assert len(pg) == 24 and len(pg_manifest) == 12
    assert all(r["files"] == "243" and len(r["matching_sha256"]) == 64 for r in pg_manifest)
    gis_manifest = rows(folder / "postgis-manifest.csv")
    assert len(gis_manifest) == 24 and all(r["outputs"] == "137" for r in gis_manifest)
    assert len({r["normalized_sha256"] for r in gis_manifest}) == 1
    for mode in ("off", "auto", "force"):
        for suite in ("pg", "gis"):
            if suite == "pg":
                records = [r for r in pg if r["mode"] == mode]
                arms = ["base", "candidate"]
                assert len({(r["tests"], r["failed"], r["failures"]) for r in records}) == 1
            else:
                records = rows(folder / f"gis-{mode}.csv")
                arms = ["gis0", "gis1"]
                assert all(r["tests"] == "139" and r["skipped"] == "0" for r in records)
                assert len({(r["output_sha256"], r["failed"]) for r in records}) == 1
                assert all(len(r["plan_name_diffs"].split()) == int(records[0]["failed"])
                           for r in gis_manifest if r["mode"] == mode)
            assert len(records) == 8
            for field in (["wall_s"] if suite == "pg" else ["wall_s", "active_ms"]):
                report(f"{folder.name} {suite} {mode} {field} ({records[0]['failed']} differences)",
                       *(median(float(r[field]) for r in records
                                if r["server"] == arm and int(r["round"]) > 0) for arm in arms))


def clickbench(folder):
    assert (folder / "click-rows.log").read_text().strip() == "10000000"
    checks = rows(folder / "click-answers.csv")
    assert len(checks) == 86 and all(r["baseline_sha256"] == r["candidate_sha256"] for r in checks)
    for mode in ("auto", "force"):
        times = defaultdict(list)
        plans = defaultdict(set)
        for direction in ("fwd", "rev"):
            for r in rows(folder / f"click-{mode}-{direction}.csv"):
                plans[r["query"]].add(r["plan"])
                if int(r["round"]) >= 0:
                    times[r["query"], r["arm"]].append(float(r["execution_ms"]))
        assert len(plans) == 43 and all(len(v) == 1 for v in plans.values())
        assert len(times) == 86 and all(len(v) == 12 for v in times.values())
        pairs = {q: [median(times[q, arm]) for arm in ("0", "1")] for q in sorted(plans)}
        for stat in (sum, geometric_mean):
            report(f"ClickBench {mode} {stat.__name__} ms", *map(stat, zip(*pairs.values())))
        print("Largest increases (ms, query)",
              sorted(((round(b-a, 2), q) for q, (a, b) in pairs.items()), reverse=True)[:5])


def followup(folder, repeat=False):
    for mode in (("auto",) if repeat else ("auto", "force")):
        times = defaultdict(list)
        plans = defaultdict(set)
        for direction in ("fwd", "rev"):
            for r in rows(folder / f"click-{mode}-{direction}.csv"):
                if int(r["round"]) >= 0:
                    times[r["query"], r["arm"]].append(float(r["execution_ms"]))
                    plans[r["query"]].add(r["plan"])
        size, pairs = (2, 64) if repeat else (5, 24)
        assert len(times) == 2 * size and all(len(v) == pairs for v in times.values())
        assert len(plans) == size and all(len(v) == 1 for v in plans.values())
        for query in sorted(plans):
            report(f"Follow-up {pairs} pairs {mode} Q{query} ms",
                   *(median(times[query, arm]) for arm in ("0", "1")))


def isolated_off(folder):
    records = rows(folder / "gis-off.csv")
    assert len(records) == 10
    assert all(r["tests"] == "139" and r["failed"] == "0" and r["skipped"] == "0"
               for r in records)
    assert len({r["output_sha256"] for r in records}) == 1
    assert records[0]["output_sha256"] == rows(folder.parent / "base-local/gis-off.csv")[0]["output_sha256"]
    for field in ("wall_s", "active_ms"):
        report(f"Isolated PostGIS off {field}",
               *(median(float(r[field]) for r in records if r["server"] == arm
                        and int(r["round"]) > 0) for arm in ("gis0", "gis1")))


if __name__ == "__main__":
    fleet()
    for stem in ("ext", "extlocal"):
        log = (data / (stem + ".log")).read_text()
        for check in ("All 55 tests passed", "12 metamorphic cases passed",
                      "Client result checks passed", "All 16 tests passed"):
            assert check in log
    assert (data / "localclient.log").read_text().count(" passed") == 8
    upstream(data / "study/guard/base-final")
    upstream(data / "study/guard/base-local")
    clickbench(data / "study/guard/base-final")
    followup(data / "study/guard/ref-test")
    isolated_off(data / "study/guard/base-quiet")
    followup(data / "study/guard/start-end", repeat=True)
