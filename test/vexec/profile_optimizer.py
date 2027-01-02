#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Label optimizer pack statements for pg_otel_probe and map advisor nodes back to SQL."""

import argparse
import csv
import json
import re
import sys
from collections import defaultdict
from pathlib import Path

PACKS = ('clickhouse', 'duckdb', 'questdb')
SOURCE = re.compile(r'-- (tests?/.*|.*\.java)$')
MARKER = re.compile(r'-- ([LQ]\d+(?:\.\d+)?)$')


def statement_role(line):
    """Classify marker lines using the result-query conventions of these packs."""
    command = re.match(r'[\s(]*([a-z]+)\b', line, re.I)
    keyword = command[1].upper() if command else ''
    if keyword in ('SELECT', 'WITH', 'EXECUTE'):
        return 'query'
    if keyword in ('CREATE', 'INSERT', 'DROP', 'ANALYZE', 'DELETE', 'PREPARE',
                   'UPDATE', 'ALTER', 'DEALLOCATE', 'TRUNCATE'):
        return 'setup'
    return 'unknown'


def generate(args):
    """Keep each selected source's entire transaction, including unmarked setup."""
    selected = set(args.source)
    found = set()
    total = 0
    writer = csv.writer(sys.stdout, lineterminator='\n')
    writer.writerow(('app', 'source', 'file', 'line', 'role'))
    for pack in args.packs:
        root = args.tests / (pack + '_optimizer')
        paths = sorted((root / 'sql').glob('*.sql'))
        if not paths:
            sys.exit(f'Missing SQL in {root}')
        for path in paths:
            label = pack[:2] + '_' + path.stem
            commands = []
            source = None
            before = total
            lines = path.read_text().splitlines()
            for number, line in enumerate(lines, 1):
                header = SOURCE.fullmatch(line)
                if header:
                    source = header[1]
                # Preserve file-level setup such as QuestDB's ticks table.
                if source and selected and source not in selected:
                    continue
                marker = MARKER.fullmatch(line)
                if marker:
                    if not source:
                        sys.exit(f'No source for {path}:{number}')
                    # Upstream markers can repeat after loop expansion. The port's
                    # file and line distinguish even identical SQL templates.
                    app = f'{label}_{number + 1}'
                    if not re.fullmatch(r'[a-z0-9_]{1,63}', app):
                        sys.exit(f'Invalid application_name for {path}:{number}')
                    commands.append(f"SET LOCAL application_name = '{app}';")
                    if number == len(lines):
                        sys.exit(f'Missing statement at {path}:{number}')
                    writer.writerow((app, source + ':' + marker[1], path.name, number + 1,
                                     statement_role(lines[number])))
                    found.add(source)
                    total += 1
                commands.append(line)
            if before == total:
                continue
            if pack == 'duckdb':
                # The SQL file itself selects the DuckDB table AM.
                setup = f'CREATE SCHEMA {path.stem}; SET search_path = {path.stem}, public;'
                commands.append(f'DROP SCHEMA {path.stem};')
            else:
                setup = 'SET search_path = pg_temp, pg_catalog;\n' + (root / 'fixtures.sql').read_text()
            script = args.directory / (label + '.sql')
            script.write_text(setup + '\n' + '\n'.join(commands) + '\n')
    if selected - found:
        sys.exit(f'Unknown sources: {sorted(selected - found)}')
    if not total:
        sys.exit('No optimizer cases found')


def rank(args):
    with args.cases.open() as f:
        cases = {row['app']: row for row in csv.DictReader(f)}
    report = json.loads(args.engine.read_text())

    def identity(node):
        return tuple(node.get(k) for k in ('database', 'application_name', 'toplevel',
                                           'template', 'plan', 'node_id', 'custom_name'))

    rules = defaultdict(list)
    for finding in report['findings']:
        rules[identity(finding)].append(finding['rule'])
    writer = csv.writer(sys.stdout, delimiter='\t', lineterminator='\n')
    writer.writerow(('self_ms', 'operator', 'node', 'runs', 'inputs', 'loops', 'rules',
                     'app', 'port', 'source', 'implementation'))
    for node in report['operators']:
        case = cases.get(node['application_name'])
        if not case or not node['toplevel']:
            continue
        m = node['metrics']
        cost = m['total_self_ms']
        writer.writerow(('' if cost is None else round(cost, 3), node['custom_name'], node['node_id'],
                         node['runs'], m['rows_in'], m['nloops'], ','.join(sorted(rules[identity(node)])),
                         case['app'], case['file'] + ':' + case['line'],
                         case['source'], node['source']))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(required=True)
    gen = commands.add_parser('generate', help='write psql scripts and print a CSV source map')
    gen.add_argument('directory', type=Path)
    gen.add_argument('packs', choices=PACKS, nargs='+')
    gen.add_argument('--tests', type=Path, default=Path(__file__).resolve().parents[1])
    gen.add_argument('--source', action='append', default=[], help='exact upstream file, repeatable')
    gen.set_defaults(func=generate)
    table = commands.add_parser('rank', help='annotate an engine-optimization report')
    table.add_argument('cases', type=Path)
    table.add_argument('engine', type=Path)
    table.set_defaults(func=rank)
    options = parser.parse_args()
    options.func(options)
