#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare slot probes and their native fallback on disposable databases."""

import argparse
import csv
from itertools import permutations
import json
from pathlib import Path
from statistics import median
import subprocess


FIXTURE = """
SET vexec.mode = off;
CREATE SCHEMA join_fallback;
SET search_path = join_fallback, public;
CREATE UNLOGGED TABLE probe AS
SELECT i, i % 11000 AS k, (i % 11000) * 4096 AS sparse_key,
       'key' || (i % 11000) AS text_key,
       'value' || (i % 100) AS payload_a,
       'other' || (i % 1000) AS payload_b, i::double precision AS score
FROM generate_series(1, 1400000) AS g(i);
CREATE UNLOGGED TABLE build_dense AS
SELECT i AS k, i * 4096 AS sparse_key, 'key' || i AS text_key,
       'build' || i AS payload, i::double precision AS score
FROM generate_series(1, 10000) AS g(i);
CREATE UNLOGGED TABLE build_duplicate AS TABLE build_dense;
INSERT INTO build_duplicate SELECT * FROM build_dense WHERE k = 1;
VACUUM (FREEZE, ANALYZE) probe;
VACUUM (FREEZE, ANALYZE) build_dense;
VACUUM (FREEZE, ANALYZE) build_duplicate;
CREATE UNLOGGED TABLE build_stale_duplicate AS TABLE build_dense;
VACUUM (FREEZE, ANALYZE) build_stale_duplicate;
INSERT INTO build_stale_duplicate SELECT * FROM build_dense WHERE k = 1;
CREATE UNLOGGED TABLE build_stale_sparse WITH (fillfactor = 40) AS
SELECT k, k AS sparse_key, text_key, payload, score FROM build_dense;
VACUUM (FREEZE, ANALYZE) build_stale_sparse;
UPDATE build_stale_sparse SET sparse_key = k * 4096;
"""
SETTINGS = """
SET search_path = join_fallback, public;
SET vexec.orca = off;
SET vexec.debug_check_plans = on;
SET max_parallel_workers_per_gather = 0;
SET jit = off;
SET work_mem = '256MB';
"""
CASES = (
    ("sparse-int4", "sparse_key", "build_dense", "JOIN", "native"),
    ("duplicate-int4", "k", "build_duplicate", "LEFT JOIN", "native"),
    ("duplicate-text", "text_key", "build_duplicate", "JOIN", "native"),
    ("stale-sparse-int4", "sparse_key", "build_stale_sparse", "JOIN", "fallback"),
    ("stale-duplicate-int4", "k", "build_stale_duplicate", "LEFT JOIN", "fallback"),
    ("stale-duplicate-text", "text_key", "build_stale_duplicate", "JOIN", "fallback"),
    ("dense-int4", "k", "build_dense", "JOIN", "direct"),
    ("unique-text", "text_key", "build_dense", "JOIN", "direct"),
)
EXPLAIN = "EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON)"
OUTPUT_COLUMNS = "pi, pk, ps, pt, pa, pb, pscore, bk, bs, bt, bpayload, bscore"


def run(psql, dsn, sql):
    return subprocess.check_output(
        [psql, "-XqAtw", "-vON_ERROR_STOP=1", "--dbname", dsn],
        input=sql, text=True,
    )


def nodes(plan):
    yield plan
    for child in plan.get("Plans", []):
        yield from nodes(child)


