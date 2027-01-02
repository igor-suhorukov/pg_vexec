# pgvexec

Run PostgreSQL SQL against local data from the shell, with pg_vexec and
vexec_parquet enabled automatically. No running database service or manual
`initdb`, extension setup or table definition is needed to query Parquet,
JSON, CSV or TSV.

```sh
pgvexec --parquet sales=sales.parquet -csv -c \
  'SELECT region, sum(amount) FROM sales GROUP BY region ORDER BY region'

cat sales.parquet | pgvexec --parquet sales=- -json -c \
  'SELECT region, sum(amount) FROM sales GROUP BY region ORDER BY region'

cat sales.jsonl | pgvexec --read-jsonl sales=- -csv -c \
  'SELECT region, sum(amount) FROM sales GROUP BY region ORDER BY region'

cat sales.csv | pgvexec --read-csv sales=- --write-parquet result.parquet -c \
  'SELECT * FROM sales WHERE amount > 0'

cat sales.tsv | pgvexec --read-tsv sales=- --write-parquet result.parquet -c \
  'SELECT * FROM sales WHERE amount > 0'
```

The CLI is a native C executable using libpq. It supervises an ordinary
PostgreSQL 19 child process with `vexec,vexec_parquet` and selected packs preloaded, connects
over a private Unix socket, and disables TCP. Its own connection uses
`vexec.mode=auto`, UTF-8, the C locale, and UTC timestamps.

## Compare a sales report in Docker

Compare the same sales report with pg_vexec off and on. This command
creates a temporary PostgreSQL database with one million sample orders.
Docker removes the container when the comparison finishes.

```sh
docker run --rm -i --network none --user postgres --entrypoint pgvexec \
  ghcr.io/igor-suhorukov/pg_vexec:v0.7.0-parquet -bail <<'SQL'
SET temp_buffers = '64MB';
CREATE TEMP TABLE orders AS
SELECT i % 10 AS store_id, 100 + (i % 97) AS amount_cents
FROM generate_series(1, 1000000) AS g(i);
ANALYZE orders;

SET vexec.mode = off;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF)
SELECT store_id, sum(amount_cents) FROM orders GROUP BY store_id;

SET vexec.mode = auto;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF)
SELECT store_id, sum(amount_cents) FROM orders GROUP BY store_id;
SQL
```

Compare the two `Execution Time` lines. In the second plan, look for
`Vec Seq Scan` and `Vec HashAggregate`. PostgreSQL chooses which steps
to run in batches based on their estimated cost.

