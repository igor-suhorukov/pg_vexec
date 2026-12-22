# SPDX-License-Identifier: Apache-2.0
"""Verify the records and report medians with the baseline first."""
import csv
import io
import json
from collections import defaultdict
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def rows(name):
    return list(csv.DictReader(io.StringIO(data.read(name + '.csv').decode())))


def report(name, values):
    a, b = values
    print(f'{name:33} {a:10.3f} {b:10.3f}  {100 * (b / a - 1):+7.2f}%  {a/b:6.2f}x')


def paired(records, field, arms, n, server='server', warmup=0):
    series = {(int(r['round']), r[server]): float(r[field]) for r in records}
    assert len(series) == len(records) == 2 * (n + 1)
    return [median(series[i, arm] for i in range(warmup + 1, warmup + n + 1)) for arm in arms]


def routes():
    stages = dict(tree=3, search=3, ties=3, checked=3, crossing=3, deeper=3,
                  stage4=3, normal=3, final14=5, final13=3, short=101, dense=21, low=3)
    answers = {}
    for stage in list(stages) + ['exhaustive', 'native']:
        prefix = stage + '/'
        queries = {name[len(prefix):-11] for name in data.namelist()
                   if name.startswith(prefix) and name.endswith('-before.out')}
        assert queries, stage
        times = rows(prefix + 'times')
        n = stages.get(stage, 0)
        assert len(times) == len(queries) * n * 2
        for q in sorted(queries):
            key = prefix + q
            ref = data.read(key + '-before.out')
            assert ref and ref == data.read(key + '-after.out'), key
            assert answers.setdefault(q, ref) == ref, key
            if not n:
                print(f'{key:33} {len(ref.splitlines())} matching rows')
                continue
            medians = []
            for arm in ['before', 'after']:
                values = {int(r['iteration']): float(r['ms']) for r in times
                          if r['query'] == q and r['mode'] == arm}
                assert set(values) == set(range(n))
                plan = json.loads(data.read(f'{key}-{arm}.json'))
                assert plan['Execution Time'] == values[0]
                medians.append(median(values.values()))
            report(key, medians)
    for q, n in [('positive_all', 936), ('ais_each', 45), ('external', 120), ('q5', 3)]:
        assert len(answers[q].splitlines()) == n
    final = {r['query']: r for r in rows('final14/times') if r['mode'] == 'after'}
    assert int(final['q5']['Route Ties Excluded']) == 180
    assert int(final['q5']['Route Full Distances']) == 5
    assert int(final['ais_long']['Route Crossings']) == 9
    assert data.read('edge-final.log').splitlines() == [b'm13 OK', b'm14 OK']
    assert b'All 61 tests passed' in data.read('vexec-check.log')
    assert b'All 16 tests passed' in data.read('vexec_postgis-check.log')


def regression():
    root = 'opt/guards/'
    libraries = [line.split()[0] for line in
                 data.read(root + 'released/libraries.sha256').decode().splitlines()]
    for label, n, modes in [('released', 3, ('off', 'auto', 'force')), ('same', 8, ('auto',)),
                            ('single', 12, ('auto',))]:
        where = root + label + '/'
        manifest = rows(where + 'pg-manifest')
        assert len(manifest) == len(modes) * (n+1)
        assert all(r['exact'] == r['files'] == '243' for r in manifest)
        for mode in modes:
            series = [r for r in rows(where + 'pg') if r['mode'] == mode]
            if label in ('same', 'single'):
                assert all(r['library_sha256'] == libraries[int(r['server'][1])] for r in series)
            assert all(int(r['tests']) == 243 for r in series)
            assert len({r['failures'] for r in series}) == 1
            report(f'PG {label} {mode} seconds', paired(series, 'wall_s', ['p0', 'p1'], n))
    for label, n, modes in [('released', 3, ('off', 'auto', 'force')), ('quiet', 6, ('auto',))]:
        where = root + label + '/'
        manifest = rows(where + 'gis-manifest')
        assert len(manifest) == len(modes) * (n+1)
        assert all(r['files'] == '137' for r in manifest)
        for mode in modes:
            series = rows(where + 'gis-' + mode)
            assert all(r['tests'] == '139' and r['skipped'] == '0' for r in series)
            assert len({(r['failed'], r['output_sha256']) for r in series}) == 1
            report(f'PostGIS {label} {mode}', paired(series, 'active_ms', ['r0', 'r1'], n))


