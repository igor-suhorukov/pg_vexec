#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare constant integer lists on two pg_vexec installations."""
from pathlib import Path
import sys

base = Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"
sys.path.insert(0, str(base))
import paired

paired.SETUP = """
SET vexec.mode=off;
SET jit=off;
SET max_parallel_workers_per_gather=0;
CREATE TEMP TABLE probes AS
SELECT i, (hashint4(i) & 63) - 32 AS k, (i % 64) - 32 AS seq,
       CASE WHEN i % 17 <> 0 THEN (hashint4(i) & 63) - 32 END AS nullable,
       (hashint4(i) & 1023) - 512 AS wide, hashint4(i) AS fullrange
FROM generate_series(1,{rows}) i;
ANALYZE probes;
CREATE TEMP TABLE rare AS
SELECT CASE WHEN i%32=0 THEN k END k, CASE WHEN i%2=0 THEN k END half,
       NULL::int AS empty, 0::int AS same, i FROM probes;
ANALYZE rare;
"""
queries = paired.ALL_QUERIES = {}


def literals(start, stop, step=1):
    return ",".join(map(str, range(start, stop, step)))


dense = literals(-16, 16)
odds = literals(-31, 32, 2)
for label, keys in [
    ("dense", dense), ("odds", odds), ("holes", literals(-512, 512, 3)),
    ("two", "-7,9"), ("three", "-7,0,9"), ("four", "-7,0,9,14"), ("eight", literals(-16, 16, 4)),
]:
    column = "wide" if label == "holes" else "k"
    for suffix, col in [("random", column), ("sorted", "seq"), ("null", "nullable"),
                        ("miss", "fullrange")]:
        queries[f"{label}_{suffix}"] = f"SELECT count(*) FILTER (WHERE {col} IN ({keys})) FROM probes"
    queries[f"{label}_heap"] = f"SELECT count(*) FROM probes WHERE {column} IN ({keys})"
    queries[f"{label}_sparse"] = (
        f"SELECT count(*) FILTER (WHERE seq=-1 AND {column} IN ({keys})) FROM probes")
    queries[f"{label}_series"] = (
        f"SELECT count(*) FILTER (WHERE i IN ({keys})) FROM generate_series(1,{{rows}}) i")
    if label in ("two", "three", "four", "eight"):
        queries[f"{label}_early"] = (
            f"SELECT count(*) FILTER (WHERE k IN (0,{','.join(keys.split(',')[1:])})) "
            "FROM probes WHERE k=0")
        queries[f"{label}_wide_heap"] = (
            f"SELECT count(*) FROM probes WHERE wide IN ({keys})")
        queries[f"{label}_full_heap"] = (
            f"SELECT count(*) FROM probes WHERE fullrange IN ({keys})")

queries.update({
    "heap_first": "SELECT sum(i) FROM probes WHERE i IN (1,2,3,4,5,6,7,8)",
    "heap_payload": f"SELECT sum(i) FROM probes WHERE k IN ({odds})",
    "heap_limit": "SELECT k FROM probes WHERE k IN (1,2,3,4) LIMIT 1",
    "heap_null": f"SELECT count(*) FROM probes WHERE nullable IN ({odds})",
    "heap_rare": f"SELECT count(*) FROM rare WHERE k IN ({odds})",
    "heap_half": f"SELECT count(*) FROM rare WHERE half IN ({odds})",
    "heap_empty": f"SELECT count(*) FROM rare WHERE empty IN ({odds})",
    "heap_same": "SELECT count(*) FROM rare WHERE same IN (0,1,2,3,4,5,6,7)",
    "heap_late": "SELECT count(*) FROM rare WHERE i IN (1,2,3,4)",
    "early_series": "SELECT count(*) FILTER (WHERE i-i IN (0,1,2,3,4,5,6,7)) "
                    "FROM generate_series(1,{rows}) i",
    "eight_not": "SELECT count(*) FILTER (WHERE k NOT IN (1,2,3,4,5,6,7,8)) FROM probes",
    "eight_mixed": "SELECT count(*) FILTER (WHERE k IN (1,2,3,4,5,6,NULL,NULL)) FROM probes",
    "dense_long": f"SELECT count(*) FILTER (WHERE wide IN ({literals(-200, 200)})) FROM probes",
    "dense_not": f"SELECT count(*) FILTER (WHERE k NOT IN ({dense})) FROM probes",
    "dense_mixed": f"SELECT count(*) FILTER (WHERE k IN ({dense},NULL,-16)) FROM probes",
    "dense_range": "SELECT count(*) FILTER (WHERE k BETWEEN -16 AND 15) FROM probes",
    "odds_not": f"SELECT count(*) FILTER (WHERE k NOT IN ({odds})) FROM probes",
    "hash": f"SELECT count(*) FILTER (WHERE fullrange IN ({literals(-5000000, 5000000, 100000)})) FROM probes",
    "one": "SELECT count(*) FROM probes WHERE k=1",
    "count": "SELECT count(*) FROM probes",
})

if __name__ == "__main__":
    paired.main()
