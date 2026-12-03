# SPDX-License-Identifier: Apache-2.0
"""Seeded bag and three-valued-logic checks. Uses psql's connection environment."""
import argparse
import os
from pathlib import Path
import random
import subprocess
import sys


def trial(rows, projection, filters, partition):
    where = " AND ".join(filters) or "TRUE"
    query = f"SELECT {projection} FROM mt WHERE {where}"
    parts = " UNION ALL ".join(
        f"{query} AND ({partition}) IS {v}" for v in ("TRUE", "FALSE", "UNKNOWN")
    )
    comparisons = []
    for left, right in (("expected", "actual"), ("actual", "split")):
        for a, b in ((left, right), (right, left)):
            comparisons.append(f"(TABLE {a} EXCEPT ALL TABLE {b})")
    diffs = " UNION ALL ".join(comparisons)
    return f"""BEGIN;
SET LOCAL vexec.mode = off;
SET LOCAL max_parallel_workers_per_gather = 0;
CREATE TEMP TABLE mt (x int, y int, t text) USING vexec_test_am;
INSERT INTO mt SELECT NULLIF(i % 17, 3), NULLIF(i % 7, 2),
  CASE WHEN i % 13 <> 0 THEN 'k' || ((i / 211 + i % 9) % 19) END
  FROM generate_series(1, {rows}) i;
CREATE TEMP TABLE expected AS {query};
SET LOCAL vexec.mode = force;
SET LOCAL vexec.batch_dictionary = on;
SET LOCAL vexec_test.source_dictionaries = on;
SET LOCAL vexec.batch_format = arrow;
CREATE TEMP TABLE actual AS {query};
CREATE TEMP TABLE split AS {parts};
SELECT EXISTS (SELECT FROM ({diffs}) differences);
ROLLBACK;
"""


def mismatch(script):
    run = subprocess.run(["psql", "-XqAt", "-v", "ON_ERROR_STOP=1"], input=script,
                         text=True, capture_output=True)
    if run.returncode or run.stdout.strip() not in ("t", "f"):
        raise RuntimeError(run.stderr or run.stdout)
    return run.stdout.strip() == "t"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seed", type=int, default=1949)
    parser.add_argument("--cases", type=int, default=12)
    parser.add_argument("--output", type=Path, default=Path(os.getenv("RESULTS_DIR", "/tmp")))
    args = parser.parse_args()
    rng = random.Random(args.seed)
    atoms = ["x IS DISTINCT FROM y", "x < y", "y IS NOT NULL", "t LIKE 'k1%'",
             "x BETWEEN 2 AND 14", "y IN (0, 1, NULL)", "length(t) = 2", "t <> 'k8'"]
    for case in range(args.cases):
        rows = rng.choice([1023, 1024, 1025, 4097, 8193])
        projection = rng.choice(["x, t", "y, upper(t) AS t", "x + y AS n", "t IS NULL AS b"])
        filters = rng.sample(atoms, rng.randrange(4))
        partition = " OR ".join(rng.sample(atoms, 2))
        if not mismatch(trial(rows, projection, filters, partition)):
            continue
        for atom in filters.copy():
            shorter = [f for f in filters if f != atom]
            if mismatch(trial(rows, projection, shorter, partition)):
                filters = shorter
        while rows > 1 and mismatch(trial(rows // 2, projection, filters, partition)):
            rows //= 2
        args.output.mkdir(parents=True, exist_ok=True)
        path = args.output / f"metamorphic-{args.seed}-{case}.sql"
        path.write_text(trial(rows, projection, filters, partition))
        sys.exit(f"bag mismatch, seed {args.seed}, case {case}, replay with psql -f {path}")
    print(f"{args.cases} metamorphic cases passed (seed {args.seed})")


if __name__ == "__main__":
    main()
