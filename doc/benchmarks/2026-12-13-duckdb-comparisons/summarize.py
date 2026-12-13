#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Recompute candidate/base ratios and wall-time medians from the recorded pairs."""
import csv
from pathlib import Path
from statistics import median, quantiles

HERE = Path(__file__).resolve().parent


def rows(name):
    with (HERE / f"{name}.csv").open() as f:
        yield from csv.DictReader(f)


def examples(first, reverse, queries):
    """Report the parent first even when the benchmark swapped the sockets."""
    forward = {r["query"]: r for r in rows(first)}
    backward = {r["query"]: r for r in rows(reverse)}
    for name in queries:
        a, b = forward[name], backward[name]
        print(f"{name:14}", end="")
        for r, lhs, rhs in ((a, "before_ms", "after_ms"), (b, "after_ms", "before_ms")):
            x, y = float(r[lhs]), float(r[rhs])
            print(f"   {x:.3f} -> {y:.3f} ms ({100 * (y / x - 1):+5.1f}%)", end="")
        print()


def execution(name):
    ratios = []
    for r in rows(name):
        times = {Path(r[side]).name: float(r[side + "_ms"]) for side in ("before", "after")}
        ratios.append(times["s7"] / times["s0"])
    print(f"{name:14} {len(ratios):3} queries   {median(ratios):.4f}")


def wall(mode, *names, field="wall_s"):
    pairs = {}
    for name in names:
        for r in rows(name):
            if r["mode"] != mode or r["round"] == "0":
                continue
            pair = pairs.setdefault((name, r["round"]), {})
            revision = r["server"][1:]
            if revision in pair:
                raise ValueError(f"Duplicate server in {name} round {r['round']}")
            pair[revision] = float(r[field]) / (1000 if field == "active_ms" else 1)
    before = [p["0"] for p in pairs.values()]
    after = [p["7"] for p in pairs.values()]
    changes = [100 * (b / a - 1) for a, b in zip(before, after)]
    lo, mid, hi = quantiles(changes, n=4, method="inclusive") if len(changes) > 1 else changes * 3
    print(f"{'+'.join(names):18} {field:9} {mode:5} {len(pairs):2} pairs   {median(before):.3f} -> {median(after):.3f} s"
          f"   {mid:+.2f}%   [{lo:+.2f}%, {hi:+.2f}%]")


if __name__ == "__main__":
    print("Query            PostgreSQL auto                Arrow force")
    examples("float2", "float2rev", ("f_real_eq", "d_float8_eq", "columns", "nan_eq"))
    examples("int4", "int5rev", ("b_default_lt", "t_default_lt", "b_series"))
    examples("heap7", "heap7rev", ("h_lt", "thin_lt", "s_eq", "t_lt", "payload"))
    examples("quiet", "quietrev", ("b_where",))
    print()
    for stem in ("general", "combined", "quiet", "spatial", "geo", "recheck"):
        execution(stem)
        execution(stem + "rev")
    for m in ("auto", "force"):
        wall(m, "pg7", "morepg")
        wall(m, m + "7", "more" + m)
    wall("off", "pg7")
    wall("off", "off7")
    for series in (("active",), ("activerev",), ("active", "activerev")):
        wall("auto", *series)
        wall("auto", *series, field="active_ms")
    for m in ("auto", "off", "force"):
        wall(m, "tickets" + m, field="active_ms")
