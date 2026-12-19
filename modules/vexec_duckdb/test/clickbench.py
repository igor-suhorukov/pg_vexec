#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare both AMs on the same local Parquet input and PostgreSQL server."""
import argparse
import csv
import io
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import zipfile

ARCHIVE = (Path(__file__).resolve().parents[3] / 'doc/benchmarks/'
           '2026-12-14-clickbench-parquet/measurements.zip')
SCHEMAS = ('cb_duckdb', 'cb_parquet')


def psql(sql, *args):
    return subprocess.run(
        ['psql', '-XqAt', '-v', 'ON_ERROR_STOP=1', *args],
        input=sql, text=True, stdout=subprocess.PIPE, check=True,
        env={**os.environ, 'LC_ALL': 'C', 'PGCLIENTENCODING': 'UTF8'}).stdout


def setup(ddl, path, workers):
    # The two new schemas deliberately fail on collision. Preserve existing tables.
    create = ddl[ddl.index('CREATE TABLE hits'):ddl.index(' USING vexec_parquet')]
    print(psql(f"""
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS vexec_parquet;
CREATE EXTENSION IF NOT EXISTS vexec_duckdb;
BEGIN;
CREATE SCHEMA cb_parquet;
CREATE SCHEMA cb_duckdb;
SET LOCAL search_path = cb_parquet, public;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL vexec.mode = force;
SET LOCAL vexec.batch_format = arrow;
{create} USING vexec_parquet WITH (location = :'file');
CREATE TABLE cb_duckdb.hits (LIKE cb_parquet.hits) USING vexec_duckdb;
INSERT INTO cb_duckdb.hits SELECT * FROM cb_parquet.hits;
ALTER TABLE cb_parquet.hits SET (parallel_workers = {workers});
ALTER TABLE cb_duckdb.hits SET (parallel_workers = {workers});
COMMIT;
ANALYZE cb_duckdb.hits;
ANALYZE cb_parquet.hits;
SELECT 'DuckDB bytes', sum(file_bytes) FROM vexec_duckdb.files
WHERE filenumber = pg_relation_filenode('cb_duckdb.hits');
SELECT 'Parquet bytes', sum(bytes) FROM vexec_parquet.files('cb_parquet.hits');
""", '-v', f'file={path}'), end='', flush=True)


def run(queries, workers, rounds):
    sql = ['SET vexec.mode=auto;', 'SET vexec.batch_format=arrow;',
           f'SET max_parallel_workers_per_gather={workers};', "SET work_mem='64MB';",
           r'\timing on']
    # Keep one psql backend and alternate first execution between sweeps.
    for r in range(rounds):
        for schema in (SCHEMAS if r % 2 == 0 else reversed(SCHEMAS)):
            sql.append(f'SET search_path={schema},public;')
            for q, query in queries.items():
                sql.extend([fr'\echo >> {r} {schema} {q}', query])
    output = psql('\n'.join(sql) + '\n', '--csv')
    runs = {}
    for r, schema, q, rows, ms in re.findall(
            r'^>> (\d+) (\w+) (\d+)\n(.*?)^Time: ([\d.]+) ms', output, re.M | re.S):
        runs[int(r), schema, int(q)] = (float(ms), rows)
    if len(runs) != rounds * 2 * len(queries):
        raise RuntimeError('incomplete psql output')
    return runs


def break_ties(q, sql, rows):
    # Only for separate, untimed result checks. Q18 has an unordered LIMIT,
    # Q25 orders by a hidden column and Q24 already returns the whole row.
    if q == 18:
        return sql.replace(' LIMIT ', ' ORDER BY 1, 2 LIMIT ')
    if q == 24:
        return sql.replace(' LIMIT ', ', WatchID LIMIT ')
    if ' ORDER BY ' not in sql:
        raise RuntimeError(f'unexpected result difference in Q{q:02}')
    width = len(next(csv.reader(io.StringIO(rows))))
    order = ', '.join(map(str, range(1, width + 1)))
    if ' LIMIT ' in sql:
        return sql.replace(' LIMIT ', f', {order} LIMIT ')
    return sql.rstrip(';') + f', {order};'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--setup', metavar='PATH', help='load a server-local hits Parquet file')
    parser.add_argument('--output', type=Path, help='save each measured query time in CSV')
    parser.add_argument('--workers', type=int, default=16)
    parser.add_argument('--rounds', type=int, default=5, help='measured sweeps after one warmup')
    args = parser.parse_args()
    if args.rounds < 1 or args.workers < 0:
        parser.error('invalid rounds or workers')
    with zipfile.ZipFile(ARCHIVE) as archive:
        body = archive.read('scripts/pg-query-body.sql').decode()
        ddl = archive.read('scripts/pg-setup.sql').decode()
    queries = {int(q): sql for q, sql in re.findall(r'^\\echo Q(\d+)\n(.+;)$', body, re.M)}
    if set(queries) != set(range(1, 44)):
        raise RuntimeError('unexpected ClickBench query archive')
    if args.setup:
        setup(ddl, args.setup, args.workers)
    print(psql("""SELECT name, setting FROM pg_settings WHERE name IN
        ('max_parallel_workers', 'vexec.pool_workers', 'vexec.exchange_memory');
        SELECT datname, count(*) FROM pg_stat_activity
        WHERE backend_type = 'vexec pool worker' GROUP BY datname;"""), end='')
    rows = psql("SELECT count(*) FROM cb_duckdb.hits; SELECT count(*) FROM cb_parquet.hits;").split()
    if len(rows) != 2 or rows[0] != rows[1] or rows[0] == '0':
        raise RuntimeError(f'unexpected row counts {rows}')
    runs = run(queries, args.workers, args.rounds + 1)
    measured = range(1, args.rounds + 1)
    recheck = {}
    print('query,duckdb_ms,parquet_ms')
    for q, sql in queries.items():
        times = [median(runs[r, s, q][0] for r in measured) for s in SCHEMAS]
        print(f'Q{q:02},{times[0]:.3f},{times[1]:.3f}')
        if any(runs[r, SCHEMAS[0], q][1] != runs[r, SCHEMAS[1], q][1] for r in measured):
            recheck[q] = break_ties(q, sql, runs[1, SCHEMAS[0], q][1])
    if recheck:
        check = run(recheck, args.workers, 1)
        for q in recheck:
            if check[0, SCHEMAS[0], q][1] != check[0, SCHEMAS[1], q][1]:
                raise RuntimeError(f'different answers for Q{q:02} after breaking ties')
    if args.output:
        with args.output.open('w', newline='') as out:
            writer = csv.writer(out, lineterminator='\n')
            writer.writerow(('round', 'query', 'duckdb_ms', 'parquet_ms'))
            for r in measured:
                for q in queries:
                    writer.writerow([r, q, *(runs[r, s, q][0] for s in SCHEMAS)])
    totals = [median(sum(runs[r, s, q][0] for q in queries) for r in measured) for s in SCHEMAS]
    print(f'median_sweep,{totals[0]:.3f},{totals[1]:.3f}')
    print('Rows per table', rows[0], 'Queries rechecked with tie breakers', sorted(recheck))


if __name__ == '__main__':
    main()
