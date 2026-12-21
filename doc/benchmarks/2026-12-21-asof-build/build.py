#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare the enabled ASOF operator using different quote layouts on Linux."""
import argparse
import csv
import json
import os
from pathlib import Path
import sys
from contextlib import ExitStack

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / '2026-12-21-asof'))
from compare import EXPLAIN, QUERY, TESTS, connect, sql

# The earlier study permuted the probes. Vary physical quote order independently.
CASES = {name: (*data, 'i') for name, data in TESTS.items()}
for name, source, order in [
    ('random_quotes', 'shuffled', 'hashint4(i)'),
    ('random_dense', 'dense', 'hashint4(i)'),
    ('one_random_build', 'one_key', 'hashint4(i)'),
    ('wide_random', 'wide', 'hashint4(i)'),
    ('clustered', 'time', 'k,i'),
    ('clustered_dense', 'dense', 'k,i'),
    ('reverse', 'time', 'i DESC'),
    ('rotated', 'time', '(i>10000) DESC,i'),
    ('random_large', 'large', 'hashint4(i)'),
]:
    CASES[name] = (*TESTS[source], order)
CASES['wide_large'] = (*TESTS['large'][:5], 'hashint4(k)', 'hashint4(k)', 'i')
CASES['wide_many'] = (*TESTS['dense'][:2], 4096, 'hashint4(i)', 16384, 'hashint4(k)', 'hashint4(k)', 'i')
CASES['wide_unique'] = (*TESTS['singleton'][:5], 'hashint4(k)', 'hashint4(k)', 'i')
CASES['tight_dense'] = (*TESTS['dense'][:4], 2344, 'k', 'k', 'i')


def setup(name, storage, trade_time="i", quote_time=None):
    n, m, keys, order, mem, tkey, qkey, build_order = CASES[name]
    if quote_time is None:
        quote_time = f"i::bigint*{n}/{m}"
    cols = ('price int, ts bigint NOT NULL, symbol int NOT NULL' if name == 'reordered'
            else 'symbol int NOT NULL, ts bigint NOT NULL, price int')
    changes = ''
    if name == 'timestamp':
        changes = ''.join(f"""ALTER TABLE {table} ALTER ts TYPE timestamp
                              USING timestamp '1960-01-01' + ts * interval '1 ms';"""
                          for table in ('trades', 'quotes'))
    return f"""
        BEGIN; SET LOCAL vexec.mode=off;
        CREATE {storage} TABLE trades(id int, symbol int NOT NULL, ts bigint NOT NULL);
        CREATE {storage} TABLE quotes({cols});
        INSERT INTO trades SELECT i,{tkey},{trade_time}
            FROM (SELECT i,(i-1)%{keys} k FROM generate_series(1,{n}) i) t ORDER BY {order};
        INSERT INTO quotes(symbol,ts,price) SELECT {qkey},{quote_time},
            CASE WHEN i%19<>0 THEN i END
            FROM (SELECT i,(i-1)%{keys} k FROM generate_series(1,{m}) i) q ORDER BY {build_order};
        {changes}
        CREATE UNIQUE INDEX q_idx ON quotes(symbol,ts);
        ANALYZE trades; ANALYZE quotes;
        SET LOCAL work_mem='{mem}kB'
    """


