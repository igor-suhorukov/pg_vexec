# Use pg_vexec through PostgreSQL MCP

[dbhub.toml](dbhub.toml) connects an MCP client to an existing PostgreSQL
server through [DBHub 2.3.0](https://github.com/bytebase/dbhub/releases/tag/v2.3.0)
over stdio. The client starts DBHub. PostgreSQL plans and runs the SQL.
For files on your machine without a running PostgreSQL service, use the
[pgvexec CLI skill](../cli/pgvexec/README.md#agent-skill).

## Prepare a database login

Choose a dedicated, non-owner role with access only to the data the agent
may read. For example, an administrator can run the following in `psql`
in a database named `analytics` with an existing `reports.sales` view.
Replace the names to match your deployment. The password prompt keeps the
password out of the SQL script.

```sql
CREATE ROLE pgvexec_reader LOGIN;
\password pgvexec_reader
GRANT CONNECT ON DATABASE analytics TO pgvexec_reader;
GRANT USAGE ON SCHEMA reports TO pgvexec_reader;
GRANT SELECT ON reports.sales TO pgvexec_reader;
ALTER ROLE pgvexec_reader SET default_transaction_read_only = on;
```

The configuration allows ad hoc SQL. Review inherited and public grants,
function execution rights, [view privileges](https://www.postgresql.org/docs/19/sql-createview.html)
and [row security](https://www.postgresql.org/docs/19/ddl-rowsecurity.html).
Database permissions still apply. A shared login gives every caller that
login's access. Catalog queries can expose object names and comments.
Keep secrets out of metadata. Use approved views for sensitive datasets.

Set `PGVEXEC_MCP_DSN` in the MCP client's environment to the reader's
PostgreSQL connection URI. For example, a remote connection could use
`postgres://pgvexec_reader:PASSWORD@db.example.org:5432/analytics?sslmode=verify-full`
with a trusted server certificate. Percent-encode special characters in
URI components. Supply the real value through a secret manager or a private
environment. DBHub [expands the variable](https://dbhub.ai/config/toml)
when loading the configuration. Keep the URI out of version control,
client command arguments and prompts.

## Connect a client

Use an absolute path to the checked-out `mcp/dbhub.toml`. The following
[Codex configuration](https://developers.openai.com/codex/mcp/) runs DBHub
on the host with [Node.js 22.5 or newer](https://dbhub.ai/installation).
Add the entry to `~/.codex/config.toml` and start a session with the
environment variable set.

```toml
[mcp_servers.pgvexec]
command = "npx"
args = ["--yes", "@bytebase/dbhub@2.3.0", "--transport", "stdio", "--config", "/absolute/path/to/pg_vexec/mcp/dbhub.toml"]
env_vars = ["PGVEXEC_MCP_DSN"]
startup_timeout_sec = 60
```

For clients using `mcpServers` JSON, merge this entry and allow the client
to forward `PGVEXEC_MCP_DSN` to the child process.

```json
{
  "mcpServers": {
    "pgvexec": {
      "command": "npx",
      "args": ["--yes", "@bytebase/dbhub@2.3.0", "--transport", "stdio",
               "--config", "/absolute/path/to/pg_vexec/mcp/dbhub.toml"]
    }
  }
}
```

### Docker alternative

With the [quick-start container](../README.md#quick-start-with-docker)
named `vexec`, you can also use this command as the client's stdio server.
Use an absolute host path for the mount. The command shares the database
container's network namespace, so use `127.0.0.1:5432` in the URI even if
the database is published on a different host port. Use `-i` without a TTY.

```sh
docker run --rm -i --network container:vexec -e PGVEXEC_MCP_DSN \
  -v /absolute/path/to/pg_vexec/mcp/dbhub.toml:/dbhub.toml:ro \
  bytebase/dbhub:2.3.0 --transport stdio --config /dbhub.toml
```

## Check the connection

Ask the agent to call `vexec_status`, then inspect an approved table before
querying it. No sample schema or additional SQL functions are required.

| Tool | Example arguments | What to check |
| --- | --- | --- |
| `vexec_status` | `{}` | Database, login, read-only state, timeout, planner mode, row threshold and extension versions |
| `search_objects` | `{"object_type":"table","schema":"reports","limit":10}` | Discover objects. For views use `"object_type":"view"`. |
| `describe_dataset` | `{"schema_name":"reports","relation_name":"sales"}` | Readable columns in order, exact types, access method and column comments. Pass names without SQL quotes. |
| `execute_sql` | `{"sql":"SELECT count(*) FROM reports.sales"}` | Run read-only SQL, including aggregates and permitted extension functions. |
| `explain_sql` | `{"sql":"SELECT count(*) FROM reports.sales"}` | Get the standard estimated plan. |

The status tool reports planner settings independently of the SQL extension.
A preloaded `vexec` can plan queries before `CREATE EXTENSION vexec`.
In the extension map a null version means the extension files are available
for installation in this database. If `vexec_mode` is null,
check [preloading](../README.md#use-an-existing-postgresql-19-server).

For pg_vexec's reasons for rejecting a batch plan, pass an explicit
`EXPLAIN` to `execute_sql`. Compare the chosen nodes in `Plan` with
`Vexec.Alternatives`. This example needs no application tables.

```json
{"sql":"EXPLAIN (VEXEC, FORMAT JSON) SELECT sum(i) FROM generate_series(1,1000) AS s(i)"}
```

The connection pool allows three connections, with a 10-second connection
timeout and a 30-second query timeout. `execute_sql` and `describe_dataset`
cap results at 100 rows. Check `truncated` before interpreting the output.
Use SQL aggregates for totals and project only the fields you need. A row
cap does not bound the size of an individual value or the work of a scan.
Keep related steps in one query when they require a consistent snapshot.

## Test in isolation

From the repository root, use a local pg_vexec image and Python 3.
The [integration test](../test/mcp/test_dbhub.py) starts two disposable
containers without external networking. It creates its own login and
fixtures and exercises all five tools, including column permissions,
result truncation, the pg_vexec plan and rejection of a write.

```sh
docker pull bytebase/dbhub:2.3.0
docker pull ghcr.io/igor-suhorukov/pg_vexec:19
PGVEXEC_IMAGE=ghcr.io/igor-suhorukov/pg_vexec:19 python3 test/mcp/test_dbhub.py
```
