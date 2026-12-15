#!/usr/bin/env python3
"""Run the H2O.ai heap matrix on PostgreSQL with pg_vexec preloaded."""

import argparse
import csv
from itertools import permutations
import json
from pathlib import Path
from statistics import median
import subprocess
from zipfile import ZIP_DEFLATED, ZipFile


GROUP_COLUMNS = """id1 text, id2 text, id3 text, id4 int, id5 int, id6 int,
                   v1 int, v2 int, v3 double precision"""
JOIN_COLUMNS = "id1 int, id2 int, id3 int, id4 text, id5 text, id6 text"
INPUTS = {
    "g100": ("G1_1e7_1e2_0_0.csv", GROUP_COLUMNS),
    "g10": ("G1_1e7_1e1_0_0.csv", GROUP_COLUMNS),
    "g2": ("G1_1e7_2e0_0_0.csv", GROUP_COLUMNS),
    "x": ("J1_1e7_NA_0_0.csv", f"{JOIN_COLUMNS}, v1 double precision"),
    "small": ("J1_1e7_1e1_0_0.csv", "id1 int, id4 text, v2 double precision"),
    "medium": ("J1_1e7_1e4_0_0.csv", "id1 int, id2 int, id4 text, id5 text, v2 double precision"),
    "big": ("J1_1e7_1e7_0_0.csv", f"{JOIN_COLUMNS}, v2 double precision"),
}
GROUPS = [
    ("G1", "g100", "id1", "sum(v1) AS v1"),
    ("G2", "g100", "id1,id2", "sum(v1) AS v1"),
    ("G3", "g100", "id3", "sum(v1) AS v1, avg(v3) AS v3"),
    ("G4", "g100", "id4", "avg(v1) AS v1, avg(v2) AS v2, avg(v3) AS v3"),
    *[(f"G5-K{k}", f"g{k}", "id6", "sum(v1) AS v1, sum(v2) AS v2, sum(v3) AS v3")
      for k in (100, 10, 2)],
]
JOINS = [
    ("J1", "small", "id1", "JOIN", "r.id4 AS small_id4"),
    ("J2", "medium", "id2", "JOIN", "r.id1 AS medium_id1, r.id4 AS medium_id4, r.id5 AS medium_id5"),
    ("J3", "medium", "id2", "LEFT JOIN", "r.id1 AS medium_id1, r.id4 AS medium_id4, r.id5 AS medium_id5"),
    ("J4", "medium", "id5", "JOIN", "r.id1 AS medium_id1, r.id2 AS medium_id2, r.id4 AS medium_id4"),
    ("J5", "big", "id3", "JOIN", "r.id1 AS big_id1, r.id2 AS big_id2, r.id4 AS big_id4, "
                                 "r.id5 AS big_id5, r.id6 AS big_id6"),
]
LAYOUTS = ("shuffled", "sorted")
MODES = ("off", "auto", "force")
SETTINGS = """SET search_path = h2o_bench, public;
SET vexec.orca = off;
SET max_parallel_workers_per_gather = 0;
SET jit = off;
SET work_mem = '256MB';
SET hash_mem_multiplier = 2;
SET statement_timeout = '180s';
"""
EXPLAIN = "EXPLAIN (ANALYZE, BUFFERS, SETTINGS, TIMING OFF, SUMMARY ON, FORMAT JSON)"


def sorted_table(table, keys):
    return f"{table}_by_{keys.replace(',', '_')}"


def relation(table, keys, layout):
    return table if layout == "shuffled" else sorted_table(table, keys)


def queries(layout):
    for name, table, keys, measures in GROUPS:
        yield name, f"SELECT {keys}, {measures} FROM {relation(table, keys, layout)} GROUP BY {keys}"
    for name, rhs, key, kind, columns in JOINS:
        lhs = relation("x", key, layout)
        yield name, f"SELECT x.*, {columns}, r.v2 FROM {lhs} x {kind} {relation(rhs, key, layout)} r USING ({key})"


