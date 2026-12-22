# SPDX-License-Identifier: Apache-2.0
"""Verify the paired records and print before, after and the ratio of medians."""
import csv
import hashlib
import io
import json
from collections import defaultdict
from pathlib import Path
from statistics import median
from zipfile import ZipFile


def rows(path):
    return list(csv.DictReader(io.StringIO(bundle.read(path + '.csv').decode())))


def report(title, pairs):
    a, b = map(median, zip(*pairs))
    print(f'{title:33s} {a:11.3f} {b:11.3f} {100 * (b / a - 1):+7.2f}%')


def paired(records, field, arms, count, server='server', warmup=0):
    seen = {}
    for r in records:
        k = int(r['round']), r[server]
        assert k not in seen
        seen[k] = float(r[field])
    assert len(seen) == (count + 1) * 2
    return [[seen[i, a] for a in arms] for i in range(warmup + 1, warmup + count + 1)]


def mobility():
    answers = {(r['stage'], r['db'], r['query']): r for r in rows('answers')}
    for db in ('m13', 'm14'):
        for query in ('motion', 'speed', 'twavg'):
            assert (answers['p4', db, query]['sha256'] ==
                    answers['p4vector', db, query]['sha256'])
    for stage in ['p0', 'p1', 'p1sub', 'p1full', 'p2', 'p3', 'p4', 'p4vector', 'array', 'ais']:
        groups = defaultdict(dict)
        for r in rows(stage):
            times = groups[r['db'], r['query']]
            k = int(r['round']), int(r['arm'])
            assert k not in times
            times[k] = float(r['execution_ms'])
        for (db, query), times in groups.items():
            name = f'{stage}-{db}-{query}'
            a = answers.pop((stage, db, query))
            if int(a['bytes']) < 50000:
                assert hashlib.sha256(bundle.read(name + '.out')).hexdigest() == a['sha256']
            for arm in range(2):
                plan = json.loads(bundle.read(f'{name}-{arm}.json'))
                assert plan['Execution Time'] == times[0, arm]
            n = len(times) // 2
            assert n > 0 and len(times) == 2 * n
            report(name, [(times[i, 0], times[i, 1]) for i in range(n)])
    assert not answers
    assert b'"Route Distances Pruned": 2682' in bundle.read('p1full-m14-q5-1.json')
    assert b'trip && p.period' in bundle.read('p2-m14-windows-1.json')
    assert b'"VecAgg"' in bundle.read('p4vector-m14-speed-1.json')
    assert b'All 61 tests passed' in bundle.read('vexec-check.log')
    assert b'All 16 tests passed' in bundle.read('vexec_postgis-check.log')
    image = defaultdict(list)
    for line in bundle.read('image-results.log').decode().splitlines():
        fields = line.split()
        if len(fields) == 2 and fields[1] in ['auto', 'off']:
            key, mode = fields
        if line.startswith('Execution Time'):
            image[key, mode].append(float(fields[2]))
    assert len(image) == 26 and all(len(a) == 2 for a in image.values())
    for key, mode in image:
        if mode == 'off':
            report('image ' + key, list(zip(image[key, 'off'], image[key, 'auto'])))


def regressions():
    libraries = [line.split()[0] for line in
                 bundle.read('opt/guards/final/libraries.sha256').decode().splitlines()]
    for sample, n, modes in [('final', 3, ['off', 'auto', 'force']),
                             ('isolated', 6, ['auto']), ('same', 8, ['auto'])]:
        directory = 'opt/guards/' + sample + '/'
        manifest = rows(directory + 'pg-manifest')
        assert len(manifest) == len(modes) * (n + 1)
        assert all(int(r['exact']) == 243 for r in manifest)
        for mode in modes:
            tests = [r for r in rows(directory + 'pg') if r['mode'] == mode]
            if sample == 'same':
                assert all(r['library_sha256'] == libraries[int(r['server'][1])] for r in tests)
            assert len({r['failures'] for r in tests}) == 1
            assert all(int(r['tests']) == 243 for r in tests)
            report(f'PostgreSQL {sample} {mode} (s)', paired(tests, 'wall_s', ['p0', 'p1'], n))
    for sample, n, modes in [('final', 3, ['off', 'auto', 'force']),
                             ('isolated', 4, ['off']), ('quiet', 5, ['off'])]:
        directory = 'opt/guards/' + sample + '/'
        manifest = rows(directory + 'gis-manifest')
        assert len(manifest) == len(modes) * (n + 1)
        assert all(int(r['files']) == 137 for r in manifest)
        for mode in modes:
            tests = rows(directory + 'gis-' + mode)
            assert all(int(r['tests']) == 139 for r in tests)
            assert len({(r['output_sha256'], r['failed']) for r in tests}) == 1
            report(f'PostGIS {sample} {mode}', paired(tests, 'active_ms', ['r0', 'r1'], n))


def clickbench():
    for mode in ['auto', 'force']:
        for sample, n, passes in [('last', 3, 7), ('cross', 5, 5)]:
            name = 'opt/guards/' + sample + '-' + mode
            answers = rows(name + '-answers')
            assert len(answers) == 43
            assert all(r['baseline_sha256'] == r['candidate_sha256'] for r in answers)
            by_query = defaultdict(list)
            for r in rows(name):
                by_query[r['query']].append(r)
            assert len(by_query) == 43
            sums = [0, 0]
            for records in by_query.values():
                assert len({r['plan'] for r in records}) == 1
                times = paired(records, 'execution_ms', ['0', '1'], n, 'arm', -1)
                for i, column in enumerate(zip(*times)):
                    sums[i] += median(column)
            report(f'ClickBench {sample} {mode} sum', [sums])
            totals = defaultdict(float)
            seen = set()
            for r in rows(sample + '-sweep-' + mode):
                key = int(r['round']), int(r['arm'])
                assert (key, r['query']) not in seen
                seen.add((key, r['query']))
                totals[key] += float(r['execution_ms'])
            assert len(seen) == 43 * 2 * (passes + 1)
            report(f'ClickBench {sample} {mode} pass',
                   [(totals[i, 0], totals[i, 1]) for i in range(passes)])
    answers = rows('opt/guards/follow-force-answers')
    assert len(answers) == 6
    assert all(r['baseline_sha256'] == r['candidate_sha256'] for r in answers)
    focus = rows('opt/guards/follow-force')
    for q in answers:
        subset = [r for r in focus if r['query'] == q['query']]
        report('ClickBench FORCE Q' + q['query'],
               paired(subset, 'execution_ms', ['0', '1'], 20, 'arm', -1))


with ZipFile(Path(__file__).with_name('measurements.zip')) as bundle:
    mobility()
    regressions()
    clickbench()
