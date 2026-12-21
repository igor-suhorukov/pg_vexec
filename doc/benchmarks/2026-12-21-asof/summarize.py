#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Show median server times, paired reductions, inclusive quartiles and wins."""
import argparse
import csv
import io
from pathlib import Path
from statistics import median, quantiles
from zipfile import ZipFile


def report(stream, before, after):
    times = {}
    for row in csv.DictReader(stream):
        arm = row['build']
        if arm not in (before, after):
            continue
        pair = times.setdefault(row['case'], {}).setdefault(int(row['round']), {})
        if arm in pair:
            raise ValueError(f'Duplicate measurement {row}')
        pair[arm] = float(row['ms'])
    if not times:
        raise ValueError('No matching builds')
    print(f'{"case":<13} {before:>10} {after:>10}     P25  median     P75   wins/pairs')
    for case, rounds in times.items():
        a, b = zip(*((p[before], p[after]) for p in rounds.values()))
        gains = [100 * (1 - y / x) for x, y in zip(a, b)]
        q1, q2, q3 = quantiles(gains, n=4, method='inclusive')
        print(f'{case:<13} {median(a):10.3f} {median(b):10.3f} '
              f'{q1:6.1f}% {q2:6.1f}% {q3:6.1f}%   {sum(g > 0 for g in gains):2}/{len(gains)}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('series', nargs='*', default=['postgres', 'arrow', 'buffered'])
    parser.add_argument('--before', default='base')
    parser.add_argument('--after', default='final')
    args = parser.parse_args()
    for name in args.series:
        print(name)
        if name.endswith('.csv'):
            with open(name, newline='') as stream:
                report(stream, args.before, args.after)
        else:
            with ZipFile(Path(__file__).with_name('measurements.zip')) as archive:
                report(io.StringIO(archive.read(name + '.csv').decode()), args.before, args.after)