def load(psql, run, data):
    for filename, _ in INPUTS.values():
        if not (data / filename).is_file():
            raise FileNotFoundError(data / filename)
    run("CREATE SCHEMA h2o_bench;")
    for table, (filename, columns) in INPUTS.items():
        print(f"Loading {filename}", flush=True)
        run(f"CREATE UNLOGGED TABLE {table} ({columns});")
        with (data / filename).open("rb") as source:
            subprocess.run(psql + ["-c", f"COPY h2o_bench.{table} FROM STDIN WITH (FORMAT csv, HEADER MATCH)"],
                           stdin=source, check=True)
    sorts = {(table, keys) for _, table, keys, _ in GROUPS}
    sorts.update((table, key) for _, rhs, key, _, _ in JOINS for table in ("x", rhs))
    for table, keys in sorted(sorts):
        target = sorted_table(table, keys)
        print(f"Creating {target}", flush=True)
        run(f"CREATE UNLOGGED TABLE {target} AS SELECT * FROM {table} ORDER BY {keys}, ctid;")
    for table in sorted(set(INPUTS) | {sorted_table(table, keys) for table, keys in sorts}):
        run(f"VACUUM (FREEZE, ANALYZE) {table};")


def nodes(root):
    yield root.get("Custom Plan Provider", root["Node Type"])
    for child in root.get("Plans", []):
        yield from nodes(child)


def measure(run, out, rounds):
    with (out / "samples.csv").open("w", newline="") as samples, \
         (out / "summary.csv").open("w", newline="") as summaries, \
         ZipFile(out / "plans.zip", "w", compression=ZIP_DEFLATED) as plans:
        sample = csv.writer(samples, lineterminator="\n")
        summary = csv.writer(summaries, lineterminator="\n")
        sample.writerow(["query", "layout", "round", "position", "mode", "execution_ms", "planning_ms"])
        summary.writerow(["query", "layout", "mode", "rows", "median_ms", "min_ms", "max_ms",
                          "temp_read_blocks", "temp_written_blocks", "plan_nodes"])
        for index, cases in enumerate(zip(*(queries(layout) for layout in LAYOUTS))):
            # Alternate which physical layout runs first across queries.
            layouts = list(zip(LAYOUTS, cases))
            if index % 2:
                layouts.reverse()
            for layout, (name, query) in layouts:
                print(f"Timing {name} {layout}", flush=True)
                warmup = {}
                timings = {mode: [] for mode in MODES}
                orders = list(permutations(MODES))
                for round_no in range(rounds + 1):
                    order = orders[(round_no + index) % len(orders)]
                    for position, mode in enumerate(order, 1):
                        plan = json.loads(run(f"{EXPLAIN} {query};", mode))[0]
                        node = plan["Plan"]
                        if round_no == 0:
                            warmup[mode] = node
                            plans.writestr(f"{name}-{layout}-{mode}.json", json.dumps(plan, indent=2) + "\n")
                        elif (list(nodes(node)), node["Actual Rows"]) != (
                                list(nodes(warmup[mode])), warmup[mode]["Actual Rows"]):
                            raise RuntimeError(f"Plan or result count changed for {name} {layout} {mode}")
                        else:
                            timings[mode].append(plan["Execution Time"])
                            sample.writerow([name, layout, round_no, position, mode,
                                             plan["Execution Time"], plan["Planning Time"]])
                    samples.flush()
                for mode, times in timings.items():
                    node = warmup[mode]
                    summary.writerow([name, layout, mode, node["Actual Rows"], median(times), min(times), max(times),
                                      node.get("Temp Read Blocks", 0), node.get("Temp Written Blocks", 0),
                                      " / ".join(nodes(node))])
                summaries.flush()


