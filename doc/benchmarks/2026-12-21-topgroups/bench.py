"""Pair every query across two cloned clusters, preserving original timed SQL."""
import argparse
import csv
import hashlib
import io
import json
from pathlib import Path
import os
import runpy
import statistics
import subprocess
from contextlib import ExitStack

ROOT = Path(__file__).resolve().parent
def queries():
    source = runpy.run_path(str(ROOT.parents[2] / "test/clickbench/clickbench.py"))
    return {f"{i:02}": q for i, q in enumerate(source["queries"](os.environ["CLICKBENCH_SRC"]), 1)}

TIE = {
    "09": "1", "10": "1", "11": "1", "12": "1, 2", "13": "1", "14": "1",
    "15": "1, 2", "16": "1", "17": "1, 2", "19": "1, 2, 3", "22": "1",
    "23": "1", "24": "WatchID", "25": "SearchPhrase", "28": "1", "29": "1",
    "31": "1, 2", "32": "1, 2", "33": "1, 2", "34": "1", "35": "2",
    "36": "1", "37": "1", "38": "1", "39": "1", "40": "1, 2, 3, 4, 5",
    "41": "1, 2", "42": "1, 2",
}

def command(proc, statement):
    proc.stdin.write(statement.rstrip(';') + ';\n\\echo _query_done_\n')
    proc.stdin.flush()
    lines = []
    for line in proc.stdout:
        if line == '_query_done_\n':
            return ''.join(lines)
        lines.append(line)
    raise RuntimeError(statement)

def connect(arm, mode, result_format=False):
    host = os.environ["BASE_HOST" if arm == "0" else "CANDIDATE_HOST"]
    proc = subprocess.Popen(["psql", "-Xqt", "--csv" if result_format else "-A",
        "-vON_ERROR_STOP=1", "-h", host], stdin=subprocess.PIPE,
        stdout=subprocess.PIPE, text=True)
    command(proc, f"SET vexec.mode={mode}")
    command(proc, "SET vexec.batch_format=arrow; SET max_parallel_workers_per_gather=16; SET work_mem='64MB'")
    return proc

def nodes(plan):
    yield plan
    for child in plan.get('Plans', []):
        yield from nodes(child)

def signature(plan):
    return json.dumps([(n['Node Type'],n.get('Custom Plan Provider'),n.get('Strategy'),n.get('Partial Mode'),n.get('Workers Planned')) for n in nodes(plan['Plan'])],separators=(',',':'))

def deterministic(q, statement):
    if q == '18':
        return statement.replace(' LIMIT ', ' ORDER BY 1, 2 LIMIT ')
    if q in TIE:
        return statement.replace(' LIMIT ', ', '+TIE[q]+' LIMIT ')
    return statement

def quit_procs(procs):
    for proc in procs:
        proc.stdin.write('\\q\n')
        proc.stdin.flush()

def main():
    p = argparse.ArgumentParser()
    p.add_argument('mode', choices=['off','auto','force'])
    p.add_argument('pairs',type=int)
    p.add_argument('label')
    p.add_argument('--answers',action='store_true')
    p.add_argument('--cases',nargs='+')
    args = p.parse_args()
    sql = queries()
    selected = args.cases or list(sql)
    arms = ['0','1']
    with ExitStack() as stack:
        procs=[stack.enter_context(connect(a,args.mode)) for a in arms]
        results = [stack.enter_context(connect(a,args.mode,True)) for a in arms] if args.answers else None
        writer=csv.writer(stack.enter_context((Path.cwd()/f'{args.label}.csv').open('w',buffering=1)))
        writer.writerow(['query','round','arm','execution_ms','planning_ms','workers','plan'])
        checks=csv.writer(stack.enter_context((Path.cwd()/f'{args.label}-answers.csv').open('w',buffering=1)))
        checks.writerow(['query','rows','baseline_sha256','candidate_sha256'])
        for q in selected:
            query=sql[q].rstrip(';')
            if results:
                stmt=deterministic(q,query)
                answers=[sorted(csv.reader(io.StringIO(command(proc,stmt)))) for proc in results]
                digests=[hashlib.sha256(json.dumps(a).encode()).hexdigest() for a in answers]
                checks.writerow([q,len(answers[0]),*digests])
                if answers[0]!=answers[1]:
                    raise ValueError((args.label,q,answers[0][:12],answers[1][:12]))
            times=[[],[]]
            for number in range(-1,args.pairs):
                for arm in (number%2,1-number%2):
                    plan=json.loads(command(procs[arm],"EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, SUMMARY, FORMAT JSON) "+query))[0]
                    workers=[n['Workers Launched'] for n in nodes(plan['Plan']) if 'Workers Launched' in n]
                    writer.writerow([q,number,arm,plan['Execution Time'],plan['Planning Time'],str(workers),signature(plan)])
                    if number==0:
                        (Path.cwd()/f'{args.label}-{q}-{arm}.json').write_text(json.dumps(plan,indent=2)+'\n')
                    if number>=0:
                        times[arm].append(plan['Execution Time'])
            print(args.label,q,*(round(statistics.median(t),3) for t in times),
                round((statistics.median([b/a for a,b in zip(*times)])-1)*100,2),flush=True)
        quit_procs(procs)
        if results: quit_procs(results)

if __name__=='__main__': main()
