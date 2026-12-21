#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare separately preloaded VecAsOfJoin builds on the same logical CPU."""
import argparse
import csv
import json
import os
import sys
from contextlib import ExitStack
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / '2026-12-14-asof'))
from asof import CASES, EXPLAIN, QUERY, connect, sql

# Keep all seven eligible workloads from the first report.
SKEW = 'CASE WHEN i%10=0 THEN 1+(hashint4(i)&127) ELSE 0 END'
TESTS = {name: (n, m, keys, order, mem, 'k', 'k')
         for name, n, m, keys, order, mem, eligible in CASES if eligible}
TESTS.update({
    'descending': (100000, 20000, 128, 'i DESC', 16384, 'k', 'k'),
    'one_random': (100000, 20000, 1, 'hashint4(i)', 16384, 'k', 'k'),
    'gaps': (100000, 20000, 128, 'hashint4(i)', 16384, 'k-64', 'k*2-64'),
    'wide': (100000, 20000, 128, 'hashint4(i)', 16384, 'hashint4(k)', 'hashint4(k)'),
    'wide_time': (100000, 20000, 128, 'i', 16384, 'hashint4(k)', 'hashint4(k)'),
    'singleton': (100000, 20000, 20000, 'hashint4(i)', 16384, 'k', 'k'),
    'tight': (100000, 20000, 128, 'hashint4(i)', 469, 'k', 'k'),
    'tight_time': (100000, 20000, 128, 'i', 469, 'k', 'k'),
    'skew': (100000, 20000, 128, 'hashint4(i)', 16384, SKEW, SKEW),
    'timestamp': (100000, 20000, 128, 'hashint4(i)', 16384, 'k', 'k'),
    'reordered': (100000, 100000, 128, 'hashint4(i)', 16384, 'k', 'k'),
    'large': (1000000, 200000, 128, 'hashint4(i)', 32768, 'k', 'k'),
})


def trial(args, sessions, name, out, plans):
    n, m, keys, order, mem, trade_key, quote_key = TESTS[name]
    explain = EXPLAIN.replace('FORMAT JSON', 'SERIALIZE TEXT, FORMAT JSON') if args.serialize else EXPLAIN
    quote_cols = ('price int, ts bigint NOT NULL, symbol int NOT NULL' if name == 'reordered'
                  else 'symbol int NOT NULL, ts bigint NOT NULL, price int')
    changes = ''
    if name == 'timestamp':
        changes = ''.join(f"""ALTER TABLE {table} ALTER ts TYPE timestamp
                              USING timestamp '1960-01-01' + ts * interval '1 ms';"""
                          for table in ('trades', 'quotes'))
    setup = f"""
      BEGIN; SET LOCAL vexec.mode = off;
      CREATE TEMP TABLE trades(id int, symbol int NOT NULL, ts bigint NOT NULL);
      CREATE TEMP TABLE quotes({quote_cols});
      INSERT INTO trades SELECT i,{trade_key},i
        FROM (SELECT i,(i-1)%{keys} k FROM generate_series(1,{n}) i) t ORDER BY {order};
      INSERT INTO quotes(symbol,ts,price) SELECT {quote_key}, i::bigint*{n}/{m},
          CASE WHEN i%19<>0 THEN i END
        FROM (SELECT i,(i-1)%{keys} k FROM generate_series(1,{m}) i) q;
      {changes}
      CREATE UNIQUE INDEX q_idx ON quotes(symbol,ts);
      ANALYZE trades; ANALYZE quotes;
      SET LOCAL work_mem='{mem}kB'
    """
    for s in sessions.values():
        sql(s, setup)
    # Identically populated temp heaps, no parallel or synchronized scans.
    # Check the full stream, including order, nulls and repeated values.
    ref = sql(next(iter(sessions.values())), QUERY)
    if ref.count('\n') != n:
        raise ValueError(name)
    for arm, s in sessions.items():
        sql(s, 'SET LOCAL vexec.mode=auto; SET LOCAL vexec.enable_asof_join=on')
        if sql(s, QUERY) != ref:
            raise ValueError((name, arm, 'wrong rows'))
    arms = list(sessions)
    for i in range(-2, args.pairs):
        # Alternate AB/BA for pairs, rotate the starting build for larger sets.
        offset = i % len(arms)
        for pos, arm in enumerate(arms[offset:] + arms[:offset]):
            doc = json.loads(sql(sessions[arm], explain + QUERY))[0]
            plan = doc['Plan']
            if (plan.get('Custom Plan Provider') != 'VecAsOfJoin'
                    or plan['Actual Rows'] != n or plan.get('Quotes Read') != m
                    or not plan.get('Probe Batches') or plan['Plans'][0]['Actual Loops']
                    or plan['Quote Array Bytes'] + plan.get('ASOF Range Bytes', 0) > mem * 1024):
                raise ValueError((name, arm, doc))
            if i == 0:
                plans[f'{name}-{arm}'] = doc
            if i >= 0:
                out.writerow([name, i, arm, pos, doc['Execution Time'], doc['Planning Time'],
                              plan['Quote Array Bytes'], plan.get('ASOF Range Bytes', 0),
                              plan['Probe Batches'], plan['Local Hit Blocks'], plan['Temp Written Blocks'],
                              plan['Local Read Blocks'], plan.get('ASOF Range Probes', 0)])
    for s in sessions.values():
        sql(s, 'ROLLBACK')
    sys.stdout.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('servers', nargs='+', help='label=/path/to/socket')
    parser.add_argument('--cpu', type=int, required=True)
    parser.add_argument('--pairs', type=int, default=20)
    parser.add_argument('--layout', choices=['postgres', 'arrow'], default='postgres')
    parser.add_argument('--temp-mb', type=int, default=8)
    parser.add_argument('--serialize', action='store_true', help='include server text output conversion')
    parser.add_argument('--cases', nargs='+', choices=TESTS, default=list(TESTS))
    parser.add_argument('--plans', type=Path, required=True)
    args = parser.parse_args()
    plans = {}
    out = csv.writer(sys.stdout, lineterminator='\n')
    out.writerow(('case,round,build,position,ms,plan_ms,quote_bytes,range_bytes,batches,'
                  'local_hits,temp_written,local_reads,range_probes').split(','))
    with ExitStack() as stack:
        sessions = {}
        for server in args.servers:
            arm, socket = server.split('=', 1)
            s = sessions[arm] = stack.enter_context(connect(socket))
            os.sched_setaffinity(int(sql(s, 'SELECT pg_backend_pid()')), {args.cpu})
            sql(s, f"""SET jit=off; SET max_parallel_workers_per_gather=0;
                SET temp_buffers='{args.temp_mb}MB';
                SET synchronize_seqscans=off; SET vexec.batch_format={args.layout}""")
        for name in args.cases:
            trial(args, sessions, name, out, plans)
    args.plans.write_text(json.dumps(plans, indent=1) + '\n')


if __name__ == '__main__':
    main()
