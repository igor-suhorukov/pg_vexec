#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""PostGIS paired driver with database active time.

Based on ../2026-12-12-osm-refinement/postgis.py. Delay the final database
drop until after sampling its statistics from postgres. Keep the uninstall
test, which the --nodrop option would skip.
"""
import argparse
import csv
import hashlib
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="configured PostGIS 3.7.0 build tree")
    parser.add_argument("before", type=Path, help="first private socket directory")
    parser.add_argument("after", type=Path, help="second private socket directory")
    parser.add_argument("--pairs", type=int, default=5)
    parser.add_argument("--mode", choices=("off", "auto", "force"), default="auto")
    parser.add_argument("--tickets", action="store_true", help="isolate the core tickets test")
    args = parser.parse_args()
    src = args.source.resolve()
    tests, hooks = subprocess.check_output(
        ["make", "-s", "-C", "regress",
         '--eval=bench-list: ; @printf "%s\\n" "$(TESTS)" "$(RUNTESTFLAGS_INTERNAL)"',
         "bench-list"], cwd=src, text=True).splitlines()
    tests = [t.replace("./core/", "./regress/core/") for t in shlex.split(tests)
             if t.startswith("./core/")]
    if args.tickets:
        tests = ["./regress/core/tickets"]
    hooks = [t.replace("../regress/", "./regress/") for t in shlex.split(hooks)]
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["mode", "round", "server", "wall_s", "tests", "failed", "skipped",
                  "returncode", "output_sha256", "active_ms"])
    work = Path(tempfile.mkdtemp(prefix="postgis-pairs-"))
    print(work, file=sys.stderr)
    # Capture the complete processed output, including plans, before cleanup.
    runner = work / "run_test.pl"
    code = (src / "regress/run_test.pl").read_text()
    drop = 'system("dropdb $DB");'
    if code.count(drop) != 1:
        raise ValueError("Unexpected final database cleanup")
    code = code.replace(drop, "1;")
    marker = "\t# Clean up interim stuff"
    if code.count(marker) != 1:
        raise ValueError("Unexpected PostGIS test runner")
    runner.write_text(code.replace(marker,
        '\tcopy($outfile, $ENV{CAPTURE}."/".basename($TEST).".out") or die $!;\n' + marker))
    reference = None
    db = f"postgis_pairs_{os.getpid()}"
    for i in range(args.pairs + 1):
        for host in ((args.before, args.after) if i % 2 == 0 else (args.after, args.before)):
            folder = work / f"{i}-{host.name}"
            folder.mkdir()
            env = dict(os.environ, PGHOST=str(host.resolve()), PGOPTIONS=f"-c vexec.mode={args.mode}",
                       POSTGIS_REGRESS_DIR=str(src / "regress"), POSTGIS_TOP_BUILD_DIR=str(src),
                       POSTGIS_REGRESS_DB=db, PGIS_REG_TMPDIR=str(folder / "tmp"), CAPTURE=str(folder))
            with (folder / "runner.log").open("w") as log:
                start = time.perf_counter()
                result = subprocess.run(["perl", str(runner), "--extension", *hooks, *tests],
                                        cwd=src, env=env, stdout=log, stderr=subprocess.STDOUT)
                elapsed = time.perf_counter() - start
            log = (folder / "runner.log").read_text()
            counts = [int(match[1]) if (match := re.search(rf"^{k}:\s*(\d+)", log, re.M)) else 0
                      for k in ("Run tests", "Failed", "Skipped")]
            if counts[0] < len(tests):
                raise RuntimeError(f"Incomplete run, see {folder}/runner.log")
            outputs = {t: (folder / (Path(t).name + ".out")).read_bytes() for t in tests}
            digest = hashlib.sha256(b"\0".join(outputs.values())).hexdigest()

            stats = subprocess.check_output(
                ["psql", "-XqAt", "-vON_ERROR_STOP=1", "-d", "postgres", "-c",
                 "SELECT active_time FROM pg_stat_database WHERE datname='" + db + "'"],
                text=True, env=env).strip()
            if not stats or float(stats) <= 0:
                raise ValueError("No active_time for " + db)
            out.writerow([args.mode, i, host.name, round(elapsed, 6), *counts,
                          result.returncode, digest, stats])
            sys.stdout.flush()
            if reference is None:
                reference = outputs
            if outputs != reference:
                raise ValueError([t for t in tests if reference[t] != outputs[t]])
            subprocess.run(["dropdb", "--if-exists", db], check=True, env=env,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
