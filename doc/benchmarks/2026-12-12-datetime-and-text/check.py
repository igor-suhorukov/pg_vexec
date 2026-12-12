#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare calendar and text results against PostgreSQL, including batch edges."""
import argparse
import json

from bench import paired


SETUP = """
SET vexec.mode=off;
SET timezone='UTC';
SET jit=off;
SET max_parallel_workers_per_gather=0;
SET vexec.batch_rows=1024;
CREATE TEMP TABLE dates AS
SELECT i, t, t::date AS d, t::timestamptz AS z FROM (
    SELECT i, CASE i%997
        WHEN 0 THEN NULL
        WHEN 1 THEN timestamp '4714-11-24 BC'
        WHEN 2 THEN timestamp '294276-12-31 23:59:59.999999'
        WHEN 3 THEN timestamp 'infinity'
        WHEN 4 THEN timestamp '-infinity'
        ELSE timestamp '2000-01-01' + (i-4096)*interval '367 days'
             + (i%3-1)*interval '1 microsecond' END t
    FROM generate_series(1,8193) i) s;
CREATE TEMP TABLE strings AS
SELECT i, CASE WHEN i%23=0 THEN NULL
               WHEN i%17=0 THEN repeat(md5(i::text),100)
               ELSE repeat('a',i%130) || (ARRAY['','Ж','a','💡','abc'])[1+i%5] END s
FROM generate_series(1,4097) i;
ANALYZE dates;
ANALYZE strings;
CREATE TEMP TABLE anchors AS
SELECT n, i, CASE WHEN i=0 THEN repeat('a',2*n-1)
                  WHEN i=1 THEN repeat('a',2*n)
                  WHEN i=2 THEN repeat('a',n) || 'Ж' || repeat('a',n)
                  ELSE overlay(repeat('a',2*n) PLACING 'b' FROM 1+(i-3)%(2*n))
             END s
FROM generate_series(1,10) n, generate_series(0,255) i;
ANALYZE anchors;
"""

FIELDS = "year quarter month day decade century millennium isoyear week dow isodow doy".split()
UNITS = "day hour minute second milliseconds microseconds".split()


def compare(server, query, settings):
    paired.sql(server, "SET vexec.mode=off")
    expected = paired.sql(server, query)
    for setting in settings:
        paired.sql(server, "SET vexec.mode=force;" + setting)
        plan = json.loads(paired.sql(server, "EXPLAIN (FORMAT JSON) " + query))[0]["Plan"]
        if "VecScan" not in paired.nodes(plan):
            raise AssertionError(f"no vector scan in {query} with {setting}")
        if paired.sql(server, query) != expected:
            raise AssertionError(f"result differs for {query} with {setting}")
    return len(settings)


def check(server):
    paired.sql(server, SETUP)
    checks = 0
    formats = ["SET vexec.batch_format=" + fmt for fmt in ("postgres", "arrow")]
    queries = ["t::date,d::timestamp"]
    queries += [f"extract({f} FROM d),extract({f} FROM t),date_part('{f}',t),extract({f} FROM z)"
                for f in FIELDS]
    queries += [f"date_trunc('{unit}',t),date_trunc('{unit}',z)" for unit in UNITS]
    for columns in queries:
        checks += compare(server, f"SELECT i,{columns} FROM dates ORDER BY i", formats)
    layouts = ["SET vexec.batch_varlena_layout=" + layout for layout in ("datum", "view", "offsets")]
    checks += compare(server, "SELECT i,s='', 'Ж'<>s, s IS DISTINCT FROM 'abc', "
                      "s LIKE '%%', s NOT LIKE '%' FROM strings ORDER BY i", layouts)
    # Check a mismatch at every byte of either anchor, including overlapping loads.
    for n in range(1, 11):
        pattern = "'" + "a" * n + "%" + "a" * n + "'"
        query = (f"SELECT i,s LIKE {pattern},s NOT LIKE {pattern} "
                 f"FROM anchors WHERE n={n} ORDER BY i")
        checks += compare(server, query, layouts)
    for n in (1, 2, 3, 7, 15, 16, 17, 31, 32, 33, 63, 64, 65):
        for end in ("a", "abc", "Ж", "💡", "ba"):
            pattern = "'%" + "a" * n + end + "%'"
            query = (f"SELECT i,s LIKE {pattern},s NOT LIKE {pattern},"
                     f"CASE WHEN i%1024 BETWEEN 63 AND 129 THEN s LIKE {pattern} END "
                     "FROM strings ORDER BY i")
            checks += compare(server, query, layouts)
    print(f"Passed {checks} native comparisons")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    args = parser.parse_args()
    with paired.connect(args.socket) as server:
        check(server)