def verify(run, out):
    with (out / "checks.csv").open("w", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(["query", "layout", "mode", "rows", "answer_check"])
        for shuffled, ordered in zip(*(queries(layout) for layout in LAYOUTS)):
            name, reference_query = shuffled
            print(f"Checking {name}", flush=True)
            group = next((group for group in GROUPS if group[0] == name), None)
            if group:
                keys = group[2]
                first_key = keys.split(",")[0]
                # Each result has unique keys. Integer and numeric aggregates can compare
                # exactly. Changes in floating-point reduction order allow a small error.
                predicates = [f"r.{first_key} IS NULL", f"a.{first_key} IS NULL",
                              "r.v1 IS DISTINCT FROM a.v1"]
                if " AS v2" in group[3]:
                    predicates.append("r.v2 IS DISTINCT FROM a.v2")
                if " AS v3" in group[3]:
                    predicates.extend([
                        "(r.v3 IS NULL) <> (a.v3 IS NULL)",
                        "a.v3 IN ('NaN', 'Infinity', '-Infinity')",
                        "abs(r.v3 - a.v3) > 1e-10 * greatest(1.0, abs(r.v3), abs(a.v3))",
                    ])
                run(f"CREATE UNLOGGED TABLE reference AS {reference_query};")
                try:
                    ref_rows = run("SELECT count(*) FROM reference;").strip()
                    for layout, (_, query) in zip(LAYOUTS, (shuffled, ordered)):
                        for mode in MODES:
                            checked = run(f"""
                                CREATE TEMP TABLE answer AS {query};
                                SET vexec.mode = off;
                                SELECT count(a.{first_key}),
                                       count(*) FILTER (WHERE {" OR ".join(predicates)})
                                FROM reference r FULL JOIN answer a USING ({keys});
                            """, mode).strip()
                            if checked != f"{ref_rows}|0":
                                raise RuntimeError(f"{name} {layout} {mode}: expected {ref_rows}|0, got {checked}")
                            writer.writerow([name, layout, mode, ref_rows, "0 differing groups"])
                finally:
                    run("DROP TABLE reference;")
            else:
                reference = None
                for layout, (_, query) in zip(LAYOUTS, (shuffled, ordered)):
                    for mode in MODES:
                        checksum = run(f"""
                            CREATE TEMP TABLE answer AS {query};
                            SET vexec.mode = off;
                            SELECT count(*), sum(hash_record_extended(a, 0)::numeric),
                                   bit_xor(hash_record_extended(a, 1)) FROM answer a;
                        """, mode).strip()
                        if reference is None:
                            reference = checksum
                        if checksum != reference:
                            raise RuntimeError(f"{name} {layout} {mode}: {checksum} != {reference}")
                        rows, hashes = checksum.split("|", 1)
                        writer.writerow([name, layout, mode, rows, hashes])
            stream.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--psql", default="psql")
    parser.add_argument("--dsn", help="libpq connection string. PGHOST, PGPORT and PGDATABASE also work.")
    parser.add_argument("--data", type=Path, help="directory containing the seven upstream CSV files")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--phase", choices=["all", "load", "measure", "verify"], default="all")
    parser.add_argument("--rounds", type=int, default=6)
    args = parser.parse_args()
    if args.phase in ("all", "load") and args.data is None:
        parser.error("--data is required to load the fixture")
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    psql = [args.psql, "-XqAtw", "-v", "ON_ERROR_STOP=1"]
    if args.dsn:
        psql.extend(["--dbname", args.dsn])

    def run(sql, mode="off"):
        return subprocess.run(psql, input=SETTINGS + f"SET vexec.mode = {mode};\n" + sql,
                              stdout=subprocess.PIPE, check=True, text=True).stdout

    # SHOW before SET verifies that pg_vexec registered the setting.
    subprocess.run(psql + ["-c", "SHOW vexec.mode"], stdout=subprocess.DEVNULL, check=True)
    args.out.mkdir(parents=True, exist_ok=True)
    if args.phase in ("all", "load"):
        load(psql, run, args.data)
    if args.phase in ("all", "measure"):
        measure(run, args.out, args.rounds)
    if args.phase in ("all", "verify"):
        verify(run, args.out)


if __name__ == "__main__":
    main()
