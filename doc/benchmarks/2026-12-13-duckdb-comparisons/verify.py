#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check every paired release output and count changes in VERBOSE plans."""
import argparse
import csv
import hashlib
from pathlib import Path
import re
import sys


def files(folder):
    return {p.name: p.read_bytes() for p in sorted(folder.glob("*.out"))}


def digest(data):
    return hashlib.sha256(b"\0".join(data.values())).hexdigest()


def compare_pg(name, before, after):
    """Permit only removed Prefilter lines and exact psql row-count changes."""
    old = before.splitlines(keepends=True)
    new = after.splitlines(keepends=True)
    j = removed = pending = 0
    for i, line in enumerate(old):
        if j < len(new) and line == new[j]:
            j += 1
            continue
        if (line.strip() == b"Prefilter: 1 of 1 quals" and i > 0 and
                old[i-1].strip() == b"Source: heap's pages"):
            pending += 1
            removed += 1
            continue
        count = re.fullmatch(rb"\((\d+) rows\)\n", line)
        if count and pending and j < len(new) and new[j] == (
                b"(%d rows)\n" % (int(count[1]) - pending)):
            j += 1
            pending = 0
            continue
        raise ValueError(f"{name} differs at baseline line {i+1}: {line!r}")
    if j != len(new) or pending:
        raise ValueError(f"Incomplete match in {name}")
    return removed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("pg", "off", "auto", "force"):
        parser.add_argument(arg, type=Path)
    parser.add_argument("--before", default="0")
    parser.add_argument("--after", default="7")
    parser.add_argument("--enabled-only", action="store_true", help="use prior off files as reference")
    args = parser.parse_args()
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["suite", "mode", "round", "files", "before_sha256", "after_sha256",
                  "removed_prefilters", "changed_plans"])
    native = files(args.off / f"0-r{args.before}")
    modes = ("auto", "force") if args.enabled_only else ("off", "auto", "force")
    for mode in modes:
        for suite, root, prefix, subdir, count in [
            ("postgres", args.pg, f"{mode}-p", "results/results", 243),
            ("postgis", getattr(args, mode), "r", "", 137),
        ]:
            baseline = sorted(root.glob(f"*-{prefix}{args.before}"))
            if not baseline or len(baseline) != len(list(root.glob(f"*-{prefix}{args.after}"))):
                raise ValueError(f"Incomplete pairs in {root}")
            for folder in baseline:
                i = folder.name.split("-")[0]
                candidate = root / f"{i}-{prefix}{args.after}"
                a, b = files(folder / subdir), files(candidate / subdir)
                if len(a) != count or a.keys() != b.keys():
                    raise ValueError(f"Incomplete outputs in {folder} or {candidate}")
                changed = [k for k in a if a[k] != b[k]]
                if changed and (suite == "postgis" or mode == "off"):
                    raise ValueError(f"{suite} {mode} {i} differs in {changed}")
                removed = sum(compare_pg(k, a[k], b[k]) for k in changed)
                out.writerow([suite, mode, i, count, digest(a), digest(b), removed, " ".join(changed)])
                if suite == "postgis":
                    for k, data in b.items():
                        normal = data.replace(b"Vec Seq Scan", b"Seq Scan")
                        normal = normal.replace(b"Vec Bitmap Heap Scan", b"Bitmap Heap Scan")
                        if normal != native[k]:
                            raise ValueError(f"PostGIS {mode} differs from off in {k}")


if __name__ == "__main__":
    main()
