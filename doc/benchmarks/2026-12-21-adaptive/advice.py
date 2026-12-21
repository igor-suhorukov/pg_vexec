# SPDX-License-Identifier: Apache-2.0
"""Replay the archived AUTO plans using psql against an empty database."""
import csv, io, json, subprocess, tarfile
from pathlib import Path
archive = Path(__file__).resolve().parent.parent / Path('2026-12-18-job-regression-fixes/03-off-auto-measurements.tar.gz')
out = io.StringIO()
out.write(r"""BEGIN;
CREATE EXTENSION vexec VERSION '1.6';
ALTER EXTENSION vexec UPDATE;
CREATE TEMP TABLE plans(q text, run int, plan jsonb);
COPY plans FROM STDIN CSV;
""")
writer = csv.writer(out, lineterminator='\n')
expected = []
def nodes(p):
    yield p
    for c in p.get('Plans', []):
        yield from nodes(c)

with tarfile.open(archive) as t:
    for member in t:
        name = Path(member.name)
        if '/plans/' not in member.name or '-auto-' not in name.name or name.suffix!='.json':
            continue
        q, _, run = name.stem.split('-')
        p = json.load(t.extractfile(member))
        writer.writerow([q, run, json.dumps(p)])
        ns = list(nodes(p['Plan']))
        if any(n['Node Type'].startswith('Gather') for n in ns):
            continue
        for n in ns:
            if n['Node Type']!='Nested Loop' or n['Join Type']!='Inner':
                continue
            outer, inner = n['Plans'][:2]
            if inner['Node Type'] not in ('Index Scan','Index Only Scan'):
                continue
            if outer['Actual Loops']==1 and outer['Actual Rows']>=max(65536,32*outer['Plan Rows']):
                expected.append((q,run,inner['Index Name'],int(outer['Actual Rows'])))
out.write(r"""\.
ANALYZE plans;
COPY (SELECT q,run,a.* FROM plans CROSS JOIN LATERAL vexec.join_advice(plan) a ORDER BY q,run,node_path)
TO STDOUT CSV HEADER;
""")
out.write('EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) SELECT count(*) FROM plans CROSS JOIN LATERAL vexec.join_advice(plan);\n'*8)
out.write("ROLLBACK;\n")
s = subprocess.run(['psql','-XqAt','-vON_ERROR_STOP=1'],input=out.getvalue(),text=True,capture_output=True)
if s.returncode: raise RuntimeError(s.stderr)
rows, delim, rest = s.stdout.partition('\n[\n')
Path('advice.csv').write_text(rows+'\n')
cases = list(csv.DictReader(io.StringIO(rows)))
assert sorted(expected)==sorted((r['q'],r['run'],r['index_name'],int(float(r['observed_rows']))) for r in cases)
times=[]
while rest:
    one,delim,rest = rest.partition('\n[\n')
    plan = json.loads('[\n'+one)[0]
    assert plan['Plan']['Plans'][0]['Plans'][0]['Actual Rows']==339
    times.append(plan['Execution Time'])
print(len(cases),len({r['q'] for r in cases}),len({(r['q'],r['run']) for r in cases}),times)
