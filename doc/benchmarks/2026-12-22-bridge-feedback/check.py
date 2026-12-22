# SPDX-License-Identifier: Apache-2.0
"""Verify the paired results and recalculate timings. Requires only Python 3."""
import csv
from collections import defaultdict
from io import TextIOWrapper
from math import comb
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def rows(name):
    with archive.open(name + '.csv') as f:
        return list(csv.DictReader(TextIOWrapper(f, encoding='utf-8')))


def report(label, pairs):
    a, b = map(median, zip(*pairs))
    changes = sorted(100 * (y / x - 1) for x, y in pairs)
    delta = median(changes)
    print(f'{label:28} {a:10.3f} {b:10.3f} {100*(b/a-1):+7.2f}%'
          f' paired {delta:+7.2f}%  wins {sum(y < x for x,y in pairs)}/{len(pairs)}')
    if label.startswith(('ClickBench passes', 'Long Q11 combined')):
        n = len(changes)
        tail = 0
        for j in range(n):
            tail += comb(n, j)
            if 40 * tail > 2**n:
                break
        print(f'  Sign interval for median paired change [{changes[j-1]:+.2f}%, {changes[-j]:+.2f}%]')
    return a, b


def group(records, label='query', arm='arm'):
    result = defaultdict(dict)
    for r in records:
        pair = result[r[label], int(r['round'])]
        i = int(r[arm][-1])
        assert i not in pair
        pair[i] = r
    assert all(set(p) == {0, 1} for p in result.values())
    return result


def compare(name, rounds=5, prepared=False):
    cold = set()
    times = defaultdict(list)
    for (q, i), pair in group(rows(name), 'label' if prepared else 'query').items():
        a, b = pair[0], pair[1]
        if not prepared:
            assert a['answer'] == b['answer'] and len(a['answer']) == 64
        if i == -1:
            cold.add(q)
            if name in ('final-job', 'prefix'):
                assert a['shape'] == b['shape']
        else:
            times[q].append((float(a['ms']), float(b['ms'])))
            if name == 'slice-after':
                assert int(a['searches']) == 80000
                assert int(b['searches']) == (int(q) if int(q) <= 64000 else 80000)
            if name == 'prep-final':
                expected = {'hot': (80000, 4000), 'empty': (80000, 4000),
                            'rare': (20, 20), 'null': (0, 0), 'generic': (80000, 80000)}
                assert (int(a['searches']), int(b['searches'])) == expected[q]
    if name == 'final-job':
        assert len(cold) == 113
        assert set(times) == {'17' + suffix for suffix in 'abcdef'} <= cold
        print('JOB answers checked', len(cold))
    totals = [0, 0]
    for q, pairs in times.items():
        assert len(pairs) == rounds
        a, b = report(name + ' ' + q, pairs)
        totals[0] += a
        totals[1] += b
    if name in ('final-job', 'prefix'):
        a, b = totals
        print(f'  sum of medians for {len(times)} timed queries {a:.3f} {b:.3f} {100*(b/a-1):+.2f}%')


def lifetime():
    samples = defaultdict(dict)
    for row in rows('lifetime'):
        key = row['query'], int(row['round']), int(row['step'])
        samples[key][int(row['arm'])] = float(row['ms'])
    for name in ('frequent', 'near-unique', 'rare'):
        for label, steps in [('first', [1]), ('trial', [2]), ('reuse', range(3, 10)),
                             ('expired', [10]), ('next trial', [11]), ('total', range(1, 12))]:
            pairs = [tuple(sum(samples[name, i, s][a] for s in steps) for a in (0, 1))
                     for i in range(5)]
            report(name + ' ' + label, pairs)


def narrow():
    combined = defaultdict(list)
    for placement in ('original', 'reverse'):
        for (pattern, i), pair in group(rows(placement + '-narrow')).items():
            assert pair[0]['shape'] == pair[1]['shape']
            assert all(r['searches'] == '0' for r in pair.values())
            if i >= 0:
                combined[pattern].append(tuple(float(pair[j]['ms']) for j in (0, 1)))
    assert len(combined) == 3
    for pattern, pairs in combined.items():
        assert len(pairs) == 10
        report('Narrow ' + pattern, pairs)


