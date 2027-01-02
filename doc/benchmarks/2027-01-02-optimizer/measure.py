#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Time five ported SELECTs on two disposable servers without the probe."""

import argparse
import csv
import os
from pathlib import Path
import subprocess
import sys


def script(tests):
    click = tests / 'clickhouse_optimizer'
    duck = tests / 'duckdb_optimizer'
    sql = [r"""
LOAD 'vexec';
SET jit = off;
SET max_parallel_workers_per_gather = 0;
SET vexec.mode = auto;
SET statement_timeout = '30s';
""", (click / 'fixtures.sql').read_text()]
    cases = []

    def add(path, source, setup_start, setup_end, query):
        # Extract the setup and exactly one marked SELECT. No preceding
        # result queries, no time for fixture setup or result comparison.
        block = path.read_text().split('-- ' + source + '\n', 1)[1].split('ROLLBACK;', 1)[0]
        setup = block.split('-- ' + setup_end + '\n', 1)[0]
        if setup_start:
            setup = 'BEGIN;\n' + setup.split('-- ' + setup_start + '\n', 1)[1]
        statement = block.split('-- ' + query + '\n', 1)[1].split('\n-- ', 1)[0]
        cases.append(source.split('/')[-1] + ':' + query)
        sql.extend((setup, r'\echo __query', r'\timing on', statement,
                    r'\timing off', 'ROLLBACK;'))

    joins = click / 'sql/joins_04.sql'
    add(joins, 'tests/queries/0_stateless/04648_pr_plan_based_join_kinds.sql', None, 'L32', 'L128')
    add(joins, 'tests/queries/0_stateless/04524_inequality_join_read_in_order.sql', None, 'L53', 'L53')
    sql.append('SET default_table_access_method = vexec_duckdb;')
    add(duck / 'sql/optimizer_14.sql', 'test/optimizer/runtime_key_domain.test', None, 'L20', 'L50')
    add(duck / 'sql/optimizer_07.sql', 'test/optimizer/joins/fkpk_composite_key_ce.test', 'L94', 'L100', 'L100')
    add(duck / 'sql/optimizer_06.sql', 'test/optimizer/joins/aggregate_key_join_ce.test', None, 'L31', 'L54')
    return '\n'.join(sql) + '\n', cases


def run(host, sql, cases):
    result = subprocess.run(['psql', '-XqAt', '-v', 'ON_ERROR_STOP=1', '-h', host,
                             '-P', 'null=__NULL__', '-f', '-'],
                            input=sql, stdout=subprocess.PIPE, check=True, text=True,
                            env=dict(os.environ, LC_ALL='C'))
    blocks = result.stdout.split('__query\n')[1:]
    if len(blocks) != len(cases):
        raise ValueError(result.stdout)
    for case, block in zip(cases, blocks):
        rows, time = block.split('Time: ')
        yield case, sorted(rows.splitlines()), float(time.split()[0])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tests', type=Path)
    parser.add_argument('baseline_socket')
    parser.add_argument('candidate_socket')
    parser.add_argument('--pairs', type=int, default=12)
    args = parser.parse_args()
    sql, cases = script(args.tests)
    hosts = [args.baseline_socket, args.candidate_socket]
    writer = csv.writer(sys.stdout, lineterminator='\n')
    writer.writerow(('pair', 'first', 'query', 'baseline_ms', 'candidate_ms'))
    reference = {}
    for i in range(args.pairs + 1):
        times = [{}, {}]
        for index in (i % 2, 1 - i % 2):
            for case, rows, ms in run(hosts[index], sql, cases):
                if rows != reference.setdefault(case, rows):
                    raise ValueError(f'Result changed for {case} on {hosts[index]}')
                times[index][case] = ms
        if i:  # The first pair warms both builds.
            for case in cases:
                writer.writerow((i, ('baseline', 'candidate')[i % 2], case,
                                 times[0][case], times[1][case]))
            sys.stdout.flush()


if __name__ == '__main__':
    main()
