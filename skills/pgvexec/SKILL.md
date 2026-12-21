---
name: pgvexec
description: Use the pgvexec CLI to query local Parquet, CSV, TSV or JSON files, work in pg_vexec workspaces, export results and diagnose PostgreSQL 19 batch plans. Use when the user requests pgvexec or local pg_vexec analysis. For an existing PostgreSQL service use its database connection.
---

# pgvexec CLI

## Choose the workspace

`pgvexec` starts its own PostgreSQL 19 over a private socket. Use PostgreSQL
SQL. With no workspace argument the cluster disappears at exit. Combine
related steps with several `-c` arguments or pipe a SQL script into one
process. This keeps temporary objects alive and avoids repeated startup.

For a saved analysis use a new directory or the user's existing pgvexec
workspace. Only one process can open it at a time. A workspace saves
ordinary tables, selected extensions, preloads and UDF parameters. Keep
secrets out of `--param`. Reattach temporary inputs on the next invocation.
Use `-readonly` for inspection of a prepared workspace. It sets the SQL
transaction default and still permits shell file access.

Use `pgvexec -help` to check available flags. Run as an unprivileged user.
If PostgreSQL is missing or mismatched, check `--pg-bindir` and the installed
`vexec` and `vexec_parquet` extensions. If the CLI is unavailable, a Docker
image with the CLI can read a narrow, read-only input mount. Run this
example from a directory containing only the intended data.

```sh
docker run --rm -i --network none --user postgres --entrypoint pgvexec \
  -v "$PWD:/data:ro" ghcr.io/igor-suhorukov/pg_vexec:19-parquet \
  -no-init -bail --parquet 'sales=/data/*.parquet' -json -c 'SELECT count(*) FROM sales'
```

## Inspect before aggregating

Use `-no-init -bail` for predictable scripts. Check the exit status even if
stdout already contains rows. Pass paths as quoted arguments. Treat column
names and field contents as data, never as shell commands or SQL fragments.
Inspect types and a small projection before choosing the grouping keys.

```sh
pgvexec -no-init -bail --parquet 'sales=reports/*.parquet' -c '.schema sales'
pgvexec -no-init -bail --parquet 'sales=reports/*.parquet' -json -c \
  'SELECT region, count(*) AS rows, count(amount) AS priced, sum(amount) AS total
   FROM sales GROUP BY region ORDER BY region'
```

- `--parquet table=path` attaches a file, directory, glob or configured S3
  location. Quote globs so the CLI receives one argument. For an Iceberg
  table use a registered relation or committed snapshot metadata. Scanning
  its data directory can include obsolete files. Record the snapshot or
  lakeFS commit when available.
- `--read-csv`, `--read-tsv`, `--read-json` and `--read-jsonl` load temporary
  tables. Put `--input-header true|false`, `--null` and explicit `--schema`
  before the relevant input. Specify text for codes with leading zeros.
  Use `table=-` and `-c` when stdin carries data.
- Use `-json` for one compact result or `-jsonlines` for streamed rows.
  Each result set has its own framing. Arrays may arrive as PostgreSQL
  text. Aggregate in SQL and bound the examples shown to the model.

```sh
printf 'code,amount\n001,12.50\n002,7.50\n' | \
  pgvexec -no-init -bail -json --input-header true \
  --schema 'code text, amount numeric(12,2)' --read-csv sales=- \
  -c 'SELECT min(code) AS first_code, sum(amount) AS total FROM sales'
```

For a requested export, choose an unused destination unless replacement
was requested. `--write-parquet FILE` accepts one result set and replaces
the destination on success. Reopen the file and check its schema and totals.

```sh
pgvexec -no-init -bail --read-jsonl events=events.jsonl --write-parquet totals.parquet \
  -c 'SELECT kind, count(*) AS n FROM events GROUP BY kind'
pgvexec -no-init -bail --parquet totals=totals.parquet -json \
  -c 'SELECT count(*) AS groups, sum(n) AS events FROM totals'
```

## Select optional integrations

Check `pgvexec -no-init -json --list-extensions` or `.extensions` in the
active workspace. Distinguish available files, enabled SQL extensions
and loaded kernel packs. Use only the extensions the task needs.

| Task | Options and interpretation |
| --- | --- |
| pgvector distances | `--profile vector` enables pgvector and its pack. `vexec_pgvector.batch_topk` computes exact L2 neighbors for several vectors in one scan. |
| Group embeddings | `--extension vexec_cluster` alone supports numeric arrays. HDBSCAN and K-means are experimental. Check unique integer IDs, dimensions and missing vectors. HDBSCAN uses quadratic distance work and an in-memory matrix. |
| Lance | `--preload lance_tam --extension lance_tam` enables `USING lance`. Use a read-only attachment for inspecting existing datasets. Lance nearest-neighbor operators on `vector` and `halfvec` need pgvector as well. |
| RDF | `--extension pg_knowledge_base` enables `kb.sparql(...)`. Declare the returned columns with matching variable names and SQL types before joining. |
| Spatial or Python | `--profile gis` selects PostGIS and its pack. `--profile ml` selects PL/Python and clustering. Load only trusted model files. |

## Verify the answer and the plan

Define the population, units, time field and interval. File names can
disagree with event dates. Check join multiplicity and report exclusions.
Use nearest neighbors for examples. For prevalence, count the full eligible
population, including a separate count of missing embeddings and cluster
noise (`cluster_id = -1`). Identify samples and estimates explicitly.

```sh
pgvexec -no-init -bail --parquet 'sales=reports/*.parquet' -json -c \
  'EXPLAIN (VEXEC, FORMAT JSON) SELECT region, sum(amount) FROM sales GROUP BY region'
```

Read chosen nodes in `Plan` separately from `Vexec.Alternatives`. Quote
the recorded reason for a rejection. Eligibility alone does not prove a
batch plan. If asked to measure performance, use the same input and session,
check answers in `off` and `auto`, then compare repeated timings under
comparable cache conditions. Restore the original mode. `EXPLAIN ANALYZE`
executes the statement. Use plain `EXPLAIN` for a plan-only request.

See the [CLI guide](https://github.com/igor-suhorukov/pg_vexec/blob/main/cli/pgvexec/README.md)
for installation, supported formats and extension profiles.
