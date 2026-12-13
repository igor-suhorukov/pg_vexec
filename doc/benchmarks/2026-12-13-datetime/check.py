#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare actual vector projections with native PostgreSQL in the same session."""
import argparse
import json

from bench import paired

SETUP = """
SET jit=off;
SET max_parallel_workers_per_gather=0;
SET timezone='UTC';
SET work_mem='96MB';
SET vexec.mode=off;
CREATE TEMP TABLE cycle AS
SELECT i, date '2000-01-01' + i AS d FROM generate_series(0,146096) i;
CREATE TEMP TABLE edges AS
SELECT i, t, t::timestamptz z,
       CASE i%37 WHEN 0 THEN date '5874897-12-31' - i%400
                 WHEN 1 THEN date '4714-11-24 BC' + i%400
                 WHEN 2 THEN date '0001-01-01' - i%800
                 WHEN 3 THEN date '0001-01-01' + i%800
                 ELSE t::date END d
FROM (SELECT i, CASE i%31
          WHEN 0 THEN NULL
          WHEN 1 THEN timestamp '-infinity'
          WHEN 2 THEN timestamp 'infinity'
          WHEN 3 THEN timestamp '4714-11-24 BC'
          WHEN 4 THEN timestamp '294276-12-31 23:59:59.999999'
          WHEN 5 THEN timestamp '0001-01-01' - i%365 * interval '1 day'
          WHEN 6 THEN timestamp '0001-01-01' + i%365 * interval '1 day'
          WHEN 7 THEN timestamp '2000-01-01' + (i%49-24)*interval '1 hour'
                      + (i%3-1)*interval '1 microsecond'
          ELSE timestamp '2000-01-01' + (hashint4(i)%1000000)*interval '1 day'
               + hashint4(-i)*interval '1 microsecond' END t
      FROM generate_series(1,8193) i) s;
ANALYZE cycle;
ANALYZE edges;
"""
CALENDAR = "year decade century millennium quarter month day doy week isoyear dow isodow".split()
CLOCK = "hour minute second milliseconds microseconds".split()


def cases():
    columns = ",".join(f"extract({f} FROM d)" for f in CALENDAR)
    yield "SELECT i," + columns + " FROM cycle ORDER BY i"
    yield "SELECT i," + columns + " FROM edges ORDER BY i"
    for f in CALENDAR + CLOCK + ["epoch"]:
        yield (f"SELECT i,extract({f} FROM t),date_part('{f}',t),extract({f} FROM z),"
               f"CASE WHEN i%23=1 THEN date_part('{f}',t) END FROM edges ORDER BY i")


def vector_projection(plan):
    if plan.get("Custom Plan Provider") == "VecScan":
        return plan["Kernel Steps"] > 0 and plan["Fallback Steps"] == 0
    return any(vector_projection(child) for child in plan.get("Plans", []))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    checks = 0
    with paired.connect(parser.parse_args().socket) as session:
        paired.sql(session, SETUP)
        for query in cases():
            paired.sql(session, "SET vexec.mode=off")
            expected = paired.sql(session, query)
            for layout in ("postgres", "arrow"):
                for rows in (1024, 4096):
                    paired.sql(session, f"SET vexec.mode=force; SET vexec.batch_format={layout}; "
                               f"SET vexec.batch_rows={rows}")
                    plan = json.loads(paired.sql(session, "EXPLAIN (VERBOSE, FORMAT JSON) " + query))
                    if not vector_projection(plan[0]["Plan"]):
                        raise ValueError(f"No vector projection for {query}")
                    if paired.sql(session, query) != expected:
                        raise ValueError((query, layout, rows))
                    checks += 1
    print(f"{checks} ordered comparisons matched native PostgreSQL")


if __name__ == "__main__":
    main()