def measure(args):
    arms = {
        "native": (args.baseline, "off"),
        "previous": (args.baseline, "auto"),
        "candidate": (args.candidate, "auto"),
    }
    orders = list(permutations(arms))
    args.out.mkdir(parents=True, exist_ok=True)
    regressions = []
    with (args.out / "samples.csv").open("w", newline="") as stream, \
         (args.out / "checks.csv").open("w", newline="") as check_stream:
        writer = csv.writer(stream, lineterminator="\n")
        checks = csv.writer(check_stream, lineterminator="\n")
        writer.writerow(["case", "round", "position", "arm", "execution_ms",
                         "rows", "direct", "fallback", "plan"])
        checks.writerow(["case", "arm", "rows", "sum_hash", "xor_hash"])
        for index, (name, key, build, join, strategy) in enumerate(CASES):
            query = f"SELECT p.*, b.* FROM probe p {join} {build} b ON p.{key} = b.{key}"
            samples = {arm: [] for arm in arms}
            signatures = {}
            for r in range(args.rounds + 1):
                for position, arm in enumerate(orders[(r + index) % len(orders)], 1):
                    dsn, mode = arms[arm]
                    sql = SETTINGS + f"SET vexec.mode = {mode};\n{EXPLAIN} {query};"
                    plan = json.loads(run(args.psql, dsn, sql))[0]
                    tree = plan["Plan"]
                    steps = list(nodes(tree))
                    direct = any(step.get("Direct Slot Probe", False) for step in steps)
                    fallback = any(step.get("Native Hash Join Fallback", False) for step in steps)
                    kinds = "/".join(step.get("Custom Plan Provider", step["Node Type"])
                                     for step in steps)
                    rows = tree["Actual Rows"]
                    signature = (rows, direct, fallback, kinds)
                    if signatures.setdefault(arm, signature) != signature:
                        raise RuntimeError(f"{name}: plan or row count changed for {arm}")
                    if r == 0:
                        (args.out / f"{name}-{arm}.json").write_text(json.dumps(plan, indent=2) + "\n")
                    else:
                        samples[arm].append(plan["Execution Time"])
                    writer.writerow([name, r, position, arm, plan["Execution Time"],
                                     rows, direct, fallback, kinds])
                stream.flush()
            if len({s[0] for s in signatures.values()}) != 1:
                raise RuntimeError(f"{name}: row counts differ")
            is_direct = strategy == "direct"
            if signatures["candidate"][1:3] != (is_direct, strategy == "fallback"):
                raise RuntimeError(f"{name}: candidate did not exercise the expected branch")
            if not is_direct and "Hash Join" not in signatures["candidate"][3].split("/"):
                raise RuntimeError(f"{name}: candidate did not execute native Hash Join")

            expected = None
            for arm, (dsn, mode) in arms.items():
                sql = SETTINGS + f"""
                    SET vexec.mode = {mode};
                    CREATE TEMP TABLE answer ({OUTPUT_COLUMNS}) AS {query};
                    SET vexec.mode = off;
                    SELECT count(*), sum(hash_record_extended(a,0)::numeric),
                           bit_xor(hash_record_extended(a,1)) FROM answer a;
                """
                answer = run(args.psql, dsn, sql).strip()
                if expected is None:
                    expected = answer
                if answer != expected:
                    raise RuntimeError(f"{name}: answer differed for {arm}")
                checks.writerow([name, arm, *answer.split("|")])
            check_stream.flush()

            control = "previous" if is_direct else "native"
            change = median(new / old - 1 for new, old in zip(samples["candidate"], samples[control]))
            print(f"{name}: {median(samples[control]):.2f} → {median(samples['candidate']):.2f} ms "
                  f"({change:+.1%} paired vs {control})", flush=True)
            if change > args.max_slowdown:
                regressions.append(name)

    if regressions:
        raise SystemExit("Performance guard exceeded for " + ", ".join(regressions))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--psql", default="psql")
    parser.add_argument("--prepare", metavar="DSN", help="create the fixture in a disposable database")
    parser.add_argument("--baseline", metavar="DSN")
    parser.add_argument("--candidate", metavar="DSN")
    parser.add_argument("--out", type=Path, default=Path("join-fallback-results"))
    parser.add_argument("--rounds", type=int, default=6)
    parser.add_argument("--max-slowdown", type=float, default=0.10)
    args = parser.parse_args()
    if args.prepare is not None:
        run(args.psql, args.prepare, FIXTURE)
    else:
        if args.baseline is None or args.candidate is None:
            parser.error("--baseline and --candidate are required for measurement")
        if args.rounds < 1 or args.max_slowdown < 0:
            parser.error("--rounds must be positive and --max-slowdown nonnegative")
        measure(args)


if __name__ == "__main__":
    main()
