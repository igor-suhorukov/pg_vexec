# SPDX-License-Identifier: Apache-2.0
"""Compare client wall time and output size under one exported snapshot."""
import os
from pathlib import Path
from statistics import median
import subprocess
from tempfile import TemporaryDirectory
from time import perf_counter

from cluster import PROGRAM, cluster, exported_snapshot, sql

rows = int(os.getenv("ROWS", "1000000"))
repeats = int(os.getenv("REPEATS", "3"))
modes = [("pg_dump", "directory"), (PROGRAM, "directory"),
         (PROGRAM, "parquet"), (PROGRAM, "iceberg")]


def timed(command):
    start = perf_counter()
    subprocess.run(command, check=True)
    return perf_counter() - start


with cluster():
    for i in range(4):
        sql(f"""CREATE UNLOGGED TABLE sales{i} AS
                SELECT i AS id, i*5::bigint AS qty, i%5=0 AS special, i%1000 AS grp,
                       (i*0.5)::double precision AS amount, '2025-01-01'::date+i%365 AS day,
                       'label-'||i AS label FROM generate_series(1,{rows}) i""")
    print(f"4 x {rows} rows, zstd:1, median of {repeats} runs, seconds and decimal MB")
    print("program format jobs dump MB restore_in_one_transaction")
    with exported_snapshot() as snapshot:
        for jobs in (1, 4):
            timings = {mode: [] for mode in modes}
            for repeat in range(repeats):
                shift = repeat % len(modes)
                for program, fmt in modes[shift:] + modes[:shift]:
                    with TemporaryDirectory() as tmp:
                        path = Path(tmp) / "out"
                        elapsed = timed([program, "-F", fmt, "-f", path, "-Zzstd:1",
                                         "-j", str(jobs), "--no-sync", "--snapshot", snapshot])
                        size = sum(f.stat().st_size for f in path.rglob("*") if f.is_file())
                        restored = 0
                        if jobs == 4:
                            sql("CREATE DATABASE recovered")
                            if fmt == "directory":
                                restored = timed(["pg_restore", "-1", "-d", "recovered", path])
                            else:
                                restored = timed([PROGRAM, "--restore", "-d", "recovered", "-f", path])
                            for i in range(4):
                                assert sql(f"SELECT count(*) FROM sales{i}", "recovered") == str(rows)
                            sql("DROP DATABASE recovered")
                        timings[program, fmt].append((elapsed, size / 1e6, restored))
            for (program, fmt), samples in timings.items():
                elapsed, size, restored = map(median, zip(*samples))
                print(Path(program).name, fmt, jobs, f"{elapsed:.3f}", f"{size:.2f}",
                      f"{restored:.3f}" if restored else "-", flush=True)
