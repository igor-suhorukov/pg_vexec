#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Time temporal fields with the existing paired execution driver."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"))
import paired

paired.SETUP = """
SET vexec.mode=off;
SET timezone='UTC';
SET jit=off;
SET max_parallel_workers_per_gather=0;
CREATE TEMP TABLE dates AS
SELECT i, t, t::date d, t::timestamptz z,
       date '2000-01-01' + (i%146097) seq,
       date '4714-11-24 BC' + ((hashint4(i)::bigint+2147483648)%2147483494)::int wide,
       CASE WHEN i%17<>0 THEN t END nt
FROM (SELECT i, timestamp '2000-01-01' + (hashint4(i)%73049)*interval '1 day'
       + (hashint4(-i)%86400)*interval '1.000001 second' t
       FROM generate_series(1,{rows}) i) q;
ANALYZE dates;
"""
paired.ALL_QUERIES = {}
for field in ("year", "month", "day", "quarter", "doy", "decade", "century", "millennium",
              "week", "isoyear", "dow", "isodow", "hour", "minute", "second", "milliseconds",
              "microseconds", "epoch"):
    if field not in ("hour", "minute", "second", "milliseconds", "microseconds"):
        paired.ALL_QUERIES["d_" + field] = f"SELECT sum(extract({field} FROM d)) FROM dates"
    paired.ALL_QUERIES["t_" + field] = f"SELECT sum(date_part('{field}',t)) FROM dates"
    if field in ("hour", "minute", "second", "milliseconds", "microseconds"):
        paired.ALL_QUERIES["z_" + field] = f"SELECT sum(extract({field} FROM z)) FROM dates"
for col in ("wide", "seq", "nt"):
    for field in ("year", "month", "doy", "week", "isoyear", "dow"):
        paired.ALL_QUERIES[col + "_" + field] = f"SELECT sum(extract({field} FROM {col})) FROM dates"
paired.ALL_QUERIES.update({
    "scan": "SELECT count(t) FROM dates",
    "cast": "SELECT max(t::date) FROM dates",
    "trunc": "SELECT max(date_trunc('day',t)) FROM dates",
    "sparse": "SELECT sum(date_part('year',nt)) FROM dates WHERE i%97=4",
    "sparse_time": "SELECT sum(extract(second FROM nt)) FROM dates WHERE i%97=4",
    "weekday": "SELECT count(*) FROM dates WHERE extract(isodow FROM z)>5",
    "by_month": "SELECT extract(month FROM d),count(*) FROM dates GROUP BY 1",
    "by_week": "SELECT extract(week FROM t),count(*) FROM dates GROUP BY 1",
    "by_hour": "SELECT extract(hour FROM t),count(*) FROM dates GROUP BY 1",
})

if __name__ == "__main__":
    paired.main()