To keep a database running for your BI client, follow the
[PostgreSQL server quick start](../../README.md#quick-start-with-docker).

## Agent skill

The [pgvexec skill](../../skills/pgvexec/SKILL.md) guides a shell-enabled
agent through choosing a workspace, inspecting files, checking results,
exporting Parquet and interpreting `EXPLAIN (VEXEC)`. It needs access to
the CLI or a Docker image that includes it.

Run the command for your client from the repository root. The
[installer](../../skills/install.sh) copies `skills/pgvexec` into the
selected skills directory and stops if `pgvexec` already exists.

| Client | Install for your user | Default skills directory | Invoke in chat |
| --- | --- | --- | --- |
| [Codex](https://developers.openai.com/codex/skills/) | `skills/install.sh codex` | `~/.agents/skills/` | `$pgvexec` |
| [Claude Code](https://code.claude.com/docs/en/skills) | `skills/install.sh claude-code` | `~/.claude/skills/` | `/pgvexec` |
| [Qwen Code CLI](https://qwenlm.github.io/qwen-code-docs/en/users/features/skills/) | `skills/install.sh qwen-code` | `~/.qwen/skills/` | `/pgvexec` |
| [OpenCode](https://opencode.ai/docs/skills/) | `skills/install.sh opencode` | `~/.config/opencode/skills/` | Ask to use the `pgvexec` skill |
| [Antigravity](https://antigravity.google/docs/skills/) | `skills/install.sh antigravity` | `~/.gemini/config/skills/` | `/pgvexec` in the app or CLI |

To install for just one project, append `--project DIR` with the path to
its root. For example, to enable Claude Code in the current checkout, run

```sh
skills/install.sh claude-code --project .
```

For projects, Claude Code uses `.claude/skills/`, Qwen Code uses
`.qwen/skills/` and OpenCode uses `.opencode/skills/`. Codex and
Antigravity share `.agents/skills/`. Qwen Code and OpenCode also read
that directory, so one project copy there can serve all four clients.

In a new session, try “Use the pgvexec skill to inspect the Parquet files
in `./reports`, check the reporting period and summarize sales by region.”

For a running PostgreSQL server, see the [read-only DBHub MCP
configuration](../../mcp/README.md).

## Build and install

Requirements: a POSIX system, a C11 compiler, PostgreSQL's libpq headers and
library, PostgreSQL 19 server binaries, and installed `vexec` and
`vexec_parquet` extensions with their Arrow/Parquet runtime libraries.
The CLI can compile against an older libpq, but its local server must be 19.
PostgreSQL must run as an unprivileged user.

Parquet output additionally uses a small C++ module, `pgvexec_parquet.so`,
linked to Arrow C++ and Parquet. `make cli` builds it automatically when
`pkg-config` finds `arrow` and `parquet`; use `WITH_PARQUET=1` to require
this build, or `WITH_PARQUET=0` for the C/libpq CLI alone. Building the
module needs a C++20 compiler and Arrow/Parquet development packages.
`install-cli` installs the module in PostgreSQL's library directory.
Other CLI features work without this output module. The Parquet Docker
image includes both the CLI and output module.

For development, the CLI loads the output module beside its executable;
installed builds also search the PostgreSQL library directory. Set
`PGVEXEC_PARQUET_LIBRARY` to override the module's path explicitly.

```sh
make PG_CONFIG=/path/to/postgresql19/bin/pg_config cli
make PG_CONFIG=/path/to/postgresql19/bin/pg_config install-cli

# Or run directly from the build tree:
cli/pgvexec/pgvexec -csv -c 'SELECT version()'
```

`DESTDIR` is supported for package staging. The default prefix comes from
`pg_config`. Override `prefix`, `bindir` or `docdir` as needed. The client
installs `LICENSE` and `NOTICE` in `$(prefix)/share/doc/pgvexec` by default.
Run `pgvexec -version` or enter `.version` in the shell to see the client
version, author and project URL.
`make clean-cli` removes the CLI build outputs. The extension build and
installation targets remain separate.

The PostgreSQL executable directory defaults to the one recorded at build
time. Override it with `PGVEXEC_BINDIR` or `--pg-bindir DIR`.

## Build the Docker images

Build `19` and `19-parquet` from the repository root. Both images build
without HDBSCAN or Vulkan tools. The Parquet image adds `pgvexec`.

```sh
revision=$(git rev-parse HEAD)
git archive "$revision" | docker build -f docker/simple/Dockerfile.base \
  --build-arg REVISION="$revision" -t pg_vexec:19 -
git archive "$revision" | docker build -f docker/simple/Dockerfile.execparquet \
  --build-arg REVISION="$revision" -t pg_vexec:19-parquet -
```

Run the CLI against a local file with the Parquet image.

```sh
docker run --rm -i --user postgres --entrypoint pgvexec \
  -v "$PWD:/work:ro" -w /work pg_vexec:19-parquet \
  --parquet sales=sales.parquet -csv -c \
  'SELECT region, sum(amount) FROM sales GROUP BY region'
```

The container's `postgres` user must be able to read the mounted files.
Use `-it` instead of `-i` for an interactive prompt.

For `19-full` or `19-ml`, build the [extension package](../../docker/simple/Dockerfile.cluster)
once from the same revision. The intermediate `19-cluster` image contains
only the `vexec_cluster` installation files. Then build
the [full](../../docker/simple/Dockerfile.full) or [ML](#ml-docker-image)
image using the commands below.

```sh
git archive "$revision" docker/simple/Dockerfile.cluster modules/vexec_cluster | \
  docker build -f docker/simple/Dockerfile.cluster \
  --build-arg HDBSCAN_VULKAN=1 -t pg_vexec:19-cluster -
```

## Extensions and profiles

```sh
# pgvector is a CLI alias for the SQL extension vector.
pgvexec --extension pgvector -csv -c \
  "SELECT '[1,2,3]'::vector <-> '[1,2,4]'::vector AS distance"

pgvexec --profile gis -json -c \
  'SELECT ST_AsText(ST_Point(17,25)) AS point'

# Repeat --extension for arbitrary installed PostgreSQL extensions.
pgvexec --extension hstore --extension pg_trgm -csv -c \
  "SELECT 'key=>value'::hstore->'key', similarity('hello','hello')"

# Extension types are ready before imports, even if their flag appears later.
cat embeddings.csv | pgvexec --profile vector \
  --schema 'id bigint, embedding vector(3)' --read-csv items=- -csv -c \
  "SELECT id, embedding <-> '[1,2,3]'::vector AS distance FROM items ORDER BY distance LIMIT 10"
```

`--extension NAME` and `--profile NAME` are repeatable invocation-wide options.
They are resolved before PostgreSQL starts and before the startup script,
data imports or SQL, independent of their position among those commands.
Repeated selections are deduplicated. Profiles add to each other and to
the workspace's saved selections:

| Profile | Additional SQL extensions | Additional preloaded packs |
| --- | --- | --- |
| `base` | None | None |
| `vector` | `vector`, `vexec_pgvector` | `vexec_pgvector` |
| `gis` | `postgis`, `vexec_postgis` | `vexec_postgis` |
| `ml` | `plpython3u`, `vexec_cluster` | None |
| `full` | `vector` and `gis` profiles, `pg_trgm`, `hstore`, `pgcrypto`, `vexec_cluster` | Both packs |

Every profile includes `vexec` and `vexec_parquet`. Selecting `pgvector` or
`vector` automatically selects `vexec_pgvector`; selecting `postgis`
automatically selects `vexec_postgis`. These packs must also be installed.
Other extensions use `CREATE EXTENSION ... CASCADE` to install their declared
SQL dependencies. The CLI never downloads binaries or upgrades existing
extension versions during a query. Missing control files or preload
libraries fail before `initdb`/PostgreSQL startup and before reading stdin.
The `ml` profile enables PL/Python; its Python packages are supplied by the
ML image or installed separately in the server's Python environment. Combine
`--profile full --profile ml` to enable both sets.

Both `19-full` and `19-ml` ship the experimental
[`vexec_cluster` extension](../../modules/vexec_cluster/README.md). Their
matching profiles enable HDBSCAN and K-means on numeric arrays. The `full`
profile also supports pgvector columns. For a local installation, install
`vexec_cluster` before using either profile.

For an extension that requires its own `shared_preload_libraries` entry, add
`--preload LIBRARY`, for example `--preload auto_explain`. This option is also
repeatable and saved with the workspace. Libraries are loaded from the
selected PostgreSQL installation, not arbitrary paths. Names use lowercase
letters, digits, `_` and `-`, with at most 63 bytes. Extension-specific server
settings, external services and credentials remain the user's responsibility.

```sh
pgvexec --list-extensions             # available and enabled extensions
pgvexec --profile full -json --list-extensions
pgvexec ./analysis --profile vector -c "SELECT '[1,2]'::vector"
pgvexec ./analysis -c "SELECT '[3,4]'::vector"  # profile restored
```

`--list-extensions` exits after the specified commands without reading stdin.
It uses the current output mode and shows `name`, `available_version`,
`installed_version`, `enabled`, and `integration`. `.extensions` provides the
same listing inside the shell. For pgvector/PostGIS, `compatible pack loaded`
means the preloaded pack's diagnostic declarations accept the installed
version. It does not promise acceleration for every SQL operation or table.
`unsupported version`, `pack not enabled`, and `pack not preloaded` distinguish
other states; ordinary PostgreSQL operations can still work in these states.

Persistent workspaces store the resolved extensions and preloads in a private
`pgvexec.conf`, updated atomically after extension setup succeeds. Opening the
workspace restores them; additional flags add to this set. `--profile base`
does not remove previous selections. Files from older CLI versions without
this configuration still open with the base set. `-readonly` restores saved
libraries and checks that selected SQL extensions are already enabled; it
does not enable new SQL extensions or rewrite the configuration. `.open`
restores the target workspace's configuration and adds the explicit flags of
the current invocation. Selections saved only in the previous workspace do
not carry over to a new workspace.

The full Docker image adds `vexec_cluster`, pgvector 1.0.0 and PostGIS 3.7.0
to the Parquet image. PostGIS is built without raster or protobuf/MVT support.
First [build the Parquet image and extension package](#build-the-docker-images).

```sh
docker build -t pg_vexec:19-full - < docker/simple/Dockerfile.full
docker run --rm -i --user postgres --entrypoint pgvexec \
  -v "$PWD:/work:ro" -w /work pg_vexec:19-full \
  --profile full -csv -c 'SELECT ST_AsText(ST_Point(17,25))'
```

For repeated Bash use, a function keeps the invocation short:

```sh
pgvexec_full() {
  docker run --rm -i --user postgres --entrypoint pgvexec \
    -v "$PWD:/work:ro" -w /work pg_vexec:19-full --profile full "$@"
}
pgvexec_full -csv -c "SELECT '[1,2]'::vector"
```

This function reads files from the current directory and writes results to
stdout. For persistent workspaces or file exports, provide a writable mount
with permissions for the image's `postgres` user.

After installing the pgvector 1.0.0 extension files, upgrade an existing
workspace with this command.

```sh
pgvexec ./analysis --profile vector -c "ALTER EXTENSION vector UPDATE TO '1.0.0'"
```

Review the changed index defaults before upgrading.
[pgvector upgrade notes](../../modules/vexec_pgvector/README.md#upgrading-to-pgvector-100)

## Parameters for UDFs

Pass one or more named values with the repeatable `--param NAME=VALUE`
option. A SQL, C or PL/Python function can read each value through
`current_setting('pgvexec.NAME')`. For example, this SQL function uses two
parameters to scale and offset its input:

```sh
pgvexec --param scale=2 --param offset=3 -json -c \
  "CREATE FUNCTION adjust(x double precision) RETURNS double precision
   LANGUAGE SQL STABLE
   RETURN x * current_setting('pgvexec.scale')::double precision
            + current_setting('pgvexec.offset')::double precision;
   SELECT adjust(10) AS value"
```

The result is `[{"value":23}]`. Values are literal text; the UDF casts them
to the types it needs. Use JSON text for a list or object, for example
`--param 'options={"columns":["x","y"]}'`, then read it with
`current_setting('pgvexec.options')::jsonb`. Empty values (`--param label=`),
spaces, quotes, equals signs, newlines and UTF-8 are preserved. An omitted
parameter can be read with `current_setting('pgvexec.name', true)`, which
returns NULL.

Names contain ASCII letters, digits and underscores, start with a letter or
underscore, and have at most 63 bytes. They are normalized to lowercase.
Up to 256 parameters are accepted. Repeating a name replaces its value;
the last occurrence wins. Parameters are set before init scripts, imports
and commands, regardless of their position among those actions. They are
passed as query parameters to PostgreSQL without SQL substitution.

Persistent workspaces save parameters in their private `pgvexec.conf`.
Explicit parameters override matching saved keys and retain the others.
With `-readonly`, overrides apply to the invocation without rewriting that
file. `.open` restores the target workspace's parameters and then applies
the invocation's explicit parameters. A temporary workspace inherits only
those explicit values. The combined configuration is limited to 64 KiB,
including encoded parameter values.

Version-1 and version-2 configurations remain readable and are saved as
version 3 on a writable open. The former version-2 model selection becomes
the generic `model_path` parameter. The old `--model FILE` option is replaced
by `--param model_path=FILE`. File paths are passed as text, so supply an
absolute path when the UDF opens a file, such as
`--param model_path="$PWD/score-v1.joblib"`.

## ML inference from files

Use `--profile ml` to enable PL/Python. The scikit-learn example reads the
generic `model_path` parameter to select its trained model.

The [scikit-learn examples](../../examples/batch_udf/README.md#scikit-learn)
load a saved `StandardScaler` + `LinearRegression` pipeline and cache it in
PL/Python's `SD`. Prepare the model in the server's Python environment, then
run this from the repository root:

```sh
python3 examples/batch_udf/sklearn_train.py ./score-v1.joblib
pgvexec --profile ml --param model_path="$PWD/score-v1.joblib" -bail \
  -cmd '.read examples/batch_udf/sklearn_buffers.sql' \
  --parquet samples=features.parquet --write-parquet predictions.parquet \
  -c 'SELECT id, sklearn_predict_buffers(x::double precision,y::double precision) AS score
      FROM samples'
```

SQL prepares the features and the worker invokes `predict()` once per batch
with valid features. Missing features produce NULL predictions. Use `-csv`
or `-json` for text output, or `--read-csv samples=-` to read piped CSV. The
CLI's `-batch` flag controls prompts; vector batch size is set with SQL
`SET vexec.batch_rows=1024` (supported limits: 1024, 2048 and 4096).

For a persistent workspace, install the UDF once. The extension selection
and parameters are restored on later invocations:

```sh
pgvexec ./ml-workspace --profile ml --param model_path="$PWD/score-v1.joblib" -bail \
  -c '.read examples/batch_udf/sklearn_buffers.sql'
pgvexec ./ml-workspace --parquet samples=features.parquet -csv \
  -c 'SELECT id, sklearn_predict_buffers(x::double precision,y::double precision) AS score
      FROM samples'
```

The model file remains external to the workspace. The UDF loads it when
inference is requested. Select a new version with
`--param model_path=/models/score-v2.joblib`.

Each CLI invocation starts a new PostgreSQL process and loads its own model
cache. Process many files together with a Parquet glob or run several SQL
commands in one invocation to reuse that cache. Within a session,
`SET pgvexec.model_path='/models/score-v2.joblib'` changes the example's model
on its next call. Deploy a new artifact under a new path to refresh the
cache. Load trusted joblib artifacts built with the same package versions.

### ML Docker image

Build the [ML image](../../docker/simple/Dockerfile.ml) from the matching
[Parquet image and extension package](#build-the-docker-images). It includes
`vexec_cluster`, PL/Python, Debian's NumPy, SciPy, scikit-learn and
joblib packages, plus the SQL and training examples in `/opt/pgvexec/examples`.
The build prints their versions. Training in this image keeps them consistent
with inference. BLAS/OpenMP use one thread by default; override
`OPENBLAS_NUM_THREADS` and `OMP_NUM_THREADS` when appropriate.

The image also includes [`pg_knowledge_base`](https://github.com/igor-suhorukov/pg_knowledge_base)
and its Rust SPARQL engine. To query RDF, add `--extension pg_knowledge_base`
to your `pgvexec` command or run `CREATE EXTENSION pg_knowledge_base;` in
the target database. The SQL functions work without preloading the extension.

To work with [Lance datasets](https://github.com/igor-suhorukov/pg_lance_tam),
run `pgvexec --preload lance_tam --extension lance_tam` and create tables
with `USING lance`. On a PostgreSQL server, run `CREATE EXTENSION lance_tam;`
in the target database. New clusters initialized by the ML image preload
`lance_tam` for vexec batch reads and writes. For existing clusters, append
`lance_tam` to `shared_preload_libraries` and restart PostgreSQL.
On AMD64 the Lance engine targets Haswell-compatible CPUs. See the
[support ticket example](../../modules/vexec_cluster/README.md#analyze-support-tickets-with-lance-and-sparql)
for a query that joins Lance and SPARQL results and clusters embeddings.

```sh
docker build -f docker/simple/Dockerfile.ml -t pg_vexec:19-ml .

# Train as the host user so the resulting file belongs to that user.
docker run --rm --user "$(id -u):$(id -g)" --entrypoint python3 \
  -v "$PWD:/work" -w /work pg_vexec:19-ml \
  /opt/pgvexec/examples/sklearn_train.py /work/score-v1.joblib

# Export on stdout, letting the host shell create the output file.
docker run --rm --user postgres --entrypoint pgvexec \
  -v "$PWD:/work:ro" -w /work pg_vexec:19-ml \
  --profile ml --param model_path=/work/score-v1.joblib -bail \
  -cmd '.read /opt/pgvexec/examples/sklearn_buffers.sql' \
  --parquet samples=features.parquet --write-parquet - \
  -c 'SELECT id, sklearn_predict_buffers(x::double precision,y::double precision) AS score
      FROM samples' > predictions.parquet
```

The `postgres` user must be able to read the mounted directory, input files
and model. Use the same image digest for training and inference.

## Temporary and persistent workspaces

```sh
pgvexec                         # interactive, temporary workspace
pgvexec :memory: 'SELECT 6 * 7'   # one command, temporary workspace
pgvexec ./analysis -c 'CREATE TABLE results AS SELECT 42 AS answer'
pgvexec ./analysis -json -c 'SELECT * FROM results'
```

No path, an empty path, or `:memory:` creates a fresh cluster in a private
`/tmp` directory. PostgreSQL still uses files: `:memory:` means the workspace
is discarded at exit, rather than a promise that all data stays in RAM.
Durability settings are relaxed only for temporary workspaces.

A persistent path must be new, or an existing pgvexec workspace owned by the
current user with permissions 0700. It contains a `PGVEXEC` marker and a
`data/` PostgreSQL cluster. Existing arbitrary directories and PostgreSQL
clusters are rejected. One CLI process can use a persistent workspace at a
time; a second invocation fails without stopping the first server. A
remaining `postmaster.pid` also prevents opening the workspace until its
server is inspected.

The CLI stops and reaps its PostgreSQL child before removing temporary
storage. SIGINT cancels a running query and exits with 130; SIGTERM exits
with 143. A closed output pipe cancels execution and exits with 141. On
Linux, the server also requests a fast shutdown if its supervising CLI
dies. An uncatchable termination can leave temporary directories to remove
after verifying that the server stopped.

`-readonly` requires an existing persistent workspace and sets
`default_transaction_read_only=on` for the SQL session. This is a convenience
for avoiding accidental SQL writes: the server still updates its runtime
files, and a superuser SQL session can change the setting. It is not a
filesystem access restriction or an immutable database-file mode.

## Parameters and execution order

The command shape follows the DuckDB CLI:

```text
pgvexec [OPTIONS] [WORKSPACE|:memory:] [SQL]
```

Single and double leading hyphens are accepted. Value options also accept
`--option=value`. `--` ends option parsing. The optional second positional
argument is SQL to execute and exit.

| Options | Behavior |
| --- | --- |
| `-c SQL`, `-s SQL` | Execute SQL or dot commands and exit after processing arguments |
| `-cmd SQL` | Execute a command, then read stdin unless `-c`, `-s`, positional SQL or `-no-stdin` is present |
| `-init FILE` | Execute a startup script before command-line actions |
| `-no-init` | Skip the startup script; default file is `~/.pgvexecrc` |
| `-no-stdin` | Exit after processing arguments |
| `-csv`, `-json`, `-jsonlines` | CSV, JSON array, or one JSON object per line |
| `-list`, `-tabs`, `-ascii` | Delimited output; ASCII uses unit/record separators |
| `-line`, `-column`, `-table`, `-box`, `-duckbox` | Human-readable output |
| `-markdown`, `-html`, `-latex`, `-quote` | Markup or SQL-literal output |
| `-insert TABLE` | PostgreSQL INSERT statements for TABLE |
| `-header`, `-noheader` | Show/hide column names; JSON keys are always present |
| `-separator TEXT`, `-newline TEXT`, `-nullvalue TEXT` | Delimited output settings; CSV defaults to unquoted empty fields for NULL, other displays to `NULL` |
| `-bail`, `-echo` | Stop on the first error / echo executed SQL |
| `-batch`, `-interactive` | Disable/enable prompts |
| `-readonly` | Default SQL transactions to read-only |
| `-help`, `-version` | Print help/version without starting PostgreSQL |
| `--pg-bindir DIR` | PostgreSQL executable directory |
| `--param NAME=VALUE` | Pass named text values to UDFs before startup SQL; repeatable and saved with persistent workspaces |
| `--parquet TABLE=PATH` | Attach an external Parquet source as a temporary table |
| `--read-json TABLE=PATH` | Read a JSON object or array of objects into an inferred temporary table |
| `--read-jsonl TABLE=PATH` | Read JSONL/NDJSON objects into an inferred temporary table |
| `--read-csv TABLE=PATH`, `--read-tsv TABLE=PATH` | Load comma/tab-delimited CSV with automatic schema inference |
| `--input-header auto\|true\|false` | Input header handling; default `auto` |
| `--schema SQL` | Explicit new input table columns, for example `id text, amount numeric(12,2)` |
| `--null TEXT` | Input NULL marker, matched only in unquoted fields; default empty |
| `--output-format MODE` | Select any output mode, including `parquet` |
| `--write-parquet FILE` | Export one result as Parquet; `-` selects stdout |

Options and commands take effect in argument order. For example:

```sh
pgvexec -csv -c 'SELECT 42 AS hello' -json -c 'SELECT 84 AS world'
```

prints:

```text
hello
42
[{"world":84}]
```

The init script always runs first. The CLI does not read `.duckdbrc` or
`.psqlrc`. SQL statements are separated using PostgreSQL's string,
identifier, dollar-quote, and nested-comment rules. Statements separated by
semicolons are sent individually, so error handling and `-bail` apply to
each statement. Use explicit `BEGIN`/`COMMIT` for a shared transaction.
An unfinished final statement is submitted at EOF even without a semicolon.

Errors go to stderr and cause exit status 1, including when execution
continues. Invalid CLI parameters cause exit status 2. Startup and server
messages never enter the result stream. Consumers should check the exit
status because a failing query can already have produced some rows.

CSV, JSON, delimited, and markup outputs consume results one row at a time.
Aligned table modes spool rows to a temporary file to determine column
widths. JSON preserves built-in numeric and boolean values, JSON/JSONB, and
NULL; other PostgreSQL types, including arrays, use their PostgreSQL text
representation as JSON strings. Non-finite numbers are JSON strings.

## Files, stdin and SQL scripts

Attach a Parquet file, directory, glob or S3 URI without importing rows:

```sh
pgvexec --parquet 'events=./data/*.parquet' -json -c \
  'SELECT count(*) FROM events'

pgvexec --parquet 'events=s3://bucket/events/' -csv -c \
  'SELECT event_type, count(*) FROM events GROUP BY event_type'
```

The CLI uses `vexec_parquet.column_list()` to infer columns, then creates a
temporary table using the `vexec_parquet` access method and its `location`
option. File paths are resolved relative to the caller's directory, and
identifiers and locations are SQL-escaped. Table arguments are literal
unqualified identifiers, so names containing spaces or punctuation work.
S3 authentication and settings follow vexec_parquet's usual configuration.

`-` or `/dev/stdin` as a Parquet location spools stdin to a private seekable
file before opening it, because Parquet needs access to its footer. This
does not load the file into a PostgreSQL table.

CSV/TSV can infer columns, or use explicit PostgreSQL types with COPY:

```sh
cat sales.csv | pgvexec -csv \
  -cmd 'CREATE TEMP TABLE sales(region text, amount numeric)' \
  -c 'COPY sales FROM STDIN WITH (FORMAT csv, HEADER);
      SELECT region, sum(amount) FROM sales GROUP BY region'

pgvexec -c \
  'COPY (SELECT n FROM generate_series(1,10) AS t(n))
   TO STDOUT WITH (FORMAT csv, HEADER)' > numbers.csv
```

COPY TO STDOUT writes the PostgreSQL COPY bytes directly, independently of
the selected display mode. COPY FROM STDIN consumes the current input
stream. In a SQL script, a line containing `\.` terminates COPY input:

```sql
CREATE TEMP TABLE values_from_shell(n integer);
COPY values_from_shell FROM STDIN;
17
25
\.
SELECT sum(n) FROM values_from_shell;
```

Use `-c`/`-cmd` for SQL when stdin contains data, or redirect a SQL script
into the CLI when stdin contains SQL. They share a single stream.

## CSV/TSV input and NULL values

```sh
cat sales.csv | pgvexec --read-csv sales=- -csv -c \
  'SELECT region, sum(amount) FROM sales GROUP BY region'

cat sales.tsv | pgvexec --read-tsv sales=- -jsonlines -c \
  'SELECT * FROM sales'

cat sales.csv | pgvexec --schema 'id text, amount numeric(12,2)' \
  --read-csv sales=- -json -c 'SELECT * FROM sales'
```

`--read-csv` and `--read-tsv` create temporary tables. `.import FILE TABLE`
creates a persistent table when it is absent, inferring CSV for `.csv` and
tab-delimited CSV for `.tsv`. Existing tables keep their declared types;
`--schema` supplies column definitions for a new table. These explicit
schemas take precedence over inference. Input options apply to subsequent
read operations in command-line order.

In automatic header mode, an existing or explicitly declared table's column
names are compared with the first record. For an inferred table, a first
record consisting of nonempty text labels is treated as a header; obvious
numeric, date and boolean records are treated as data. Header detection is
necessarily ambiguous for all-text files. Set `--input-header false` for
headerless string data, or `--input-header true` to force a header. Without
a header, names are `column0`, `column1`, etc. `-header`/`--header` and
`-noheader` control output headers independently.

Inference examines all data records using PostgreSQL's input functions.
Candidates are `bigint`, exact `numeric(p,s)` (unconstrained `numeric` for
non-finite or exceptionally wide values), boolean, ISO date, ISO timestamp
and timestamptz, then text. NULLs do not influence the inferred type;
quoted empty strings are values and can make a column text. All-NULL or
header-only columns become text. Later mixed values widen to text without
discarding the original strings. Explicit PostgreSQL types also support
arrays, JSON, UUIDs and other types through their usual input functions.

CSV quoting applies to both comma and tab delimiters: double-quoted fields,
doubled quotes, embedded newlines, CRLF, UTF-8 BOM and a missing final
newline are supported. Backslashes remain literal. Ragged records and
malformed quotes are errors. Header names must be unique, nonempty and
within PostgreSQL's identifier length. An entirely empty input requires an
existing table or `--schema`. Imports use a transaction or caller savepoint,
so a parsing or conversion failure does not leave partial rows.

The default NULL convention matches PostgreSQL CSV COPY:

| CSV field | Value |
| --- | --- |
| Empty, unquoted | SQL NULL |
| `""` | Empty string |
| `NULL` or `"NULL"` | Text `NULL` |

`-csv` uses these same rules. For a custom marker, pass `-nullvalue TEXT` to
the writer and `--null TEXT` (or `.import --null TEXT`) to the reader. A
non-NULL string equal to the marker is always quoted, preserving the
distinction. Markers cannot contain the delimiter, quotes or newlines.
Terminal/table formats still display SQL NULL as `NULL` by default.

## Parquet output

```sh
pgvexec --parquet sales=sales.parquet --write-parquet totals.parquet -c \
  'SELECT region, sum(amount)::numeric(20,2) AS total FROM sales GROUP BY region'

cat sales.csv | pgvexec --read-csv sales=- --output-format parquet -c \
  'SELECT * FROM sales' > result.parquet

cat sales.tsv | pgvexec --read-tsv sales=- --write-parquet - -c \
  'SELECT * FROM sales' | pgvexec --parquet sales=- -json -c \
  'SELECT count(*) FROM sales'
```

`.mode parquet` also selects Parquet output. One result set is allowed per
invocation; setup statements may precede it. `--write-parquet FILE` writes
a private temporary file beside the destination and renames it only after
the result succeeds. A failed query preserves an existing destination.
`--write-parquet -` and `--output-format parquet` write binary Parquet to
the current output stream without seeking. As with other shell output,
stdout cannot be rolled back on a late error; check exit status/`pipefail`.
Use SELECT as the export query; SQL COPY TO STDOUT sends its own raw bytes.

The Arrow writer buffers up to 65,536 rows or approximately 64 MiB of input
text per batch, uses Zstandard compression and preserves the schema for an
empty result. It exports:

| PostgreSQL result type | Parquet/Arrow representation |
| --- | --- |
| Integers, boolean, real, double precision | Corresponding typed values, including float NaN/infinity |
| `numeric(p,s)` with supported nonnegative scale, precision up to 76 | Decimal128 or Decimal256 |
| Unconstrained or wider numeric | Exact PostgreSQL text; cast to a supported `numeric(p,s)` for decimal output |
| Date, time, timestamp, timestamptz | Date32, Time64[us], Timestamp[us], UTC Timestamp[us] |
| Text, varchar, bpchar | UTF-8 string |
| bytea | Binary |
| UUID | UUID logical type |
| JSON/JSONB | JSON logical type |
| Other result types without a direct mapping, including arrays | PostgreSQL text representation |

Parquet column names must be unique; assign SQL aliases when necessary.
Use ISO date/time output (the CLI default). Non-finite dates and decimal
NaN have no corresponding Arrow representation; cast such columns to text.
Domains follow the type reported in PostgreSQL's result metadata.

## JSON and JSONL input

Read JSON from a file or pipe without specifying column types:

```sh
pgvexec --read-json sales=sales.json -json -c \
  'SELECT region, sum(amount) FROM sales GROUP BY region'

cat sales.jsonl | pgvexec --read-jsonl sales=- -csv -c \
  'SELECT region, sum(amount) FROM sales GROUP BY region'
```

`--read-json` accepts one object or an array of objects, including formatted
documents spanning multiple lines. `--read-jsonl` accepts one object per
line, with blank lines ignored, CRLF supported, and no final newline
required. `-` and `/dev/stdin` select stdin. Both options create a temporary
table. The output options `-json` and `-jsonlines` remain independent of the
input format.

The CLI streams documents into a temporary `jsonb` column over COPY, then
uses PostgreSQL's [JSON functions](https://www.postgresql.org/docs/19/functions-json.html),
including `jsonb_array_elements`, `jsonb_each`, and `jsonb_populate_record`,
to expand records and perform type conversions. It has no client JSON
parser or additional JSON library dependency. Input uses PostgreSQL's
UTF-8 JSON and numeric limits; one JSON document must fit in a PostgreSQL
JSONB value, while JSONL loads one document per line.

Inference examines all records and takes the union of their keys. Columns
are ordered by key using the C collation. Missing fields and JSON nulls
become SQL NULL. Types are inferred as follows:

| Observed non-null values | PostgreSQL type |
| --- | --- |
| Integers within the signed 64-bit range | `bigint` |
| Other numbers, or a mixture of integers and decimal numbers | `numeric` |
| Booleans | `boolean` |
| Strings | `text` |
| Objects, arrays, or a mixture of value types | `jsonb` |
| Only null values | `text` |

Numbers retain PostgreSQL numeric precision. Nested objects and arrays
remain JSONB values usable with `->`, `->>`, JSON paths and other PostgreSQL
functions. Dates remain text during inference; an existing typed target can
convert JSON strings to dates, timestamps and other PostgreSQL types.

For persistent imports, use `.import`:

```sh
pgvexec ./analysis -cmd '.import sales.json sales --json' -no-stdin
pgvexec ./analysis -cmd '.import more.jsonl sales --jsonl' -no-stdin

cat sales.jsonl | pgvexec ./analysis \
  -cmd '.import - sales --jsonl' -json -c 'SELECT * FROM sales'
```

`.import` detects `.json`, `.jsonl` and `.ndjson` filename extensions.
`--json`, `--jsonl` and `--ndjson` explicitly select a format. An absent
destination is created with inferred columns and the default table access
method. An existing destination receives rows by column name through
`jsonb_populate_record`: extra input keys are ignored, missing fields become
NULL, and PostgreSQL checks types and constraints. Generated columns and
ALWAYS identity columns are filled by PostgreSQL. Column defaults do not
replace missing fields mapped to NULL.

Each JSON import is atomic. It uses its own transaction, or a savepoint
inside a caller's transaction, so malformed JSON or a conversion error
does not leave partial rows or an incomplete target table. Internal staging
tables are removed. Imports do not consume `.once` or print internal query
results.

Inferred tables require at least one named field. Empty arrays, empty JSONL
streams and objects without fields can be imported into a declared target
but cannot supply a new schema. Top-level scalars, arrays containing scalar
elements, empty field names and field names exceeding PostgreSQL's
identifier length are rejected. CSV header/delimiter/skip options do not
apply to JSON.

## Dot commands

Dot commands occupy a line starting with `.`. Arguments support single or
double quotes; unquoted/double-quoted backslash escapes include `\n`, `\r`,
and `\t`. No shell expansion takes place.

```text
.help
.quit [CODE]                  .exit [CODE]
.version                      .show
.mode MODE [INSERT_TABLE]      .headers on|off
.separator COL [ROW]           .nullvalue TEXT
.bail on|off                  .echo on|off
.timer on|off
.read FILE                    .cd DIRECTORY
.output [FILE|stdout]          .once FILE
.print TEXT...
.open [--readonly] [WORKSPACE|:memory:]
.tables [LIKE_PATTERN]         .schema [LIKE_PATTERN]
.databases
.parquet TABLE PATH
.json TABLE PATH               .jsonl TABLE PATH
.csv TABLE PATH                .tsv TABLE PATH
.import FILE TABLE [--csv|--tsv|--parquet|--json|--jsonl|--ndjson] [--skip 0|1]
                   [--header auto|true|false] [--delimiter CHARACTER]
                   [--schema SQL] [--null TEXT]
```

`.parquet` creates a temporary external table; `.json` and `.jsonl` load
inferred temporary tables. `.import ... --parquet`
copies rows into an existing table, or creates a persistent table using
`vexec_parquet` when the target is absent. The `.parquet` extension of an
input filename selects Parquet automatically. CSV/TSV imports infer a
missing table's schema and preserve an existing table's types. `--skip 1`
or `--header true` consumes a header record; `--header false` keeps it as
data. `-` and `/dev/stdin` read from stdin.

`.once` redirects the next SQL command's output and then returns to the
previous output destination. `.read` supports up to 16 nested scripts.
`.schema` shows column definitions and access methods, rather than a
complete restorable dump with constraints, defaults, indexes or partition
bounds. Use PostgreSQL's `pg_dump` when a full database dump is needed.

## Compatibility boundaries

The SQL dialect is PostgreSQL. DuckDB SQL such as `FROM 'data.parquet'`,
`read_parquet()` with an inferred return type, and `INSTALL`/`LOAD` is not
rewritten. Use `--parquet` or `.parquet`, then ordinary PostgreSQL SQL.

Workspace paths refer to directories, not DuckDB database files. Display
modes `box`, `duckbox`, and `table` currently share an ASCII table renderer;
they do not reproduce DuckDB's styling, type row or truncation. The prompt
uses line input without DuckDB's completion or syntax highlighting. Dot
command abbreviations are not supported.

Unimplemented options, including DuckDB UI, Quack serving, storage-version,
unsigned extensions and safe-mode options, fail explicitly. The CLI runs
SQL with the current OS user's abilities; `-safe` is not emulated.

## Verify

With PostgreSQL 19 and both extensions installed:

```sh
make PG_CONFIG=/path/to/postgresql19/bin/pg_config test-cli
```

The Python integration suite checks real SQL execution, output formats,
COPY, quoting, script handling, persistence, workspace locking, signals,
pipe closure, startup failure cleanup, CSV/TSV and JSON/JSONL inference,
explicit schemas, NULL round-trips, atomic imports and vectorized plans.
Extension tests cover profiles, aliases, generic extensions, preloads,
configuration validation/persistence, read-only reopening, `.open`, version
diagnostics, and missing-dependency failures before reading stdin. Optional
extension tests skip when their control files are not installed; the full
image smoke tests require all profiles to work.
With `pyarrow` installed it also checks independent Parquet fixtures,
typed and empty exports, multiple batches, stdout, and atomic publication
on query failure. These export tests require the output module built with
`WITH_PARQUET=1`. No network is needed.

## Lakekeeper Lance tables

`pgvexec-lance` needs Python 3, `pgvexec` on PATH and the Lance extension
from the ML image. Supply one bearer token on stdin from a secret provider
or set `LAKEKEEPER_TOKEN` in a private environment. Use a warehouse UUID
and a trusted S3 root. For S3-compatible storage pass `--endpoint` as
an HTTPS origin. Loopback HTTP is available for local tests.

```sh
pgvexec-lance --catalog https://catalog.example.org \
  --warehouse 3bb017d9-103f-4147-9e11-b08b403817d0 \
  --root s3://analytics/warehouse --region us-east-1 \
  support.embeddings -c 'SELECT count(*) FROM dataset'
```

Each invocation loads the registered table through the Generic Table API,
requires a single matching S3 session and launches an ephemeral PostgreSQL
cluster. The Lance table `dataset` is read-only. The child receives temporary
AWS credentials in its environment, never the catalog bearer or credentials
in SQL. Run trusted SQL only as a dedicated OS user. This local CLI provides
no SQL sandbox and the session is not refreshed. To run the isolated live
test, set `VPQ_OPENFGA=1` and `VPQ_LANCE_IMAGE` to a local ML image when
running `test/vexec/catalogs-live.sh`.
