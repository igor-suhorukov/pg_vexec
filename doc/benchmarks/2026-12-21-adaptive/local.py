# SPDX-License-Identifier: Apache-2.0
"""Run one paired experiment against a local test backend with vexec preloaded."""
import csv
import json
import statistics
import subprocess
import sys

if len(sys.argv) != 3 or sys.argv[1] not in {"switch", "batch", "tree", "prepared", "split", "simd"}:
    sys.exit("Usage: local.py {switch,batch,tree,prepared,split,simd} OUTPUT.csv")

p = subprocess.Popen(['psql','-XqAt','-vON_ERROR_STOP=1'], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, text=True)
def sql(q):
    p.stdin.write(q.rstrip(';') + ';\n\\echo _done_\n')
    p.stdin.flush()
    lines = []
    for line in p.stdout:
        if line == '_done_\n':
            return ''.join(lines)
        lines.append(line)
    raise RuntimeError(q)

def nodes(n):
    yield n
    for child in n.get('Plans', []):
        yield from nodes(child)

def compare(label, q, settings, pairs=21 if sys.argv[1]=="batch" else 7):
    times = [[] for _ in settings]
    answers = []
    queries = q if isinstance(q, list) else [q.format(arm=i) for i in range(len(settings))]
    for arm,setup in enumerate(settings):
        sql(setup)
        answers.append(sql(queries[arm]))
    assert len(set(answers)) == 1, answers
    for r in range(-1, pairs):
        for arm in (range(len(settings)) if r%2 else reversed(range(len(settings)))):
            sql(settings[arm])
            plan = json.loads(sql('EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) ' + queries[arm]))[0]
            ns = list(nodes(plan['Plan']))
            a = next((x for x in ns if x.get('Custom Plan Provider')=='VecAdaptiveJoin'), {})
            elapsed = plan['Execution Time']
            writer.writerow([label, r, arm, elapsed, plan['Planning Time'],
                a.get('Index Probes'), a.get('Hash Matches'), a.get('Batch Reuses'),
                a.get('Strategy'), a.get('Build Abandoned'), a.get('SIMD Blocks')])
            if r>=0:
                times[arm].append(elapsed)
    print(label, [statistics.median(t) for t in times], answers[0].strip(), flush=True)

writer = csv.writer(open(sys.argv[2], 'w', buffering=1),lineterminator='\n')
writer.writerow('case round arm ms plan_ms probes hash_matches reused strategy abandoned simd'.split())
sql("""SET vexec.mode=off;
SET max_parallel_workers_per_gather=0;
SET work_mem='64MB';
CREATE TEMP TABLE dim AS SELECT i AS k, i AS needle FROM generate_series(1,20000)i;
CREATE TEMP TABLE links AS SELECT CASE WHEN i<=120000 THEN 1 ELSE i%19999+2 END AS k, i AS ref FROM generate_series(1,200000)i;
CREATE INDEX ON links(k);
CREATE TEMP TABLE facts AS SELECT i AS id,i AS v FROM generate_series(1,200000)i;
CREATE UNIQUE INDEX ON facts(id);
ANALYZE dim, links, facts;
SET vexec.mode=auto""")
join = 'SELECT sum(f.v) FROM dim d, links b, facts f WHERE d.k=b.k AND b.ref=f.id AND d.needle='
old = 'SET vexec.enable_adaptive_join=off'
new = 'SET vexec.enable_adaptive_join=on'
if sys.argv[1]=='switch':
    for key in ['1','2']:
        compare('key'+key,join+key,[old,new])
    sql("SET vexec.adaptive_join_memory='128kB'")
    compare('abandon', join+'1 AND f.v>5',[old,new])
if sys.argv[1]=='batch':
    sql(new)
    options = ['SET vexec.enable_batch_lookup=off','SET vexec.enable_batch_lookup=on']
    compare('distinct',join+'1',options)
    sql('UPDATE links SET ref=((ref-1)/512)*512+1+ref%16; ANALYZE links')
    compare('repeated',join+'1',options)
    sql('SET enable_memoize=off')
    compare('repeated_no_memo',join+'1',options)
if sys.argv[1]=='prepared':
    sql('SET plan_cache_mode=force_generic_plan')
    for i,setup in enumerate([old,new]):
        sql(setup)
        sql(f'PREPARE p{i}(int,int) AS '+join+'$1 AND f.v >= $2')
        sql(f'EXECUTE p{i}(2,1)')
    for key,bound in [(1,1),(2,1),(1,100000),(1,'NULL'),(2,1)]:
        compare(f'{key}_{bound}',f'EXECUTE p{{arm}}({key},{bound})',[old,new])
if sys.argv[1]=='tree':
    sql("""CREATE TEMP TABLE l AS SELECT i%16 AS k, i AS x FROM generate_series(1,40000)i;
        CREATE TEMP TABLE r AS SELECT i%16 AS k, i AS y FROM generate_series(1,40000)i;
        CREATE TEMP TABLE a AS SELECT i AS id, i%97 AS hot FROM generate_series(1,40000)i;
        CREATE TEMP TABLE b AS SELECT i AS id, i%89 AS hot FROM generate_series(1,40000)i;
        SET default_statistics_target=1000; ANALYZE l,r,a,b; SET statement_timeout=15000""")
    q = """SELECT sum(l.x::bigint+r.y) FROM l JOIN r ON l.k=r.k JOIN a ON a.id=l.x
            JOIN b ON b.id=r.y WHERE a.hot=0 AND b.hot=0"""
    for depth in [1,8]:
        sql(f'SET join_collapse_limit={depth}')
        compare('tree'+str(depth),q,['SET vexec.enable_robust_transfer=off','SET vexec.enable_robust_transfer=on'])
if sys.argv[1]=='split':
    sql('BEGIN ISOLATION LEVEL REPEATABLE READ')
    sql('CREATE EXTENSION IF NOT EXISTS vexec')
    for n,key in [(1,1),(3,1),(1,2)]:
        prefix='SELECT b.ref FROM dim d JOIN links b ON b.k=d.k WHERE d.needle='+str(key)
        suffix='SELECT sum('+ '+'.join(f'f{i}.v' for i in range(n))+') FROM '
        tables=''.join(f' JOIN facts f{i} ON f{i}.id=s.ref' for i in range(n))
        normal=suffix+'('+prefix+') s'+tables
        split="SELECT * FROM vexec.query_split($a$"+prefix+"$a$,$b$"+suffix+"pg_temp.vexec_stage s"+tables+"$b$) AS t(n bigint)"
        compare('split'+str(n)+'key'+str(key), [normal,split],[old,old])
    sql('ROLLBACK')
if sys.argv[1]=='simd':
    sql('SET vexec.batch_format=arrow' if 'arrow' in sys.argv[2] else 'SET vexec.batch_format=postgres')
    opts=['SET vexec.enable_wide_comparison=off','SET vexec.enable_wide_comparison=on']
    for length,filters in [(193,16),(257,16),(1024,16),(1048583,1),(1048583,16)]:
        q="SELECT "+",".join(f"count(*) FILTER(WHERE i {['=','<>','<','<=','>','>='][i%6]} {length*(i+1)//(filters+1)})" for i in range(filters))+f" FROM generate_series(1,{length}) i"
        compare(f'{length}x{filters}',q,opts,31)
p.stdin.close()
if p.wait() != 0:
    raise RuntimeError("psql did not exit normally")