def trial(args, sessions, name, out, plans, prepare=setup):
    n, m, _, _, mem, *_ = CASES[name]
    explain = EXPLAIN.replace('FORMAT JSON', 'SERIALIZE TEXT, FORMAT JSON') if args.serialize else EXPLAIN
    for s in sessions.values():
        sql(s, prepare(name, args.storage))
    ref = sql(next(iter(sessions.values())), QUERY)
    if ref.count('\n') != n:
        raise ValueError(name)
    for label, s in sessions.items():
        sql(s, 'SET LOCAL vexec.mode=auto; SET LOCAL vexec.enable_asof_join=on')
        if sql(s, QUERY) != ref:
            raise ValueError((name, label, 'different result stream'))
    labels = list(sessions)
    for i in range(-2, args.pairs):
        offset = i % len(labels)
        for pos, label in enumerate(labels[offset:] + labels[:offset]):
            s = sessions[label]
            start = int(s.schedstat.read_text().split()[0])
            doc = json.loads(sql(s, explain + QUERY))[0]
            cpu_ms = (int(s.schedstat.read_text().split()[0]) - start) / 1e6
            p = doc['Plan']
            if (p.get('Custom Plan Provider') != 'VecAsOfJoin' or p['Actual Rows'] != n
                    or p.get('Quotes Read') != m or not p.get('Probe Batches')
                    or p['Plans'][0]['Actual Loops'] or p['Plans'][1]['Actual Rows'] != m
                    or p['Quote Array Bytes'] + p['ASOF Range Bytes'] + p.get('ASOF Time Bytes', 0)
                    > p.get('ASOF Peak Build Bytes', mem * 1024)
                    or p.get('ASOF Time Probes', 0) > p['ASOF Range Probes']
                    or p.get('ASOF Peak Build Bytes', 0) > mem * 1024):
                raise ValueError((name, label, doc))
            if i == 0:
                plans[f'{name}-{label}'] = doc
            if i >= 0:
                scan = p['Plans'][1]
                out.writerow([name, i, label, pos, doc['Execution Time'], doc['Planning Time'],
                              p['Quote Array Bytes'], p['ASOF Range Bytes'], p['Probe Batches'],
                              p['ASOF Range Probes'], p.get('ASOF Peak Build Bytes', ''),
                              scan.get('Custom Plan Provider', scan['Node Type']),
                              scan['Local Hit Blocks'], scan['Local Read Blocks'],
                              scan['Shared Hit Blocks'], scan['Shared Read Blocks'], cpu_ms,
                              p.get('ASOF Quote Order', '')])
    for s in sessions.values():
        sql(s, 'ROLLBACK')
    sys.stdout.flush()


def main(prepare=setup):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('servers', nargs='+', help='label=/path/to/socket')
    parser.add_argument('--cpu', type=int, required=True)
    parser.add_argument('--pairs', type=int, default=20)
    parser.add_argument('--layout', choices=['postgres', 'arrow'], default='postgres')
    parser.add_argument('--storage', choices=['temp', 'unlogged'], default='temp')
    parser.add_argument('--temp-mb', type=int, default=8)
    parser.add_argument('--serialize', action='store_true')
    parser.add_argument('--cases', nargs='+', choices=CASES, default=list(CASES))
    parser.add_argument('--plans', type=Path, required=True)
    args = parser.parse_args()
    plans = {}
    out = csv.writer(sys.stdout, lineterminator='\n')
    out.writerow(('case,round,build,position,ms,plan_ms,quote_bytes,range_bytes,batches,'
                  'range_probes,peak_build_bytes,scan,local_hits,local_reads,shared_hits,shared_reads,'
                  'backend_cpu_ms,ordering').split(','))
    with ExitStack() as stack:
        sessions = {}
        for server in args.servers:
            label, socket = server.split('=', 1)
            s = sessions[label] = stack.enter_context(connect(socket))
            pid = int(sql(s, 'SELECT pg_backend_pid()'))
            os.sched_setaffinity(pid, {args.cpu})
            s.schedstat = Path(f'/proc/{pid}/schedstat')
            sql(s, f"""SET jit=off; SET max_parallel_workers_per_gather=0;
                SET temp_buffers='{args.temp_mb}MB'; SET synchronize_seqscans=off;
                SET vexec.batch_format={args.layout}""")
        for name in args.cases:
            trial(args, sessions, name, out, plans, prepare)
    args.plans.write_text(json.dumps(plans, indent=1) + '\n')


if __name__ == '__main__':
    main()
