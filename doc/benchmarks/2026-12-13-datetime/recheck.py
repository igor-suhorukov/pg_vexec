#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Rerun enabled PostgreSQL modes, releasing each temporary instance after hashing."""
import argparse
import csv
import hashlib
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-13-duckdb-in"))
from compare import outputs
from postgres import run


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("suite", type=Path)
    parser.add_argument("first", type=Path)
    parser.add_argument("second", type=Path)
    parser.add_argument("--pairs", type=int, default=6)
    args = parser.parse_args()
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["mode", "round", "server", "wall_s", "tests", "failed", "failures", "output_sha256"])
    modes = ["auto", "force"]
    for i in range(args.pairs + 1):
        for mode in modes[::(-1 if i % 2 else 1)]:
            order = [args.first, args.second]
            if (i + modes.index(mode)) % 2:
                order.reverse()
            previous = None
            for server in order:
                with tempfile.TemporaryDirectory(prefix="pg-repeat-") as tmp:
                    work = Path(tmp)
                    stats = run(server.resolve() / "bin", args.suite.resolve(), mode, work)
                    data = outputs(work / "results/results")
                    if len(data) != 243 or (previous is not None and data != previous):
                        raise ValueError(f"Incomplete or different {mode} outputs in pair {i}")
                    previous = data
                    digest = hashlib.sha256(b"\0".join(data.values())).hexdigest()
                    out.writerow([mode, i, server.name, *stats, digest])
                    sys.stdout.flush()


if __name__ == "__main__":
    main()
