#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Median server execution times and paired percentage reductions."""
import argparse
import csv
import io
from pathlib import Path
from statistics import median, quantiles
from zipfile import ZipFile


def report(stream, before, after, metric):
    cases = {}
    for row in csv.DictReader(stream):
        arm = row['build']
        if arm not in (before, after):
            continue
        pair = cases.setdefault(row['case'], {}).setdefault(int(row['round']), {})
        if arm in pair:
            raise ValueError(f'duplicate measurement {row}')
        pair[arm] = float(row[metric])
    if not cases:
        raise ValueError('no matching builds')
    print(f'{"case":<18} {before:>9} {after:>9}     P25  median     P75  wins/pairs')
    wins = total = 0
    for case, rounds in cases.items():
        a, b = zip(*((p[before], p[after]) for p in rounds.values()))
        gains = [100 * (1 - y / x) for x, y in zip(a, b)]
        lo, mid, hi = quantiles(gains, n=4, method='inclusive')
        won = sum(g > 0 for g in gains)
        wins += won
        total += len(gains)
        print(f'{case:<18} {median(a):9.3f} {median(b):9.3f} '
              f'{lo:6.1f}% {mid:6.1f}% {hi:6.1f}%   {won:2}/{len(gains)}')
    print(f'{len(cases)} cases, {wins} wins in {total} pairs')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('series', nargs='*', default=['postgres', 'arrow', 'shared', 'repeat', 'buffered', 'serialize'])
    parser.add_argument('--before', default='base')
    parser.add_argument('--after', default='final')
    parser.add_argument('--metric', default='ms', choices=['ms', 'backend_cpu_ms'])
    args = parser.parse_args()
    for name in args.series:
        print(name, args.metric)
        if name.endswith('.csv'):
            with open(name, newline='') as stream:
                report(stream, args.before, args.after, args.metric)
        else:
            with ZipFile(Path(__file__).with_name('measurements.zip')) as archive:
                report(io.StringIO(archive.read(name + '.csv').decode()), args.before, args.after, args.metric)
