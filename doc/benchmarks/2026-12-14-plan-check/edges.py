#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check serial plain SUM results, including cancellation and errors."""
import csv
from pathlib import Path
import subprocess
import sys

setup = """
SET vexec.mode=off;
SET jit=off;
SET max_parallel_workers_per_gather=0;
CREATE TEMP TABLE edge AS
 SELECT i::int a, i::bigint*10000000000 b, (i%100)::int2 c,
        (ARRAY[1e16::float8,1,-1e16,0,1])[i%5+1] d, NULL::int n,
        (9223372036854775807::int8 - i) high,
        '1e308'::float8 huge, 'NaN'::float8 nan
 FROM generate_series(1,30001) i;
ALTER TABLE edge ADD COLUMN extra int DEFAULT 123;
ANALYZE edge;
"""
queries = {
    "cancel": "sum(a),sum(b),sum(c),sum(d)",
    "all_null": "sum(a),sum(b),sum(c),sum(n)",
    "large_missing": "sum(a),sum(c),sum(high),sum(extra)",
    "nan": "sum(a),sum(b),sum(c),sum(nan)",
    "overflow": "sum(a),sum(b),sum(c),sum(huge)",
    "filter": "sum(a),sum(b),sum(c),sum(d) FILTER(WHERE c>7)",
    "expr": "sum(a),sum(b),sum(c),sum(d+17)",
    "empty": "sum(a),sum(b),sum(c),sum(d)",
}
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(["layout", "batch", "query", "off", "baseline", "prototype"])
for layout in ("postgres", "arrow"):
    for batch in (1024, 4096):
        for name, expr in queries.items():
            results = []
            for host, mode in [(sys.argv[1], "off"), (sys.argv[1], "auto"), (sys.argv[2], "auto")]:
                cmd = setup + ("DELETE FROM edge;" if name == "empty" else "")
                cmd += f"SET vexec.batch_format={layout}; SET vexec.batch_rows={batch}; SET vexec.mode={mode};"
                cmd += f"SELECT {expr} FROM edge;"
                run = subprocess.run(["psql", "-XqAt", "-h", host, "-vON_ERROR_STOP=1",
                                      "-vVERBOSITY=sqlstate", "-c", cmd],
                                     text=True, capture_output=True, check=False)
                if run.returncode and not (name == "overflow" and "22003" in run.stderr):
                    raise ValueError(run.stderr)
                results.append((run.stderr if run.returncode else run.stdout).strip())
            out.writerow([layout, batch, name, *results])
            if len(set(results)) != 1:
                raise ValueError((layout, batch, name, results))