def suite(folder, suite_name, mode):
    base = f'opt/guards/{folder}/'
    name = 'pg' if suite_name == 'pg' else 'gis-' + mode
    metric = 'wall_s' if suite_name == 'pg' else 'active_ms'
    pairs = []
    for (m, i), pair in group(rows(base + name), 'mode', 'server').items():
        if m != mode:
            continue
        # The extra OFF run used the baseline library on socket r1.
        a, b = (pair[1], pair[0]) if folder == 'placement' else (pair[0], pair[1])
        for key in ('tests', 'failed', 'failures', 'output_sha256', 'skipped'):
            assert a.get(key) == b.get(key), (folder, name, key, m, i)
        assert int(a['tests']) == (243 if name == 'pg' else 139)
        if i > 0:
            pairs.append((float(a[metric]), float(b[metric])))
    manifest = [r for r in rows(base + suite_name + '-manifest') if r['mode'] == mode]
    assert {int(r['round']) for r in manifest} == set(range(len(pairs)+1))
    for r in manifest:
        if name == 'pg':
            assert r['files'] == r['exact'] == '243'
        else:
            assert r['files'] == '137' and len(r['sha256']) == 64
    assert len(pairs) == (3 if folder == 'guard' else 5)
    report(folder + ' ' + name + ' ' + mode, pairs)
    return pairs


def click(mode):
    label = 'opt/guards/last-' + mode
    answers = rows(label + '-answers')
    assert len(answers) == 43 and all(r['baseline_sha256'] == r['candidate_sha256'] for r in answers)
    keys = {r['query'] for r in answers}
    queries = defaultdict(list)
    for (q, i), pair in group(rows(label)).items():
        assert pair[0]['plan'] == pair[1]['plan'], (mode, q, i)
        if i >= 0:
            queries[q].append(tuple(float(pair[j]['execution_ms']) for j in (0, 1)))
    assert len(queries) == 43 and set(queries) == keys
    assert all(len(p) == 3 for p in queries.values())
    a, b = [sum(median(x[j] for x in p) for p in queries.values()) for j in (0, 1)]
    print(f'ClickBench sum {mode:13} {a:10.3f} {b:10.3f} {100*(b/a-1):+7.2f}%')
    totals = []
    for name in ['last-sweep-' + mode, 'reverse-sweep-' + mode]:
        passes = defaultdict(dict)
        for (q, i), pair in group(rows(name)).items():
            assert all(r['projection'] == '0' for r in pair.values())
            passes[i][q] = tuple(float(pair[j]['execution_ms']) for j in (0, 1))
        assert set(passes) == set(range(-1, 7))
        for i, samples in passes.items():
            assert set(samples) == keys
            if i >= 0:
                totals.append(tuple(map(sum, zip(*samples.values()))))
        report(name, totals[-7:])
    report('ClickBench passes ' + mode, totals)
    focus = defaultdict(list)
    for placement in ('original', 'reverse'):
        followup = rows(f'opt/guards/{placement}-focus-{mode}')
        for (q, i), pair in group(followup).items():
            assert pair[0]['plan'] == pair[1]['plan']
            if i >= 0:
                focus[q].append(tuple(float(pair[j]['execution_ms']) for j in (0, 1)))
    assert len(focus) == 3
    for q, pairs in focus.items():
        assert len(pairs) == 22
        report('Follow-up ' + mode + ' Q' + q, pairs)


def long_q11():
    combined = []
    for placement in ('reverse', 'original'):
        pairs = []
        for (q, i), pair in group(rows(f'opt/guards/{placement}-q11')).items():
            assert q == '11' and pair[0]['plan'] == pair[1]['plan']
            if i >= 0:
                pairs.append(tuple(float(pair[j]['execution_ms']) for j in (0, 1)))
        assert len(pairs) == 101
        report('Long Q11 ' + placement, pairs)
        combined.extend(pairs)
    report('Long Q11 combined', combined)


with ZipFile(Path(__file__).with_name('measurements.zip')) as archive:
    assert b'All 61 tests passed' in archive.read('opt/guard-core/run.log')
    assert b'All 12 tests passed' in archive.read('pq-run.log')
    assert archive.read('replace-final.log').strip().endswith(b'OK')
    assert archive.read('access.log').strip().endswith(b'DO\nROLLBACK')
    assert (archive.read('opt/guards/guard/libraries.sha256') ==
            archive.read('opt/guards/repeat/libraries.sha256'))
    for label in ('negative-before', 'negative-after', 'second', 'third', 'slice-repeat',
                  'slice-after', 'syn-final'):
        compare(label)
    for label in ('prep-before', 'prep-final'):
        compare(label, prepared=True)
    compare('explicit-job', 3)
    lifetime()
    for mode in ('off', 'auto', 'force'):
        for suite_name in ('pg', 'gis'):
            first = suite('guard', suite_name, mode)
            second = suite('repeat', suite_name, mode)
            report('Combined ' + suite_name + ' ' + mode, first + second)
            if suite_name == 'gis' and mode == 'off':
                extra = suite('placement', suite_name, mode)
                report('All PostGIS OFF', first + second + extra)
    for mode in ('auto', 'force'):
        click(mode)
    long_q11()
    compare('final-job', 3)
    compare('prefix', 3)
    narrow()
