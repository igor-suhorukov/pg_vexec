import csv, json, statistics
import bench

cmd = bench.command
p = bench.connect("1", "auto")
sql = bench.queries()
with open("scale.csv","w") as f:
    out = csv.writer(f)
    out.writerow(["query","workers_requested","work_mem_mb","pair","off","on","workers_launched","fallback","pruned"])
    for q,workers,mem in [('34',16,16), ('34',16,64), ('34',4,64), ('34',4,256), ('13',1,64), ('13',4,64), ('13',16,64)]:
        cmd(p,f"SET max_parallel_workers_per_gather={workers}; SET work_mem='{mem}MB'")
        times=[]
        for run in range(-1,5):
            pair=[0,0]
            for a in [run%2,1-run%2]:
                cmd(p,f"SET vexec.enable_count_pruning={a}")
                plan=json.loads(cmd(p,"EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, FORMAT JSON) "+sql[q]))[0]
                pair[a]=plan["Execution Time"]
                if a==1:
                    nodes=list(bench.nodes(plan['Plan']))
                    d=next((n for n in nodes if "Count Lower Bound" in n),{})
                    launched=next((n["Workers Launched"] for n in nodes if "Workers Launched" in n),0)
            out.writerow([q,workers,mem,run]+pair+[launched,d.get("Count Pruning Fallback"),d.get("Partial Groups Pruned")])
            f.flush()
            if run>=0:times.append(pair)
        print(q,workers,mem,*map(statistics.median,zip(*times)),launched,d.get("Count Pruning Fallback"),flush=True)
p.stdin.close()
assert p.wait()==0
