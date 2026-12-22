# SPDX-License-Identifier: Apache-2.0
"""Validate the paired runs and recalculate medians. Python standard library."""
import csv
import json
from collections import defaultdict
from math import comb
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def read(name):
    return data.read(name).decode()


def rows(name):
    return list(csv.DictReader(read(name + '.csv').splitlines()))


def pairs(name, key='query', trial='round', arm='arm'):
    cells = defaultdict(dict)
    for row in rows(name):
        cell = cells[row[key], int(row[trial])]
        side = int(row[arm][-1])
        assert side not in cell
        cell[side] = row
    assert all(set(c) == {0, 1} for c in cells.values())
    return {k: (c[0], c[1]) for k, c in cells.items()}


def report(label, times):
    a, b = (median(series) for series in zip(*times))
    changes = [100 * (y / x - 1) for x, y in times]
    print(f'{label:30} {len(times):3} {a:10.3f} {b:10.3f} {100*(b/a-1):+7.2f}% '
          f'{median(changes):+7.2f}% {sum(d < 0 for d in changes):3} wins')


def spatial():
    tests = {'parallel': (7, 'both county year broad'), 'serial': (5, 'both'),
             'forced': (5, 'both'), 'force8': (7, 'both broad'),
             'joins': (5, 'n32 n33 n64'), 'radius': (5, 'near near_date all_near'),
             'rforce': (5, 'near'), 'ranges': (7, 'cover full'),
             'probe': (5, 'dated1 dated8 dated33'), 'final': (5, 'both near'),
             'explain': (5, 'both cover'), 'trees': (5, 'n33 dated1'),
             'wide': (17, 'broad'), 'small': (13, 'n32'),
             'combined': (5, 'time_input random_input random_auto s3')}
    for tag, (n, cases) in tests.items():
        cells = pairs(tag, 'case', 'trial')
        assert set(cells) == {(q, i) for q in cases.split() for i in range(-1, n)}
        for (q, i), (a, b) in cells.items():
            assert a['result_sha256'] == b['result_sha256']
            assert a['workers'] == b['workers']
        for q in cases.split():
            report(tag + ' ' + q, [[float(r['ms']) for r in cells[q, i]] for i in range(n)])
    assert len({r['result_sha256'] for r in rows('combined')}) == 1
    assert '"Spatial Units Awaiting Validation": 63' in read('first-s3-1.json')
    assert '"Spatial Units Skipped": 61' in read('combined-s3-1.json')
    assert read('final-both.txt').splitlines()[-1] == '81'
    assert read('final-near.txt').splitlines()[-1] == '210'
    assert sum(int(r.split('|')[1]) for r in read('joins-n64.txt').splitlines()[1:]) == 252
    assert read('sample-0.txt') == read('sample-1.txt')
    sample = list(csv.reader(read('sample-1.txt').splitlines(), delimiter='|'))
    assert len(sample) == 12 and all(a == b for _, _, a, b in sample)
    for arm, units in enumerate([92, 3]):
        assert 'units_read|' + str(units) in read(f'telemetry-{arm}.log')
    for plan, checks in [('final-both', {'Skipped': 90, 'Overlapping': 2}),
                         ('explain-both', {'Before Parameter': 1, 'Skipped': 89, 'Overlapping': 2}),
                         ('trees-n33', {'Skipped': 57, 'Overlapping': 35})]:
        text = read(plan + '-1.json')
        for k, v in checks.items():
            assert f'"Spatial Units {k}": {v}' in text
    assert '"Spatial Covering Rows Excluded": 982935' in read('explain-cover-1.json')


def layouts():
    for line in read('layout.jsonl').splitlines():
        meta = json.loads(line)
        assert meta['rows'] == 524288 and meta['groups'] == 64
        if '_auto' in meta['file']:
            assert meta['order'] == min(meta['scores'], key=meta['scores'].get)
    for name, n in [('layout', 5), ('temporal', 11)]:
        cells = defaultdict(dict)
        answers = defaultdict(set)
        for row in rows(name):
            answers[row['case']].add(row['result'])
            if int(row['trial']) >= 0:
                cells[row['case'], row['layout']][int(row['trial'])] = float(row['ms'])
        assert all(len(v) == 1 for v in answers.values())
        assert len(cells) == (32 if name == 'layout' else 2)
        for (case, layout), times in cells.items():
            if layout.endswith('_input'):
                alt = cells[case, layout.replace('_input', '_auto')]
                report(case + ' ' + layout, [(times[i], alt[i]) for i in range(n)])


