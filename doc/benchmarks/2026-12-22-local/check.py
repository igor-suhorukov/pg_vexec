# SPDX-License-Identifier: Apache-2.0
"""Check paired output equality, query coverage and timings with the standard library."""
import csv
import io
import math
import statistics
from collections import defaultdict
from pathlib import Path
from zipfile import ZipFile


def read(archive, folder, name):
    with archive.open(f'{folder}/{name}.csv') as raw:
        return list(csv.DictReader(io.TextIOWrapper(raw, encoding='utf-8')))


def report(label, pairs):
    a, b = map(statistics.median, zip(*pairs))
    changes = sorted(100 * (y / x - 1) for x, y in pairs)
    paired = statistics.median(changes)
    wins = sum(y < x for x, y in pairs)
    print(f'{label:23} {a:9.3f} {b:9.3f} {100*(b/a-1):+6.2f}%   '
          f'paired median {paired:+6.2f}%   wins {wins}/{len(pairs)}')
    if label in ('sweep-auto', 'sweep-force', 'sweep-url'):
        # Two-sided sign interval for a median, assuming independent pairs.
        n = len(changes)
        k = max(i for i in range(n) if sum(math.comb(n, j) for j in range(i)) <= 0.025 * 2**n)
        print(f'  95% median interval [{changes[k-1]:+.2f}%, {changes[-k]:+.2f}%]')


def suite(archive, folder, name, mode, metric, rounds=3):
    times = defaultdict(dict)
    for r in read(archive, folder, name):
        if r['mode'] == mode:
            times[int(r['round'])][int(r['server'][-1])] = r
    assert set(times) == set(range(rounds + 1))
    samples = []
    for i, arms in sorted(times.items()):
        a, b = arms[0], arms[1]
        for key in ['tests', 'failed', 'failures', 'output_sha256']:
            assert a.get(key) == b.get(key)
        if i:
            samples.append((float(a[metric]), float(b[metric])))
    report(name + ' ' + mode, samples)


def sweep(archive, folder, mode):
    name = 'sweep-' + mode
    runs = [name]
    if folder == 'final' and mode == 'auto':
        runs.append('extra-auto')
    if folder == 'final' and mode != 'url':
        runs.append('swap-' + mode)
    totals = defaultdict(lambda: [0, 0])
    queries = defaultdict(set)
    for run in runs:
        for r in read(archive, folder, run):
            i, arm = int(r['round']), int(r['arm'])
            seen = queries[run, i, arm]
            assert r['query'] not in seen
            seen.add(r['query'])
            assert bool(int(r['projection'])) == (mode == 'url' and arm == 1 and r['query'] in ['34', '35'])
            if i >= 0:
                totals[run, i][arm] += float(r['execution_ms'])
    assert all(len(q) == 43 for q in queries.values())
    assert all(all(pair) for pair in totals.values())
    if folder == 'final' and mode != 'url':
        for reverse in [False, True]:
            pairs = [v for (run, _), v in totals.items() if run.startswith('swap-') == reverse]
            assert len(pairs) == (21 if mode == 'auto' else 7)
            report(name + (' swapped' if reverse else ' original'), pairs)
    report(name, list(totals.values()))


def cases(archive, folder, mode):
    name = 'queries-' + mode
    rows = read(archive, folder, name + '-answers')
    assert len(rows) == 43 and all(r['baseline_sha256'] == r['candidate_sha256'] for r in rows)
    by_query = defaultdict(lambda: [[], []])
    plans = defaultdict(set)
    for r in read(archive, folder, name):
        plans[r['query']].add(r['plan'])
        if int(r['round']) >= 0:
            by_query[r['query']][int(r['arm'])].append(float(r['execution_ms']))
    changes = {q for q, signatures in plans.items() if len(signatures) > 1}
    assert len(by_query) == 43 and changes == ({'11'} if folder == 'final' else set())
    a, b = [sum(statistics.median(t[j]) for t in by_query.values()) for j in [0, 1]]
    print(f'query medians {mode:9} {a:9.3f} {b:9.3f} {100*(b/a-1):+6.2f}%')


def main():
    with ZipFile(Path(__file__).with_name('guard-data.zip')) as archive:
        for folder in ('initial', 'final'):
            print(folder)
            pg = read(archive, folder, 'pg-manifest')
            assert len(pg) == 12 and all(row['exact'] == row['files'] == '243' for row in pg)
            gis = read(archive, folder, 'gis-manifest')
            assert len(gis) == 12 and all(row['files'] == '137' for row in gis)
            assert b'All 61 tests passed' in archive.read(folder + '/run.log')
            assert b'All 11 tests passed' in archive.read(folder + '/pq-run.log')
            if folder == 'final':
                qa = archive.read('final/qa.log').decode().splitlines()
                assert [x.split()[-1] for x in qa if 'Projection Active' in x] == [
                    'true', 'false', 'false', 'true', 'false', 'true', 'false']
            for mode in ['off', 'auto', 'force']:
                suite(archive, folder, 'pg', mode, 'wall_s')
                suite(archive, folder, 'gis-' + mode, mode, 'active_ms')
            suite(archive, folder, 'gis-force-repeat', 'force', 'active_ms', 5)
            for mode in ['auto', 'force']:
                cases(archive, folder, mode)
                sweep(archive, folder, mode)
            sweep(archive, folder, 'url')


if __name__ == '__main__':
    main()
