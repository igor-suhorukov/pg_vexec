import csv, json, statistics
from pathlib import Path
import bench

cmd = bench.command
p = bench.connect("1", "force")
cmd(p,"SET max_parallel_workers_per_gather=7; SET cpu_operator_cost=0.25; SET min_parallel_table_scan_size=0; SET parallel_setup_cost=0; SET parallel_tuple_cost=0")
label = "shared"
with open(label+".csv","w") as f:
    out = csv.writer(f)
    out.writerow(["case","pair","off","on"])
    for key,guc in [("k","shared_count"),("i","shared_count"),("t","count_pruning")]:
        q = f"SELECT {key},count(*) AS n FROM count_input GROUP BY {key}"
        if key=='t': q += ' ORDER BY n DESC,t LIMIT 10'
        times = []
        for run in range(-1,9):
            pair = [0,0]
            for arm in [run%2,1-run%2]:
                cmd(p,f"SET vexec.enable_{guc}={arm}")
                plan = json.loads(cmd(p,"EXPLAIN (ANALYZE, TIMING OFF, VERBOSE, FORMAT JSON) "+q))[0]
                if run==0: Path(f"{label}-{key}-{arm}.json").write_text(json.dumps(plan,indent=2))
                pair[arm] = plan["Execution Time"]
            out.writerow([key,run]+pair)
            if run>=0: times.append(pair)
        print(key,*map(statistics.median,zip(*times)),flush=True)
p.stdin.close()
assert p.wait()==0