def guards():
    for suite, count, field in [('pg', 243, 'wall_s'), ('gis', 137, 'active_ms')]:
        folder = 'opt/guards/guard/'
        manifests = rows(folder + suite + '-manifest')
        assert len(manifests) == 12
        assert all(int(r['files']) == count and int(r.get('exact', count)) == count for r in manifests)
        for mode in ('off', 'auto', 'force'):
            cells = pairs(folder + ('pg' if suite == 'pg' else 'gis-' + mode), 'mode', arm='server')
            times = []
            for i in range(4):
                a, b = cells[mode, i]
                for k in ['tests', 'failed', 'failures' if suite == 'pg' else 'output_sha256']:
                    assert a[k] == b[k]
                if i:
                    times.append([float(x[field]) * (1000 if suite == 'pg' else 1) for x in (a, b)])
            report(suite + ' ' + mode, times)
    for path, n in [('opt/ext/run.log', 61), ('pack.log', 16), ('pq-run.log', 23)]:
        assert f'All {n} tests passed' in read(path)
    assert '12 metamorphic cases passed' in read('verify.log')


def click(mode):
    totals = []
    keys = {f'{i:02d}' for i in range(1, 44)}
    series = [('matched', 3, 7), ('cross', 7, 9), ('focus', 31, 0),
              ('long', 101, 11 if mode == 'auto' else 21), ('short', 101, 0)]
    for tag, n, passes in series:
        prefix = 'opt/guards/' + tag + '-' + mode
        expected = keys if passes else set('09 14 18 19 22 25 26 30 33'.split())
        if tag == 'long':
            expected = {'09', '25', '30'}
        elif tag == 'short':
            expected = set('01 02 09 18 26 30'.split())
        answers = rows(prefix + '-answers')
        assert {r['query'] for r in answers} == expected
        assert all(r['baseline_sha256'] == r['candidate_sha256'] for r in answers)
        samples = pairs(prefix)
        assert set(samples) == {(q, i) for q in expected for i in range(-1, n)}
        for a, b in samples.values():
            assert a['plan'] == b['plan']
            assert a['workers'] == b['workers'] == ('[16]' if 'Gather' in a['plan'] else '[]')
        if tag in ('focus', 'long', 'short'):
            for q in sorted(expected):
                report(tag + ' ' + mode + ' Q' + q,
                       [[float(r['execution_ms']) for r in samples[q, i]] for i in range(n)])
            if not passes:
                continue
        cells = pairs(tag + '-sweep-' + mode)
        assert set(cells) == {(q, i) for q in keys for i in range(-1, passes)}
        runs = [[sum(float(cells[q, i][j]['execution_ms']) for q in keys) for j in (0, 1)]
                for i in range(passes)]
        report(tag + ' ClickBench ' + mode, runs)
        totals.extend(runs)
    report('all ClickBench ' + mode, totals)
    changes = sorted(100 * (y / x - 1) for x, y in totals)
    n = len(changes)
    # Two-sided order statistic interval for the paired median.
    k = 0
    while sum(comb(n, i) for i in range(k + 1)) / 2**n <= 0.025:
        k += 1
    print(f'Paired median interval {changes[k]:+.2f}% to {changes[-k-1]:+.2f}%')
    counts = pairs('counts', 'case', 'trial')
    report('Q01 block ' + mode + ' (us/query)',
           [[float(r['us']) for r in counts[mode, i]] for i in range(31)])


with ZipFile(Path(__file__).with_name('measurements.zip')) as data:
    print('Medians in ms. Columns give pairs, baseline, candidate, relative and paired change, wins.')
    spatial()
    layouts()
    guards()
    for mode in ('auto', 'force'):
        click(mode)
