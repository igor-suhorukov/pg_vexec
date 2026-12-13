#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Alternate PostgreSQL's parallel schedule on two prebuilt installations."""
import argparse
import csv
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time


def run(bindir, suite, mode, work):
    config = work / "test.conf"
    config.write_text(f"shared_preload_libraries='vexec'\nvexec.mode={mode}\n")
    pkglib = subprocess.check_output([bindir / "pg_config", "--pkglibdir"], text=True).strip()
    cmd = [Path(pkglib) / "pgxs/src/test/regress/pg_regress",
           f"--temp-instance={work}/instance", f"--temp-config={config}",
           f"--bindir={bindir}", f"--dlpath={suite}", f"--inputdir={suite}",
           f"--expecteddir={suite}", f"--outputdir={work}/results",
           f"--schedule={suite}/parallel_schedule", "--encoding=UTF8", "--no-locale"]
    env = dict(os.environ, PATH=f"{bindir}:" + os.environ["PATH"],
               LD_LIBRARY_PATH=str(bindir.parent / "lib"))
    with (work / "run.log").open("w") as log:
        start = time.perf_counter()
        result = subprocess.run(cmd, env=env, cwd=work, stdout=log, stderr=subprocess.STDOUT)
        elapsed = time.perf_counter() - start
    report = (work / "run.log").read_text()
    tests = re.findall(r"^(not ok|ok)\s+\d+\s+[-+]\s+(\S+)", report, re.M)
    if len(tests) != 243:
        raise RuntimeError(f"Incomplete run, see {work}/run.log")
    failures = sorted(name for status, name in tests if status == "not ok")
    if result.returncode != int(bool(failures)):
        raise RuntimeError(f"Unexpected return code, see {work}/run.log")
    return round(elapsed, 6), len(tests), len(failures), " ".join(failures)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("suite", type=Path, help="built REL_19_STABLE src/test/regress")
    parser.add_argument("before", type=Path, help="baseline PostgreSQL installation prefix")
    parser.add_argument("after", type=Path, help="candidate PostgreSQL installation prefix")
    parser.add_argument("--pairs", type=int, default=3)
    parser.add_argument("--modes", nargs="+", choices=["off", "auto", "force"],
                        default=["off", "auto", "force"])
    args = parser.parse_args()
    root = Path(tempfile.mkdtemp(prefix="pg-pairs-"))
    print(root, file=sys.stderr)
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["mode", "round", "server", "wall_s", "tests", "failed", "failures"])
    for i in range(args.pairs + 1):
        step = i % len(args.modes)
        for mode in args.modes[step:] + args.modes[:step]:
            order = [args.before, args.after]
            if (i + args.modes.index(mode)) % 2:
                order.reverse()
            for server in order:
                folder = root / f"{i}-{mode}-{server.name}"
                folder.mkdir()
                stats = run(server.resolve() / "bin", args.suite.resolve(), mode, folder)
                out.writerow([mode, i, server.name, *stats])
                sys.stdout.flush()


if __name__ == "__main__":
    main()