def sweeps(sample, mode, passes):
    totals = defaultdict(float)
    counts = defaultdict(set)
    for r in rows(f'{sample}-sweep-{mode}'):
        key = int(r['round']), r['arm']
        counts[key].add(r['query'])
        totals[key] += float(r['execution_ms'])
    assert len(totals) == 2 * (passes + 1)
    assert all(len(group) == 43 for group in counts.values())
    report(f'{sample} {mode} whole passes',
           [median(totals[i, a] for i in range(passes)) for a in '01'])
    ratios = [totals[i, '1'] / totals[i, '0'] for i in range(passes)]
    print(f'    median paired change {100 * (median(ratios)-1):+.2f}%')


def clickbench():
    assert data.read('click-rows.txt').splitlines() == [b'10000000'] * 2
    for mode in ['auto', 'force']:
        trials = defaultdict(list)
        for sample, n, passes in [('last', 3, 7), ('cross', 5, 5)]:
            path = 'opt/guards/' + sample + '-' + mode
            answers = rows(path + '-answers')
            assert len(answers) == 43
            assert all(r['baseline_sha256'] == r['candidate_sha256'] for r in answers)
            groups = defaultdict(list)
            for r in rows(path):
                groups[r['query']].append(r)
            assert len(groups) == 43
            values = []
            for q, group in groups.items():
                assert len({r['plan'] for r in group}) == 1
                medians = paired(group, 'execution_ms', ['0', '1'], n, 'arm', -1)
                trials[q].append(medians[1] - medians[0])
                values.append(medians)
            report(f'{sample} {mode} sum of medians', list(map(sum, zip(*values))))
            sweeps(sample, mode, passes)
        sweeps('follow', mode, 16)
        selected = {q for q, delta in trials.items() if min(delta) > 0 and sum(delta) >= 2}
        if selected:
            path = 'opt/guards/targeted-' + mode
            answers = rows(path + '-answers')
            assert {r['query'] for r in answers} == selected
            assert all(r['baseline_sha256'] == r['candidate_sha256'] for r in answers)
            records = rows(path)
            for q in sorted(selected):
                group = [r for r in records if r['query'] == q]
                assert len({r['plan'] for r in group}) == 1
                report(f'recheck {mode} Q{q}', paired(group, 'execution_ms', ['0', '1'], 20, 'arm', -1))


def restarts():
    # First and last run use the original directories. The middle two swap.
    totals = defaultdict(lambda: [[], []])
    for sample in range(4):
        path = 'opt/guards/check-' + str(sample)
        answers = rows(path + '-answers')
        assert {r['query'] for r in answers} == {'06', '28', '36'}
        assert all(r['baseline_sha256'] == r['candidate_sha256'] for r in answers)
        records = rows(path)
        for q in ('06', '28', '36'):
            group = [r for r in records if r['query'] == q]
            assert len({r['plan'] for r in group}) == 1
            paired(group, 'execution_ms', ['0', '1'], 40, 'arm', -1)
            for r in group:
                if int(r['round']) >= 0:
                    totals[q][int(r['arm'])].append(float(r['execution_ms']))
    for q, (before, after) in totals.items():
        report(f'160 pairs FORCE Q{q}', [median(before), median(after)])
        ratios = [b/a for a, b in zip(before, after)]
        print(f'    median paired change {100 * (median(ratios)-1):+.2f}%')


if __name__ == '__main__':
    with ZipFile(Path(__file__).with_name('measurements.zip')) as data:
        routes()
        regression()
        clickbench()
        restarts()
