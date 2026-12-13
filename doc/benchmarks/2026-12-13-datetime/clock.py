#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Controls for predictable timestamp signs and exact unit boundaries."""
from bench import paired

paired.SETUP = """
SET vexec.mode=off;
SET timezone='UTC';
SET jit=off;
SET max_parallel_workers_per_gather=0;
CREATE TEMP TABLE stamps AS
SELECT timestamp '2026-01-01' + i * interval '13.000123 seconds' AS recent,
       timestamp '1999-01-01' - i * interval '1.123456 seconds' AS old,
       timestamp '2000-01-01' + (i-{rows}/2)*interval '1 minute' AS exact
FROM generate_series(1,{rows}) i;
ANALYZE stamps;
"""
paired.ALL_QUERIES = {}
for col in ("recent", "old", "exact"):
    for field in ("hour", "minute", "second", "milliseconds", "microseconds", "epoch"):
        paired.ALL_QUERIES[col + "_" + field] = f"SELECT sum(date_part('{field}',{col})) FROM stamps"
        paired.ALL_QUERIES[col + "_num_" + field] = f"SELECT sum(extract({field} FROM {col})) FROM stamps"

if __name__ == "__main__":
    paired.main()
