"""Alternate whole ClickBench passes. Keep projection preparation outside measured passes."""
import csv,json,statistics,sys,time
import click as b

label,mode,rounds=sys.argv[1:4]
order=[1,0] if '--swap' in sys.argv else [0,1]
arms=[b.connect(str(j),'click','parquet',mode) for j in order]
if '--codes' in sys.argv:
    start=time.perf_counter()
    b.command(arms[1],"SET maintenance_work_mem='1GB';SELECT vexec_parquet.prepare_codes('hits','url')")
    print('Preparation seconds',time.perf_counter()-start,flush=True)
with open(label+'.csv','w',buffering=1) as f:
    w=csv.writer(f)
    w.writerow(['round','arm','query','execution_ms','planning_ms','projection'])
    ts=[[],[]]
    for i in range(-1,int(rounds)):
        totals=[0,0]
        for j in [i%2,1-i%2]:
            for q,sql in b.CLICK.items():
                plan=json.loads(b.command(arms[j],"EXPLAIN (ANALYZE, TIMING OFF, SUMMARY, FORMAT JSON) "+sql))[0]
                active=plan['Plan'].get('Projection Active',False)
                assert active==bool(j and '--codes' in sys.argv and q in ['34','35']), (i,j,q,active)
                w.writerow([i,j,q,plan['Execution Time'],plan['Planning Time'],int(active)])
                totals[j]+=plan['Execution Time']
            if i>=0: ts[j].append(totals[j])
        print(label,i,*map(lambda x: round(x,3),totals),flush=True)
    print('median',*map(statistics.median,ts),flush=True)
b.quit_procs(arms)
