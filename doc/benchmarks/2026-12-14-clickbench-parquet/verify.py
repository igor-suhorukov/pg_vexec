#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check archived plans, measurements and result digests with the standard library."""
from collections import defaultdict
import csv
import json
from math import comb
from io import StringIO
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def rows(name):
    return csv.DictReader(StringIO(archive.read(name + '.csv').decode()))


def series(*names):
    """Orient both execution orders as starting build, candidate."""
    samples = defaultdict(list)
    for name in names:
        reverse = name.startswith('-')
        pairs = defaultdict(dict)
        for r in rows('bench/' + name.lstrip('-')):
            q = r['case']
            if q in ('14', '24'):
                assert r['workers'] == '[16]', (name, r)
            i, pos, arm = map(int, (r['round'], r['pos'], r['arm']))
            assert arm == (pos + i) % 2
            if i >= 0:
                pairs[q, i][arm ^ reverse] = float(r['exec_ms'])
        for (q, i), pair in pairs.items():
            samples[q].append((pair[0], pair[1]))
    return samples


def interval(pairs):
    """Two-sided sign interval for a median of independent paired ratios."""
    ratios = sorted(b / a for a, b in pairs)
    n = len(ratios)
    tail = 0
    for i in range(n // 2 + 1):
        tail += comb(n, i)
        if tail * 40 > 2**n:
            return ratios[i], ratios[n - 1 - i]
    raise ValueError('incomplete series')


def summarize(pairs):
    before, after = map(median, zip(*pairs))
    ratios = [b / a for a, b in pairs]
    wins = sum(r < 1 for r in ratios)
    return f'{before:9.3f} {after:9.3f} {(median(ratios)-1)*100:+7.2f}% {wins:3}/{len(pairs)}'


def queries():
    shapes = json.loads(archive.read('shapes.json'))
    assert len(shapes) == 43
    assert [q for q, (before, after) in shapes.items() if before != after] == ['14']
    for build in (0, 15):
        plan = archive.read(f'plans/plans{build}').decode()
        assert plan.splitlines()[1:5] == ['force', 'arrow', '16', '16']
        for label in ('Workers Launched: 16', 'Parallel Vec Seq Scan on public.hits',
                      'Source: vexec_parquet', 'Vexec: mode force, format arrow'):
            assert plan.count(label) == 2
        assert plan.count('Partition Key:') == (2 if build == 0 else 1)
        if build:
            assert 'Pair Runs Packed' in plan and 'Packed Pairs Ranked' in plan
    print('experiment              before     after  paired change   wins')
    for name, q in [('window', '24'), ('guarded', '14'), ('rank', '14'), ('bypass', '14')]:
        print(f'{name:18} Q{q}', summarize(series(name)[q]))
    data = series('all', '-rev', '-confirm', 'follow', '-small', '-fresh', 'shortcheck', 'idle')
    assert set(data) == {f'{n:02}' for n in range(1, 44)}
    for q, samples in sorted(data.items()):
        assert len(samples) >= 28
        if q in ('14', '24'):
            assert len(samples) == 59 and all(a > b for a, b in samples)
        lo, hi = interval(samples)
        print(f'combined           Q{q}', summarize(samples),
              f'  95% [{100*(lo-1):+.2f}%, {100*(hi-1):+.2f}%]')
    controls = [d for q, d in data.items() if q not in ('14', '24')]
    ratios = [median(b/a for a, b in d) for d in controls]
    print(f'41 controls, median paired change {(median(ratios)-1)*100:+.2f}%')
    print(f'Largest paired slowdown {(max(ratios)-1)*100:+.2f}%')
    local = defaultdict(list)
    for r in rows('bench/local'):
        if int(r['round']) >= 0:
            local[r['engine'], r['threads'], r['query']].append(float(r['ms']))
    assert len(local) == 8
    for key, times in sorted(local.items()):
        assert len(times) == 23
        print(*key, f'{median(times):.3f} ms')
    for q in ('14', '24'):
        assert all(median(local['pg15', '16', q]) < median(local['clickhouse', t, q])
                   for t in ('16', '32'))
    result = archive.read('results.log').decode().splitlines()
    for q in ('14', '24'):
        hashes = [r.split()[4] for r in result if r.startswith(('pg0 ' + q, 'pg15 ' + q))]
        assert len(hashes) == 2 and hashes[0] == hashes[1]
    fallback = archive.read('fallback.log').decode().splitlines()
    assert len(fallback) == 9 and all(r.endswith('2d005d931fcfe74311b556f35dd4b7f69b07cd530d70647617bdedebb4d988d0')
                                      for r in fallback)


def suites():
    for filename, marker in [('regress.out', 'All 17 tests passed'),
                             ('isolation.out', 'All 5 tests passed'),
                             ('release/core-fixed.log', 'All 52 tests passed'),
                             ('release/core-fixed.log', '12 metamorphic cases passed'),
                             ('release/pack.log', 'All 16 tests passed')]:
        assert marker in archive.read(filename).decode()
    assert archive.read('preload0.log') == archive.read('suite.out')
    assert archive.read('suite.out').count(b'not ok') == 10
    print('Identical list of 10 failures with Parquet preloaded')
    manifest = {(r['suite'], r['mode'], int(r['round'])): r for r in rows('release/manifest')}
    for suite in ('postgres', 'postgis'):
        for mode in ('off', 'auto', 'force'):
            n = 8 if suite == 'postgres' else 1 if mode == 'off' else 6
            table = 'pg' if suite == 'postgres' else mode
            pairs = defaultdict(dict)
            for r in rows('release/' + table):
                if r['mode'] == mode:
                    pairs[int(r['round'])][int(r['server'][1:])] = r
            assert len(pairs) == n + 1
            for i in range(n + 1):
                a, b = pairs[i][0], pairs[i][1]
                assert a['tests'] == b['tests'] == ('243' if suite == 'postgres' else '139')
                assert a['failed'] == b['failed']
                if mode == 'off':
                    assert a['failed'] == '0'
                if suite == 'postgres':
                    assert a['failures'] == b['failures']
                else:
                    assert a['output_sha256'] == b['output_sha256']
                check = manifest[suite, mode, i]
                assert int(check['files']) == (243 if suite == 'postgres' else 137)
                assert len(check['matching_sha256']) == 64
            print(suite, mode, 'upstream differences', a['failed'])
            for field in (['wall_s'] if suite == 'postgres' else ['wall_s', 'active_ms']):
                samples = [tuple(float(pairs[i][j][field]) for j in (0, 1)) for i in range(1, n+1)]
                print(field, summarize(samples))
                if suite == 'postgis' and mode != 'off':
                    fresh = defaultdict(dict)
                    for r in rows('fresh/' + mode):
                        fresh[int(r['round'])][int(r['server'][1:])] = r
                    assert len(fresh) == 6
                    digests = list(rows('fresh/manifest'))
                    for i in range(6):
                        a, b = fresh[i][0], fresh[i][1]
                        assert a['output_sha256'] == b['output_sha256']
                        assert a['failed'] == b['failed'] == pairs[0][0]['failed']
                        assert any(r['mode'] == mode and int(r['round']) == i and
                                   r['files'] == '137' for r in digests)
                    second = [tuple(float(fresh[i][j][field]) for j in (0, 1)) for i in range(1, 6)]
                    print('fresh', field, summarize(second))
                    print('pooled', field, summarize(samples + second))


def worker_pools():
    # Baseline is 0/16 and candidate is 15/17. Pair file names encode order.
    hashes = {}
    for line in archive.read('pools/hash.txt').decode().splitlines():
        checksum, path = line.split()
        hashes[path] = checksum
    for original, replica in [('p0','p16'), ('p15','p17')]:
        for lib in ('vexec', 'vexec_parquet'):
            suffix = f'/lib/postgresql/{lib}.so'
            assert hashes[original+suffix] == hashes[replica+suffix]
    data = defaultdict(list)
    for path in sorted(archive.namelist()):
        if not path.startswith('pools/pool-') or not path.endswith('.csv'):
            continue
        _, _, left, right = path[:-4].split('-')
        reverse = ((left in ('15', '17') and right in ('0', '16')) or
                   (left, right) in (('16', '0'), ('17', '15')))
        key = ('A/A' if {left, right} == {'0', '16'} else
               'B/B' if {left, right} == {'15', '17'} else 'A/B')
        by_query = defaultdict(dict)
        for r in rows(path[:-4]):
            i = int(r['round'])
            if i >= 0:
                by_query[r['case'], i][int(r['arm']) ^ reverse] = float(r['exec_ms'])
        for (q, i), pair in by_query.items():
            data[key, q].append((pair[0], pair[1]))
    assert len(data) == 6
    for (key, q), d in sorted(data.items()):
        assert len(d) == 61 * (8 if key == 'A/B' else 4)
        lo, hi = interval(d)
        print(key, 'Q'+q, summarize(d), f'95% [{100*(lo-1):+.2f}%, {100*(hi-1):+.2f}%]')


def repeated_gis():
    for name, left, right, n in [('control', 'w0', 'z0', 4), ('force', 'z0', 'z1', 6)]:
        d = defaultdict(dict)
        for row in rows('repeated/' + name):
            d[int(row['round'])][row['server']] = row
        assert len(d) == n+1
        digests = [r for r in rows('repeated/manifest') if r['mode'] == name]
        assert len(digests) == n+1 and all(r['files'] == '137' for r in digests)
        for i in range(n+1):
            assert d[i][left]['output_sha256'] == d[i][right]['output_sha256']
        for field in ['wall_s', 'active_ms']:
            ratios = [(float(d[i][left][field]), float(d[i][right][field])) for i in range(1, n+1)]
            print('PostGIS', name, field, summarize(ratios))


if __name__ == '__main__':
    with ZipFile(Path(__file__).with_name('measurements.zip')) as archive:
        queries()
        worker_pools()
        suites()
        repeated_gis()
