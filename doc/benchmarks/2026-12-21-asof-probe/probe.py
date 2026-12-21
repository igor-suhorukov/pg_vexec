#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extend the ASOF build benchmark with irregular time series and sparse keys."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / '2026-12-21-asof-build'))
import build

# Derive unique quote times from the sequence number. The probes sample
# the time domain, including intervals with no new quotes.
BURSTS = ('i*100::bigint', 'i*100::bigint+((i-1)/1000)*400000')
CURVE = ('i*4000::bigint', 'i::bigint*i')
TIMES = {
    'outliers': ('i', 'CASE WHEN i<=128 THEN i-1000000000000000 '
                      'WHEN i>19872 THEN i+1000000000000000 ELSE i*5 END'),
    'jitter': ('i*100::bigint', 'i*500::bigint+(hashint4(i)&255)'),
    'bursts': BURSTS,
    'curve': CURVE,
    'gap': ('i*10::bigint', 'CASE WHEN i<=10000 THEN i ELSE i+980000 END'),
    'wide_bursts': BURSTS,
    'one_curve': CURVE,
    'irregular': ('i*100000::bigint', '(hashint4(i)::bigint & 262143)*38147+i'),
}
cases = build.CASES
for name in TIMES:
    cases[name] = cases['shuffled']
cases['wide_bursts'] = cases['wide']
cases['one_curve'] = cases['one_random']
cases['random_keys'] = (*cases['shuffled'][:6], '(hashint4(i)&127)', 'i')
cases['wide_gaps'] = (*cases['wide'][:6], 'hashint4(2*k)', 'i')

# Move every nth trade to a different position, or change order halfway.
for freq in (2, 3, 5, 10):
    order = f'CASE WHEN i%{freq}=0 THEN (hashint4(i)&131071)%100000 ELSE i END, i'
    cases[f'jump{freq}'] = (*cases['time'][:3], order, *cases['time'][4:])
for name, test in [('late', 'i>50000'), ('early', 'i<=50000')]:
    order = f'i>50000, CASE WHEN {test} THEN hashint4(i) ELSE i END'
    cases[name] = (*cases['time'][:3], order, *cases['time'][4:])
cases['little'] = (*cases['shuffled'][:4], 512, *cases['shuffled'][5:])
cases['small_runs'] = (*cases['many_keys'][:3], 'hashint4(i)', *cases['many_keys'][4:])
for keys in (512, 4096, 8000, 16000, 20000):
    cases[f'ids{keys}'] = (*cases['wide'][:2], keys, *cases['wide'][3:])


def prepare(name, storage):
    return build.setup(name, storage, *TIMES.get(name, ()))


if __name__ == '__main__':
    build.main(prepare)
