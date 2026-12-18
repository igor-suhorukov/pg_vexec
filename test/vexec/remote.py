#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare the actual client rows, including nulls and repeated values."""
from pathlib import Path
import os
import subprocess

psql = Path(os.environ.get("PG_BINDIR", "")) / "psql"
setup = """
BEGIN;
SET vexec.mode=off;
SET timezone='America/New_York';
SET max_parallel_workers_per_gather=2;
SET min_parallel_table_scan_size=0;
SET parallel_setup_cost=0;
SET parallel_tuple_cost=0;
SET vexec.min_rows=10000;
CREATE UNLOGGED TABLE remote_values WITH (parallel_workers=2) AS
SELECT i, NULLIF(i%53,1) AS v, CASE i%4 WHEN 0 THEN -2147483648
  WHEN 1 THEN 2147483647 WHEN 2 THEN 0 ELSE -i END::int AS x,
  CASE WHEN i%33=0 THEN NULL WHEN i%71=0 THEN '-infinity'::timestamptz
  WHEN i%97=0 THEN 'infinity'::timestamptz
  ELSE '2025-11-02 05:59:59.123456+00'::timestamptz+(i/100)*interval '1 sec' END AS ts
FROM generate_series(1,20000)i;
ANALYZE remote_values;
SET client_min_messages=debug1;
"""


def fetch(mode, statement):
    cmd = setup + f"SET vexec.mode={mode};\n{statement}\nROLLBACK;\n"
    result = subprocess.run([str(psql), "-XqAt", "-vON_ERROR_STOP=1", "-P", "null=\\N"],
                            input=cmd.encode(), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode:
        raise RuntimeError(result.stderr.decode())
    return sorted(result.stdout.splitlines()), b"vexec: direct integer result output" in result.stderr


def check(statement, direct):
    expected, used = fetch("off", statement)
    if used or not expected:
        raise AssertionError("invalid reference")
    actual, used = fetch("auto", statement)
    if actual != expected or used != direct:
        raise AssertionError(f"unexpected receiver or result for {statement}, direct={used}")


check("SELECT i,v,x FROM remote_values;", True)
check("SELECT ts,i,v,x FROM remote_values;", True)
# Repeat instants on either side of a daylight-saving transition, then
# exercise a different output style and a timestamp that changes every row.
check("SET DateStyle='Postgres, DMY'; SELECT i,ts,x FROM remote_values;", True)
check("SET timezone='Asia/Kathmandu'; SELECT i,ts,x FROM remote_values;", True)
check("SELECT i,timestamptz '2025-01-01 UTC' + i*interval '1 microsecond',x FROM remote_values;", True)
check("SELECT i,ts,ts,x FROM remote_values;", False)
check("SELECT i,v,x,ts FROM remote_values WHERE i >= $1 \\bind 1\n\\g", True)
check("SELECT " + ",".join(["x"] * 96) + " FROM remote_values;", True)
check("SELECT i,x::text FROM remote_values;", False)
check("SELECT i,x FROM remote_values WHERE i <= 3;", False)
check("SET max_parallel_workers_per_gather=0; SELECT i,v,x FROM remote_values;", False)
# Exercise serial range reads with a lossy BRIN recheck.
check("""CREATE INDEX ON remote_values USING brin(i) WITH (pages_per_range=4);
         SET max_parallel_workers_per_gather=0;
         SET enable_seqscan=off;
         SET vexec.enable_bitmapscan=off;
         SELECT i,ts,v,x FROM remote_values WHERE i>=2000 AND i<19000;""", True)
check("DECLARE c CURSOR FOR SELECT i,v,x FROM remote_values; FETCH 3 FROM c;", False)
print("Client result checks passed")
