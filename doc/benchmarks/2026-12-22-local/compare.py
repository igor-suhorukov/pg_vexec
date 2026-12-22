import sys,os,csv,statistics,json,io,hashlib
sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
import click as b
l=sys.argv[1]
n=int(sys.argv[2])
p=[b.connect(os.getenv('SOCKET',str(j)),os.getenv('DB','click'),'parquet','auto') for j in (0,1)]
r=[b.connect(os.getenv('SOCKET',str(j)),os.getenv('DB','click'),'parquet','auto',True) for j in (0,1)]
with open(l+'.csv','w',buffering=1) as f:
 out=csv.writer(f);out.writerow(['query','round','before','after','answer'])
 for line in open(sys.argv[3]):
    if not line.strip():continue
    if line.startswith('!'):
        a,before,after=line[1:].strip().split('|')
        for j in (0,1):
            for s in (p[j],r[j]): b.command(s,[before,after][j])
        continue
    name,query=line.strip().split('|',1)
    a=[sorted(csv.reader(io.StringIO(b.command(s,query)))) for s in r]
    if name in ('Q32','Q33') and sys.argv[3].endswith('unique.q'):
        # All counts tie. Validate every selected group in each arm
        # against an unrestricted PostgreSQL aggregate for its exact keys.
        for rows in a:
            assert len(rows)==len({int(row[0]) for row in rows})==10
            keys=','.join(str(int(row[0])) for row in rows)
            cond=(' AND ' if name=='Q32' else ' WHERE ')+'WatchID IN ('+keys+')'
            ref=query.split(' GROUP BY ')[0]+cond+' GROUP BY WatchID,ClientIP'
            b.command(r[0],'SET vexec.mode=off')
            expected=sorted(csv.reader(io.StringIO(b.command(r[0],ref))))
            b.command(r[0],'SET vexec.mode=auto')
            assert rows==expected,(name,rows[:2],expected[:2])
    else:
        assert a[0]==a[1], (name,a[0][:3],a[1][:3])
    digest=hashlib.sha256(json.dumps(a[0]).encode()).hexdigest()
    pairs=[]
    for i in range(-1,n):
        t=[0,0]
        for j in (i%2,1-i%2):
            plan=json.loads(b.command(p[j],'EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, SUMMARY, FORMAT JSON) '+query))[0]
            if i==0: open(f'{l}-{name}-{j}.json','w').write(json.dumps(plan,indent=2))
            t[j]=plan['Execution Time']
        out.writerow([name,i,*t,digest])
        if i>=0: pairs.append(t)
    print(name,*map(statistics.median,zip(*pairs)),sum(1 for x,y in pairs if x>y),flush=True)
b.quit_procs(p+r)
