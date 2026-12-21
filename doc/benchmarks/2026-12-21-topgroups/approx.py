import csv, json, statistics
from pathlib import Path
import bench

cmd = bench.command
p = bench.connect("1", "auto")
cmd(p,"SET min_parallel_table_scan_size=0; SET parallel_setup_cost=0; SET parallel_tuple_cost=0")
with open("approx.csv","w") as f:
    out=csv.writer(f)
    out.writerow(["case","round","exact_ms","approx_ms","hits","merged_hits","summary_bytes"])
    for col,src in [('t','count_input'),('searchphrase',"hits WHERE searchphrase<>''"),('url','hits')]:
        base=f"FROM {src}"
        queries=[f"SELECT {col},count(*) c {base} GROUP BY 1 ORDER BY c DESC LIMIT 10",
                 f"SELECT vexec.approx_top_k({col},10) {base}"]
        ref=cmd(p,f"SELECT json_agg(q.{col}) FROM (SELECT {col},count(*) c {base} GROUP BY 1 ORDER BY c DESC,1 LIMIT 10) q")
        want=set(json.loads(ref))
        print(col,flush=True)
        part="i%8" if col=="t" else "watchid%8"
        merged=f"SELECT vexec.merge_frequent_items(s) b FROM (SELECT vexec.frequent_items({col},10) s {base} GROUP BY {part}) q"
        merged,sz=json.loads(cmd(p,f"SELECT json_build_array(vexec.frequent_top_k(b),octet_length(b)) FROM ({merged}) s"))
        mh=len(want.intersection(merged))
        times=[]
        for r in range(-1,7):
            pair=[0,0]
            for arm in [r%2,1-r%2]:
                plan=json.loads(cmd(p,"EXPLAIN (ANALYZE,TIMING OFF,FORMAT JSON) "+queries[arm]))[0]
                if r==0: Path(f"approx-{col}-{arm}.json").write_text(json.dumps(plan,indent=2))
                pair[arm]=plan["Execution Time"]
            got=json.loads(cmd(p,f"SELECT array_to_json(vexec.approx_top_k({col},10)) {base}"))
            out.writerow([col,r]+pair+[len(want.intersection(got)),mh,sz])
            f.flush()
            if r>=0: times.append(pair)
        print(col,*map(statistics.median,zip(*times)),mh,sz,flush=True)
p.stdin.close()
assert p.wait()==0
