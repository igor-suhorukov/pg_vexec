# SPDX-License-Identifier: Apache-2.0
"""Validate coverage and summarize saved measurements without a database."""
import csv
from collections import defaultdict
from pathlib import Path
from statistics import median

ROOT = Path(__file__).parent


def rows(file):
    with (ROOT / file).open() as f:
        return list(csv.DictReader(f))


def grouped(file, keys, warmup=-1):
    groups = defaultdict(list)
    for row in rows(file):
        if int(row.get('round', row.get('pair'))) != warmup:
            groups[tuple(row[k] for k in keys.split())].append(row)
    return groups


def ms(pairs, a, b):
    return median(float(r[a]) for r in pairs), median(float(r[b]) for r in pairs)


def pct(a, b):
    return round(100 * (b / a - 1), 2)


click = grouped('clickbench.csv', 'run mode query')
answers = {(r['run'], r['mode'], r['query']) for r in rows('click-answers.csv')}
assert answers == set(click)
for mode in ['auto', 'force']:
    cases = [click['budget-click', mode, f'{i:02}'] for i in range(1, 44)]
    assert all(len(r) == 5 for r in cases)
    a, b = map(sum, zip(*(ms(r, 'before_ms', 'after_ms') for r in cases)))
    print(mode, round(a, 3), round(b, 3), pct(a, b))
    for index, pairs in enumerate(cases, 1):
        q = f'{index:02}'
        a, b = ms(pairs, 'before_ms', 'after_ms')
        follow = click.get(('extra', mode, q))
        if a > 1 and b > 1.05 * a:
            assert follow and len(follow) == 21, (mode, q, "missing repeat")
        assert all(r['plan_equal'] == 'True' for r in pairs + (follow or []))
        measured = follow or pairs
        a, b = ms(measured, 'before_ms', 'after_ms')
        baseline = [float(r['before_ms']) for r in measured]
        if b - a > max(10, max(baseline) - min(baseline)):
            raise ValueError((mode, q, 'slower than baseline spread and 10 ms'))
    for (run, m, q), pairs in click.items():
        if m != mode or run not in ('budget-click', 'extra'):
            continue
        a, b = ms(pairs, 'before_ms', 'after_ms')
        if run == 'extra' or abs(b - a) > 10:
            print(' ', run, q, len(pairs), a, b, pct(a, b))

for name, keys in [('shared.csv', 'case'), ('scale-first.csv', 'query workers_requested work_mem_mb'),
                   ('scale.csv', 'query workers_requested work_mem_mb')]:
    if (ROOT / name).exists():
        for group, pairs in grouped(name, keys).items():
            a, b = ms(pairs, 'off', 'on')
            print(name, *group, a, b, pct(a, b))

for name in ['approx-small.csv', 'approx-mid.csv', 'approx.csv']:
    for group, pairs in grouped(name, 'case').items():
        a, b = ms(pairs, 'exact_ms', 'approx_ms')
        print(name, *group, a, b, pct(a, b), 'median hits',
              median(int(r['hits']) for r in pairs), 'merged', pairs[0]['merged_hits'])

if (ROOT / 'suites.csv').exists():
    tests = grouped('suites.csv', 'suite mode', warmup=0)
    assert len(tests) == 8
    for key, pairs in tests.items():
        assert len(pairs) == (4 if key[0].endswith('_repeat') else 3)
        assert all(r['before_failed'] == r['after_failed'] and r['plan_only'] == '0' for r in pairs)
        ratios = [float(r['after_s']) / float(r['before_s']) for r in pairs]
        print(*key, pct(1, median(ratios)), 'baseline failures', pairs[0]['before_failed'])
    for suite, mode in [('pg', 'auto'), ('postgis', 'off')]:
        pooled = tests[suite, mode] + tests[suite + '_repeat', mode]
        ratios = [float(r['after_s']) / float(r['before_s']) for r in pooled]
        print(suite, mode, 'pooled', pct(1, median(ratios)))
