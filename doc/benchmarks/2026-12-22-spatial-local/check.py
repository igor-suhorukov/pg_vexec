# SPDX-License-Identifier: Apache-2.0
"""Check results and recompute timing comparisons using the standard library."""
import csv
import json
import math
from collections import defaultdict
from io import TextIOWrapper
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def records(name):
    with archive.open(name + '.csv') as stream:
        return list(csv.DictReader(TextIOWrapper(stream, encoding='utf-8')))


def report(label, pairs):
    a, b = map(median, zip(*pairs))
    change = median(100 * (y / x - 1) for x, y in pairs)
    print(f'{label:26s} {a:10.3f} {b:10.3f} {100*(b/a-1):+7.2f}%  '
          f'{change:+7.2f}%  {sum(y < x for x, y in pairs)}/{len(pairs)}')


def group(rows, key='query', server='arm', other=1):
    cells = defaultdict(dict)
    for row in rows:
        cell = cells[row[key], int(row['round'])]
        arm = int(row[server][-1])
        assert arm not in cell
        cell[arm] = row
    assert all(set(c) == {0, other} for c in cells.values())
    return {k: (c[0], c[other]) for k, c in cells.items()}


def spatial(name, queries, n):
    pairs = group(records(name))
    assert set(pairs) == {(q, r) for q in queries for r in range(-1, n)}
    for (q, r), (a, b) in pairs.items():
        assert a['rows'] == b['rows'] and a['digest'] == b['digest']
        if name == 'default-serial':
            assert b['plan'].count('SpatialBoxJoin') == 2
    for q in queries:
        report(f'{name} {q}', [tuple(float(x['ms']) for x in pairs[q, r]) for r in range(n)])


def guard(name, arm, n):
    prefix = 'opt/guards/' + name + '/'
    modes = ('off', 'auto', 'force')
    pg = group(records(prefix + 'pg'), 'mode', 'server', arm)
    suites = [('pg', 243)]
    if name != 'isolated':
        suites.append(('gis', 137))
    for suite, count in suites:
        manifest = records(prefix + suite + '-manifest')
        assert len(manifest) == len(modes) * (n + 1)
        assert all(int(m['files']) == count for m in manifest)
        if suite == 'pg':
            assert all(int(m['exact']) == count for m in manifest)
        for mode in modes:
            if suite == 'pg':
                data, field, scale = pg, 'wall_s', 1000
            else:
                data = group(records(prefix + 'gis-' + mode), 'mode', 'server', arm)
                field, scale = 'active_ms', 1
            times = []
            for r in range(n + 1):
                a, b = data[mode, r]
                assert a['tests'] == b['tests'] and a['failed'] == b['failed']
                if suite == 'pg':
                    assert a['failures'] == b['failures']
                else:
                    assert a['output_sha256'] == b['output_sha256']
                    assert a['skipped'] == b['skipped'] == '0'
                if r:
                    times.append((float(a[field]) * scale, float(b[field]) * scale))
            report(f'{name} {suite} {mode}', times)


def click(label, mode):
    all_keys = {f'{i:02d}' for i in range(1, 44)}
    keys, rounds, passes = all_keys, 3, 7
    if label == 'cross':
        keys = set('09 12 13 14 15 18 31 40'.split())
        rounds, passes = 11, 5
    elif label == 'focus':
        keys, rounds, passes = set('09 13 18 31'.split()), 31, 0
    elif label == 'long':
        keys, rounds, passes = {'18', '31'}, 101, 0
    answers = records(f'opt/guards/{label}-{mode}-answers')
    assert len(answers) == len(keys) and {r['query'] for r in answers} == keys
    assert all(r['baseline_sha256'] == r['candidate_sha256'] for r in answers)
    samples = group(records(f'opt/guards/{label}-{mode}'))
    assert set(samples) == {(q, i) for q in keys for i in range(-1, rounds)}
    assert all(a['plan'] == b['plan'] and a['workers'] == b['workers'] for a, b in samples.values())
    assert all(a['workers'] == ('[16]' if 'Gather' in a['plan'] else '[]') for a, _ in samples.values())
    by_query = {q: [[float(x['execution_ms']) for x in samples[q, i]]
                    for i in range(rounds)] for q in sorted(keys)}
    if label in ('cross', 'focus', 'long'):
        for q, times in by_query.items():
            report(f'{label} {mode} Q{q}', times)
        if not passes:
            return
    else:
        print(label, mode, 'sum of per-query medians',
              *(round(sum(median(t[j] for t in q) for q in by_query.values()), 3) for j in (0, 1)))
    sweeps = group(records(f'{label}-sweep-{mode}'))
    assert set(sweeps) == {(q, i) for q in all_keys for i in range(-1, passes)}
    totals = [[sum(float(sweeps[q, i][j]['execution_ms']) for q in all_keys) for j in (0, 1)]
              for i in range(passes)]
    report(f'{label} ClickBench {mode}', totals)
    return totals


with ZipFile(Path(__file__).with_name('measurements.zip')) as archive:
    print('All times in ms. Positive means slower. Columns show medians, change, paired change and wins.')
    spatial('first', ['left', 'spill', 'inner', 'region'], 3)
    spatial('filter', ['region'], 7)
    spatial('paired', ['region'], 7)
    spatial('final', ['left', 'spill', 'inner', 'region', 'world'], 5)
    spatial('sf', ['q2', 'q6', 'q10', 'q11'], 5)
    spatial('final-serial', ['q2'], 5)
    spatial('final-force', ['q2', 'world'], 7)
    spatial('default-serial', ['chain', 'spill'], 3)
    plan = json.loads(archive.read('paired-region-1.json'))
    assert '"Spatial Probe Units Skipped": 88' in json.dumps(plan)
    for path in ['direct10.csv', 'direct-final.csv']:
        expected, actual = [list(csv.reader(archive.read(p).decode().splitlines()))
                            for p in ['q10-reference.csv', path]]
        assert len(expected) == len(actual) == 100
        for x, y in zip(expected, actual):
            assert x[:3] == y[:3] and x[4] == y[4]
            assert math.isclose(float(x[3]), float(y[3]), rel_tol=1e-12)
    for path, count in [('opt/ext2/run.log', 61), ('chainpack.log', 16), ('pq-run.log', 23)]:
        assert f'All {count} tests passed' in archive.read(path).decode()
    assert '12 metamorphic cases passed' in archive.read('meta.log').decode()
    assert archive.read('integration-final.log').strip().endswith(b'ROLLBACK')
    guard('guard', 1, 3)
    guard('repeat', 2, 4)
    guard('isolated', 2, 3)
    for run in ('repeat', 'isolated'):
        assert archive.read('replay.sha256') in archive.read(f'opt/guards/{run}/libraries.sha256')
    for setting in ('auto', 'force'):
        click('last', setting)
        report(f'combined ClickBench {setting}', click('matched', setting) + click('cross', setting))
        click('focus', setting)
        click('long', setting)
    # The first final-build comparison mixed pools of different sizes.
    # Keep its evidence, never use those timings in the comparisons.
    for mode in ('auto', 'force'):
        invalid = group(records(f'opt/guards/verified-{mode}'))
        assert any(a['workers'] != b['workers'] for a, b in invalid.values())
