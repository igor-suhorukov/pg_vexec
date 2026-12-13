#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare the output files saved by postgres.py and postgis.py."""
import argparse
import csv
import hashlib
from pathlib import Path
import sys


def outputs(folder):
    return {path.name: path.read_bytes() for path in sorted(folder.glob("*.out"))}


def compare(out, suite, mode, pair, before, after, count):
    a, b = outputs(before), outputs(after)
    if len(a) != count or a.keys() != b.keys():
        raise ValueError(f"Incomplete results in {before} or {after}")
    if a != b:
        raise ValueError(f"{mode} {pair} differs in {[k for k in a if a[k] != b[k]]}")
    digest = hashlib.sha256(b"\0".join(a.values())).hexdigest()
    out.writerow([suite, mode, pair, count, digest])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pg", type=Path, help="postgres.py work directory")
    parser.add_argument("off", type=Path, help="postgis.py work directory in off mode")
    parser.add_argument("auto", type=Path, help="postgis.py work directory in auto mode")
    parser.add_argument("force", type=Path, help="postgis.py work directory in force mode")
    parser.add_argument("--before", default="0", help="suffix for p and r directories")
    parser.add_argument("--after", default="11")
    args = parser.parse_args()
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["suite", "mode", "round", "files", "matching_sha256"])
    native = outputs(args.off / f"0-r{args.before}")
    for mode in ("off", "auto", "force"):
        for name, root, prefix, subdir, count in [
            ("postgres", args.pg, f"{mode}-p", "results/results", 243),
            ("postgis", getattr(args, mode), "r", "", 137),
        ]:
            reference = sorted(root.glob(f"*-{prefix}{args.before}"))
            if not reference or len(reference) != len(list(root.glob(f"*-{prefix}{args.after}"))):
                raise ValueError(f"Incomplete pairs in {root}")
            for folder in reference:
                i = folder.name.split("-")[0]
                candidate = root / f"{i}-{prefix}{args.after}"
                compare(out, name, mode, i, folder / subdir, candidate / subdir, count)
        # Independently check the PostGIS enabled-mode results against off.
        # postgis.py verifies every repetition against the first within a mode.
        enabled = outputs(getattr(args, mode) / f"0-r{args.after}")
        for key, data in enabled.items():
            normal = data.replace(b"Vec Seq Scan", b"Seq Scan")
            normal = normal.replace(b"Vec Bitmap Heap Scan", b"Bitmap Heap Scan")
            if normal != native[key]:
                raise ValueError(f"PostGIS {mode} differs from off in {key}")


if __name__ == "__main__":
    main()
