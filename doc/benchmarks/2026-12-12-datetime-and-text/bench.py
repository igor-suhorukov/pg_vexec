#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extend the paired PostgreSQL 19 benchmark with temporal and text queries."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "2026-12-12-expressions-and-aggregates"))
import paired

paired.SETUP += """
SET timezone='UTC';
CREATE TEMP TABLE days AS
SELECT i, t::date d, t, t::timestamptz z
FROM (SELECT i, timestamp '2000-01-01' +
      (i%73049-36524)*interval '1 day' + (i%86400)*interval '1.000001 second' t
      FROM generate_series(1,{rows}) i) s;
ANALYZE days;
"""
paired.ALL_QUERIES.update({
    "to_date": "SELECT min(t::date),max(t::date) FROM days",
    "date_filter": "SELECT count(*) FROM days WHERE t::date >= '2001-01-01'",
    "date_sparse": "SELECT count(*) FILTER (WHERE t::date >= '2001-01-01') FROM days WHERE i%31=2",
    "to_ts": "SELECT count(*) FROM days WHERE d::timestamp < t",
    "ts_filter": "SELECT count(*) FROM days WHERE d::timestamp >= '2001-01-01'",
    "ts_sparse": "SELECT min(d::timestamp) FILTER (WHERE i%31=2) FROM days",
    "day_range": "SELECT count(*) FROM days WHERE d < '2000-06-01'",
    "dow": "SELECT sum(extract(dow FROM d)) FROM days",
    "ts_dow": "SELECT sum(date_part('dow',t)) FROM days",
    "ts_isodow": "SELECT sum(extract(isodow FROM t)) FROM days",
    "tz_dow": "SELECT count(*) FROM days WHERE extract(isodow FROM z) > 5",
    "year": "SELECT sum(extract(year FROM d)) FROM days",
    "ts_year": "SELECT sum(date_part('year',t)) FROM days",
    "ts_month": "SELECT sum(extract(month FROM t)) FROM days",
    "ts_week": "SELECT sum(date_part('week',t)) FROM days",
    "doy": "SELECT sum(extract(doy FROM d)) FROM days",
    "ts_doy": "SELECT sum(date_part('doy',t)) FROM days",
    "ts_epoch": "SELECT sum(date_part('epoch',t)) FROM days",
    "ts_hour": "SELECT sum(date_part('hour',t)) FROM days",
    "trunc_day": "SELECT max(date_trunc('day',t)) FROM days",
    "trunc_min": "SELECT count(*) FROM days WHERE date_trunc('minute',t) < t",
    "trunc_hour": "SELECT max(date_trunc('hour',t)) FROM days",
    "trunc_sec": "SELECT max(date_trunc('second',t)) FROM days",
    "trunc_ms": "SELECT max(date_trunc('milliseconds',t)) FROM days",
    "trunc_us": "SELECT max(date_trunc('microseconds',t)) FROM days",
    "eq": "SELECT count(*) FILTER (WHERE g='g17') FROM vexec_bench_input",
    "ne": "SELECT count(*) FILTER (WHERE 'abc'<>g) FROM vexec_bench_input",
    "eq_long": "SELECT count(*) FILTER (WHERE payload=repeat('0',128)) FROM vexec_bench_input",
    "eq_empty": "SELECT count(*) FILTER (WHERE payload<>'') FROM vexec_bench_input",
    "eq_sparse": "SELECT count(*) FILTER (WHERE g='g1') FROM vexec_bench_input WHERE b=7",
    "eq_cols": "SELECT count(*) FILTER (WHERE g=payload) FROM vexec_bench_input",
    "wildcard": "SELECT count(*) FILTER (WHERE payload LIKE '%') FROM vexec_bench_input",
    "neg_wildcard": "SELECT count(*) FILTER (WHERE g NOT LIKE '%%') FROM vexec_bench_input",
    "like_4": "SELECT count(*) FILTER (WHERE payload LIKE '%abcd%') FROM vexec_bench_input",
    "like_8": "SELECT count(*) FILTER (WHERE payload LIKE '%abc123ef%') FROM vexec_bench_input",
    "like_32": "SELECT count(*) FILTER (WHERE payload LIKE '%0123456789abcdef0123456789abcdef%') FROM vexec_bench_input",
    "like_early": "SELECT count(*) FILTER (WHERE payload LIKE '%aa%') FROM vexec_bench_input",
    "like_near": "SELECT count(*) FILTER (WHERE payload LIKE '%aaba%') FROM vexec_bench_input",
    "like_near31": "SELECT count(*) FILTER (WHERE payload LIKE '%aaaaaaaaaaaaaaabaaaaaaaaaaaaaaa%') FROM vexec_bench_input",
    "like_small": "SELECT count(*) FILTER (WHERE g LIKE '%17%') FROM vexec_bench_input",
    "like_anchors": "SELECT count(*) FILTER (WHERE payload LIKE 'ab%cd') FROM vexec_bench_input",
    "like_three": "SELECT count(*) FILTER (WHERE payload LIKE 'abc%def') FROM vexec_bench_input",
    "like_four": "SELECT count(*) FILTER (WHERE payload LIKE 'abcd%efab') FROM vexec_bench_input",
    "like_long": "SELECT count(*) FILTER (WHERE payload LIKE 'abcd1234%1234efab') FROM vexec_bench_input",
    "like_hit3": "SELECT count(*) FILTER (WHERE payload LIKE 'aaa%aaa') FROM vexec_bench_input",
    "like_hit4": "SELECT count(*) FILTER (WHERE payload LIKE 'aaaa%aaaa') FROM vexec_bench_input",
    "like_hit8": "SELECT count(*) FILTER (WHERE payload LIKE 'aaaaaaaЖ%aaaaaaaa') FROM vexec_bench_input",
    "like_late": "SELECT count(*) FILTER (WHERE payload LIKE 'aab%aaa') FROM vexec_bench_input",
    "like_late4": "SELECT count(*) FILTER (WHERE payload LIKE 'aaab%aaaa') FROM vexec_bench_input",
    "like_last": "SELECT count(*) FILTER (WHERE g LIKE 'g1%7') FROM vexec_bench_input",
})

if __name__ == "__main__":
    paired.main()
