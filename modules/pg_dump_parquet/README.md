# pg_dump_parquet

`pg_dump_parquet` builds PostgreSQL 19's `pg_dump` with two additional
output formats, verification and recovery commands. It connects to PostgreSQL as a
client. The source and destination servers need no pg_vexec extension.

| What you want to do | Command |
| --- | --- |
| Write a regular PostgreSQL archive | `pg_dump_parquet -Fc -f shop.dump shop` |
| Export the database as Parquet | `pg_dump_parquet -Fparquet -j4 -f shop-pq shop` |
| Save just the database definitions | `pg_dump_parquet -Fparquet --schema-only -f shop-schema shop` |
| Export the database as Iceberg to S3 | `pg_dump_parquet -Ficeberg -j4 -f s3://my-bucket/shop/2026-12-31 shop` |
| Export one Parquet file with SQL companions | `pg_dump_parquet -Fparquet -t public.orders -f orders.parquet shop` |
| Recover a columnar export | `pg_dump_parquet --restore -f shop-pq -d shop_copy` |
| Verify a complete export without a PostgreSQL server | `pg_dump_parquet --verify -f shop-pq` |

For normal plain, custom, tar and directory output, use the usual
`pg_dump` options, `psql` and `pg_restore`. The default is plain SQL.
`--version` reports the upstream `pg_dump` version.

## Build and install

Use a POSIX system with GNU Make, a C compiler, `patch`, PostgreSQL 19
development files (including `libpgfeutils`), and matching PostgreSQL
source. The build patches private copies of [pg_dump.c](pg_dump.patch)
and [pg_dumpall.c](pg_dumpall.patch) and compiles the other dump sources
unchanged.
PostgreSQL code retains the license in the source tree's `COPYRIGHT`.

From the repository root, set the two PostgreSQL paths and build the client.

```sh
export PG_CONFIG=/usr/local/pgsql/bin/pg_config
export PG_SRC=/path/to/postgresql-19
make -j4 pg_dump_parquet
export PATH="$PWD/modules/pg_dump_parquet:$PATH"
```

For a permanent install, `make install-pg_dump_parquet` puts the binary
and its companion `pg_dump_parquet_io/` directory together in the PostgreSQL
binary directory. Use `bindir=/another/directory` or `DESTDIR` for staging.
The install also places `LICENSE`, `NOTICE` and the PostgreSQL source tree's
`COPYRIGHT` in `$(pg_config --sharedir)/pg_dump_parquet/`.
Run `make clean-pg_dump_parquet` before changing PostgreSQL installations.

Only the extra formats, verification and recovery need Python. Use a virtual environment
with Python 3.11 or later and keep its `python3` on `PATH` while running the
client. The companion starts with `python3 -I`. PyArrow handles Parquet
and S3, PyIceberg writes and reads snapshots, and Psycopg 3 streams rows
to the destination.

```sh
python3 -m venv /tmp/pg-dump-env
. /tmp/pg-dump-env/bin/activate
python3 -m pip install -r modules/pg_dump_parquet/requirements.txt
pg_dump_parquet --help
pg_dump_parquet --restore --help
pg_dump_parquet --verify --help
```

## Export a consistent snapshot

The normal `pg_dump` connection establishes a read-only, repeatable-read
transaction. The new formats reuse its table selection, catalog queries,
locks and COPY statements. With `-j`, PostgreSQL's dump workers import the
same snapshot. Each worker streams a table at a time. More jobs help when
there are multiple tables or partitions.

To use the snapshot of another transaction, keep that session open.
For example, in `psql` connected to `shop`, run

```sql
BEGIN ISOLATION LEVEL REPEATABLE READ, READ ONLY;
SELECT pg_export_snapshot();
```

In a shell, substitute the returned snapshot ID. Both commands below will
see the same committed rows even if other sessions write between them.

```sh
snapshot='00000003-0000001B-1'
pg_dump_parquet --snapshot="$snapshot" -Fparquet -j4 -f shop-pq shop
pg_dump_parquet --snapshot="$snapshot" -Ficeberg -j4 -f shop-ice shop
```

Then `COMMIT` in `psql`. PostgreSQL rejects expired snapshots.
`--serializable-deferrable` is also supported. Sequence counters have
PostgreSQL's normal non-transactional semantics.

- Use `-n`, `-t`, `-T`, `--table-and-children`, `--exclude-table-data`,
  `--filter`, `--role` and `--enable-row-security` as with `pg_dump`.
  Partitions are separate tables. `-t` alone selects only the named
  relation. Generated columns are recomputed on recovery.
- `-a` exports data for existing tables. By default the export includes
  SQL for the selected schema objects, sequences, indexes and constraints.
  A partial selection can depend on objects outside the selection.
- Use a new local path or S3 prefix with `-f` for a new export. Local writes
  are synced unless `--no-sync` is set. An Iceberg append or overwrite can
  update a previous export.

### Machine-readable progress

Add `--progress-json` to a Parquet or Iceberg export, verification or
restore command to write one JSON object per line to stdout. Diagnostics
stay on stderr.

```sh
pg_dump_parquet -Fparquet -j4 --progress-json -f shop-pq shop
pg_dump_parquet --verify --progress-json -f shop-pq
pg_dump_parquet --restore --progress-json -f shop-pq -d shop_copy
```

```jsonl
{"event":"table","relation":["public","orders"],"rows":120}
{"event":"complete","format":"parquet","tables":1,"rows":120,"large_objects":null}
```

The optional `large_objects` event reports the saved layout and size.
Each `table` event identifies a source relation on export or a destination
on restore. Parallel exports report tables in completion order. For an
Iceberg append, row counts include the prior rows in the resulting snapshot.
Individual events can precede a later error. Wait for `complete` and a zero
process exit status before accepting the result. The final event follows
export publication, successful verification or database commit. A lost
connection or missing final event leaves the commit outcome uncertain.

### Parquet encoding and file sizes

The same controls apply to Parquet files in both formats. Options apply to
every selected table. Use `-t` when specifying columns unique to one table.

| Option | Behavior |
| --- | --- |
| `-Z`, `--compress` | `none`, `gzip[:level]`, `lz4`, `zstd[:level]`, `snappy`, `brotli[:0–11]`. Default `zstd:1`. Available codecs depend on the build. |
| `--parquet-row-group-size=128MB` | Group rows by approximate Arrow data size. By default each COPY batch forms a row group, up to 65,536 rows or about 8 MiB of CSV. |
| `--parquet-page-size=1MB` | Set the Parquet writer's target encoded data page size. Defaults to Arrow's setting. |
| `--parquet-dictionary=on` | Enable dictionary encoding. Default `off` uses delta encoding for integer and temporal columns. |
| `--parquet-bloom-filter=id,account_id` | Write native Parquet Bloom filters on the listed columns. Repeatable. Excludes booleans. Defaults to no filters. |
| `--target-file-size=512MB` | Split table data into files by approximate uncompressed Arrow size. Requires a directory or prefix. |

Sizes accept positive byte counts or binary multiples such as `4KB`, `128MB`
or `1GB`. Variable-length rows, partition boundaries and compression affect
the actual file sizes. A single row is never split. Sorting and partitioning
buffer a chunk per worker. Other exports stream row groups directly to the
file.

```sh
pg_dump_parquet -Fparquet -t public.orders -f orders-pq shop \
  -Zsnappy --target-file-size=256MB --parquet-row-group-size=32MB \
  --parquet-page-size=1MB --parquet-dictionary=on --parquet-bloom-filter=id
```

### Iceberg layout and updates

```sh
pg_dump_parquet -Ficeberg -f orders-ice -t public.orders shop \
  --iceberg-version=2 --partition-by='days(created_at),bucket(8,customer_id)' \
  --sort-by='customer_id,created_at desc' --target-file-size=128MB \
  -Zbrotli:4 --iceberg-tag=initial --iceberg-property=owner=reporting

pg_dump_parquet -Ficeberg -f orders-ice -t public.orders shop \
  --write-mode=overwrite --iceberg-branch=review
```

- `--iceberg-version=1` or `2` selects the table format on creation. The
  default is v2. `--iceberg-property=KEY=VALUE` is repeatable and sets
  Iceberg table metadata. Use the explicit writer options above to
  configure the Parquet encoder. Keep credentials out of table properties.
- `--partition-by` takes a comma-separated list of column names or
  `identity(col)`, `years(col)`, `months(col)`, `days(col)`, `hours(col)`,
  `bucket(N,col)` and `truncate(N,col)` transforms. Use exact column names.
  `--sort-by` takes column names with optional `asc` or `desc`. The writer
  sorts each file with nulls last and records the ordering in both formats.
  For partitioning or sorting, the writer processes chunks of 128 MiB by
  default and emits one file per nonempty partition in each chunk.
- `--write-mode=create` requires new tables. `append` adds **all selected
  rows** to the target snapshot, including duplicates. A repeated full
  export can violate primary keys during recovery. Use `overwrite` for
  full refreshes. It replaces the branch's data in a new snapshot.
  Earlier snapshots remain readable until expired by the table owner.
  Updates inherit the existing version, schema, partition spec and sort
  order. Changing the layout or evolving a schema requires a new export.
- `--iceberg-branch=NAME` selects the branch to update. A new branch starts
  from `main`. On creation both point to the first snapshot. The default
  branch is `main`. `--iceberg-tag=NAME` adds a new tag to the result.
  An existing tag cannot be reused.
- With `--iceberg-catalog=local` (the default), tables live under `-f` on
  local storage or S3. To update, reuse the same path and table selection.
  The new recovery manifest is published after every table succeeds.
  Local updates take an exclusive directory lock. Use a single writer for
  each S3 prefix. Failed writes may leave unreferenced files.

### REST catalogs and Lakekeeper

`--iceberg-catalog=rest` and `--iceberg-catalog=lakekeeper` use the Iceberg
REST API. Supply `--catalog-uri` without the trailing `/v1` and optionally
`--catalog-warehouse`. The default namespace is the source PostgreSQL
schema. `--catalog-namespace` overrides it for all selected tables. The
catalog chooses the storage locations and must support staged creation.
`-f` holds the recovery manifest and SQL scripts locally or on S3.

```sh
pg_dump_parquet -Ficeberg -t public.orders -f orders-plan shop \
  --iceberg-catalog=lakekeeper --catalog-uri=https://lake.example/catalog \
  --catalog-warehouse=demo --catalog-namespace=sales --iceberg-tag=baseline
pg_dump_parquet --restore -d shop_copy -f orders-plan \
  --iceberg-catalog=lakekeeper --catalog-uri=https://lake.example/catalog \
  --catalog-warehouse=demo
```

For authenticated catalogs, supply `PG_DUMP_PARQUET_CATALOG_TOKEN` or the
OAuth settings `PG_DUMP_PARQUET_CATALOG_CREDENTIAL` (client ID and secret
separated by a colon), `PG_DUMP_PARQUET_CATALOG_OAUTH2_SERVER_URI` and
optional `PG_DUMP_PARQUET_CATALOG_SCOPE` in the environment. Catalog
credentials are excluded from the manifest. Repeat the catalog connection
options on restore to obtain fresh storage credentials. Direct access to
the saved metadata files also works with independent storage credentials.

Catalog updates can target existing tables with a new manifest path or
reuse the matching manifest. COPY must finish successfully for every
table before catalog commits start. Each table commits independently.
If a later commit fails, check the catalog before retrying an append.

### Files and S3

A directory or S3 prefix contains plain UTF-8 SQL scripts and external
table data. A typical full Parquet backup with large objects and
`--include-globals` looks like this.

```text
shop-pq/
├── _pg_dump.json
├── pre-data.sql
├── post-data.sql
├── globals.sql
├── large_objects.parquet
└── public/
    ├── customers.parquet
    └── orders.parquet
```

- `pre-data.sql` contains session settings, schemas, types, functions,
  tables and other definitions required before loading rows.
- `post-data.sql` contains sequence values, indexes, constraints, triggers,
  grants and other statements that follow the data.
- If PostgreSQL emits commands at a particular table's load boundary,
  such as an owner switch or trigger control, `before-00000.sql` and
  similar numbered files preserve the exact order. These are optional.
- `globals.sql` holds roles and tablespaces when requested.
- With a file size target, Parquet writes `schema/table/part-*.parquet`.
  Iceberg stores data, Avro manifests and metadata JSON for each table.

Both formats publish `_pg_dump.json` last. Version 5 contains file
references, checksums and data mappings, including original identifiers, column order,
row counts, optional partition targets and Iceberg snapshot references.
The loader quotes the identifiers to build each `COPY` command. Recovery
still reads versions 1–4 with embedded SQL. Iceberg updates give the new
scripts unique filename prefixes so earlier manifests keep working.

A path ending in `.parquet` selects one table. For `orders.parquet`, the
loader finds `orders.parquet.pre-data.sql` and `orders.parquet.post-data.sql`
beside the data file. Its footer holds the same reference information as
a directory manifest. Keep these companions for schema recovery. You can
use the data file alone with `--restore -t` into an existing table.

Unusual identifiers are encoded as `~` followed by UTF-8 hex in path
components. Keep the complete export together. Iceberg uses absolute file
and S3 locations, so its files must remain at their original paths.

Use an existing bucket and the AWS SDK credential chain, such as an IAM
role or `AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY` and an optional
`AWS_SESSION_TOKEN`. Set `AWS_REGION` or `AWS_DEFAULT_REGION` for the
bucket. For an S3-compatible service, set `AWS_ENDPOINT_URL_S3` or
`AWS_ENDPOINT_URL`. Keep credentials out of the URI.

```sh
export AWS_REGION=us-east-1
pg_dump_parquet -Fparquet -j4 -f s3://my-bucket/shop/pq-001 shop
pg_dump_parquet -Ficeberg -j4 -f s3://my-bucket/shop/ice-001 shop
createdb shop_copy
pg_dump_parquet --restore -d shop_copy -f s3://my-bucket/shop/ice-001
```

Use a unique prefix for each new export. S3 has no transaction across objects. Do
not run simultaneous exports to the same destination. An interrupted
export may leave objects behind. Check the exit status and the completion
manifest before consuming a directory export.

### PostgreSQL large objects

Full Parquet and Iceberg exports include PostgreSQL large objects by
default. The client streams them from the same database transaction as
the table rows. Tables keep their OID references. Regular `bytea` columns
stay in their Parquet files.

Use `-b` or `--large-objects` to include all large objects with a table or
schema selection. `-B` or `--no-large-objects` skips them. Use a directory
or S3 prefix to keep both the payloads and the rows referencing them.

The default on both local storage and S3 is **one row per OID** in a
dedicated table. Each row holds metadata and the original bytes, including
a zero-length binary value for an empty object. The table is recorded in
the `large_objects` section of `_pg_dump.json`. Recovery uses it to recreate
PostgreSQL large objects with their original OIDs.

```sh
pg_dump_parquet -Fparquet -t public.documents -b -Zzstd:5 -f docs-pq shop
pg_dump_parquet -Ficeberg -t public.documents -b -Zsnappy --iceberg-tag=initial \
  -f s3://my-bucket/documents shop
pg_dump_parquet --restore -f s3://my-bucket/documents -d shop_copy
```

| Format | Default large-object table |
| --- | --- |
| Parquet | `large_objects.parquet`, or `large_objects/part-*.parquet` with `--target-file-size` |
| Iceberg | A separate Iceberg table under `large_objects/` with Parquet data and its own snapshot history |
| Iceberg REST or Lakekeeper | The catalog manages `pg_dump_parquet.large_objects`. Use `--catalog-namespace` to override the namespace for all tables. |

The table uses the same compression, dictionary encoding, page size, row
group size and file size options as the other tables. Iceberg version,
properties, branch and tag settings also apply. When exporting ordinary
tables alongside large objects, Bloom filters, partition transforms and
sort keys apply to matching large-object columns. The ordinary tables must
still support all requested column names.

| Column | Meaning |
| --- | --- |
| `oid` | Original PostgreSQL OID stored as a signed 64-bit integer to cover the full unsigned 32-bit range |
| `size`, `sha256` | Byte count and lowercase SHA-256 digest of the raw payload |
| `owner`, `acl` | Role name and PostgreSQL ACL array in text form. A null ACL indicates default or omitted grants |
| `acl_sql` | Grant and revoke commands generated by PostgreSQL for this OID |
| `comment`, `security_labels` | Comment and a list of provider and label pairs |
| `payload` | Non-null binary contents without hex or base64 encoding |

Each Iceberg update replaces the large-object rows on the selected branch,
even when `--write-mode=append` appends ordinary table rows. This keeps
one row per OID and removes deleted objects. Use `overwrite` for a complete
refresh of tables that reference those OIDs. Restoring an Iceberg branch
or tag selects that reference on the large-object table too. The loader uses
the SQL scripts referenced by the recovery manifest.

A single binary value must fit in memory during export and in one Parquet
page. The client rejects objects over 2,147,483,647 bytes. For very large
objects or limited memory, choose a streaming layout.

| Export option | Layout on either storage backend |
| --- | --- |
| `--large-object-layout=table` | Default for both formats. `auto` also selects this layout. |
| `--large-object-layout=archive` | One PostgreSQL custom archive, `large_objects.dump`. Requires `/dev/fd` and works with `pg_restore`. |
| `--large-object-layout=objects` | Raw `large_objects/<oid>.bin` files and a Parquet index at `large_objects/metadata/index.parquet`. The index has an unsigned 32-bit OID and a relative `path` in place of `payload`. |

For the two streaming layouts, Iceberg updates write a new archive or a
new `large_objects/<uuid>/` directory. Recovery uses the version named by
the manifest, including when restoring a historical Iceberg reference.

Recovery detects all three layouts, including earlier local and S3 backups.
The table and index honor `--no-owner`, `--no-privileges`, `--no-comments`
and `--no-security-labels`. Recovery checks payload lengths and SHA-256
digests for these two layouts. Checksums detect corruption and do not
authenticate a backup. Missing or damaged payloads and OID conflicts
fail the database transaction. `--restore -B` skips large objects. With
`--restore -t`, add `-b` to include them.

### Roles and tablespaces

Cluster objects are optional on both export and restore. The client reuses
PostgreSQL's `pg_dumpall` routines on the dump connection. With these
options a directory or S3 prefix also contains `globals.sql`. A final SQL
comment in this file records the saved sections and statement byte offsets
used for selective recovery. Leave this generated script unchanged.

| Option | Export | Restore |
| --- | --- | --- |
| `--include-globals` | Save roles and tablespaces | Apply all saved cluster objects |
| `--include-roles` | Save role attributes, memberships, settings and parameter grants | Create missing roles, update existing roles and apply grants |
| `--include-tablespaces` | Save tablespace definitions, owners, settings and grants | Create tablespaces and apply settings and grants |
| `--no-role-passwords` | Omit password hashes and read `pg_roles` instead of `pg_authid` | Leave existing passwords unchanged and create new roles without passwords |
| `--tablespace-mapping=OLD=NEW` | — | Change one absolute server path, repeatable |

```sh
pg_dump_parquet -Fparquet -j4 -f shop-backup shop \
  --include-globals --no-role-passwords

createdb -T template0 shop_copy
pg_dump_parquet --restore -d shop_copy -f shop-backup \
  --include-globals --tablespace-mapping=/mnt/fast=/srv/postgres/fast
```

Use mappings only for paths in the source export. Escape a literal `=` in
the old path as `\=`. Before recovery, create each new directory on the
**database server**, empty and owned by the PostgreSQL operating system
user. An existing tablespace with the same name must already point to the
requested path. To omit table placement from the database SQL, use
`--no-tablespaces` when dumping.

**Cluster-wide changes affect other databases.** Use a trusted backup
and a sufficiently privileged account, normally a superuser. Roles are
applied first in their own transaction, including `ALTER ROLE` for roles
already present. Each `CREATE TABLESPACE` runs outside a transaction as
required by PostgreSQL. Those changes persist if database recovery later
fails. Without a cluster restore option the client skips `globals.sql`.

When exporting roles, the default includes password hashes. Protect the
entire backup, including access to the S3 prefix. Local sidecar files
are created with owner-only permissions. Iceberg updates use a new
filename for each globals script. Repeat the desired options on each dump.

## Verify a backup

Use `--verify` as the first argument. Verification reads the entire saved
export without connecting to PostgreSQL or executing saved SQL. It accepts
a directory, S3 prefix or single Parquet file with its SQL companions.
For REST-managed Iceberg tables supply the same catalog options as on restore.

```sh
pg_dump_parquet --verify -f shop-pq
pg_dump_parquet --verify -f s3://my-bucket/shop/ice-001
```

Success prints a JSON object with `verified`, `format`, `tables`, `rows`,
`large_objects`, `globals` (whether globals are saved) and `checksums`
(number of verified file digests). Errors go to stderr and return a nonzero
exit status. From Python use `pg_dump_parquet_io.verify(path, progress=print)`.
It returns the same dictionary and raises an exception on failure. Its
callback and catalog arguments match `restore_into`.

Verification checks the recovery scripts, globals index, table identifiers,
column lists, file readability and row totals. It decodes large object
archives or checks each indexed or table payload against its length and
SHA-256 digest. For Iceberg it reads the exact saved snapshot and verifies
the table UUID.

New exports record SHA-256 digests for SQL scripts, large object indexes
and archives, and the data files written under a directory or S3 prefix
or by an Iceberg commit. Verification reads those files once for the digest
and again for decoding. Standalone Parquet files use page checksums for
their own data because their manifest is embedded in the footer. Older
exports and inherited Iceberg files in an append may lack digests.
They still undergo the applicable structural and row checks.

Run verification separately before loading an immutable backup. Normal
restore still accepts edited SQL companions. Checksums cannot authenticate
an untrusted backup or establish that its SQL will run on the target.
Use a test restore to check extension availability, ownership and SQL.

## Recover a database

Start with an empty database and the required extensions available on
the target. Supply roles and tablespaces in advance or restore them with
the options above. Use `-O -x` at export to omit
ownership changes and grants when moving between environments.
**Restore only trusted exports.** Recovery executes SQL saved from the
source database, including function definitions and other schema code.

```sh
createdb -T template0 shop_copy
pg_dump_parquet --restore -d shop_copy -f shop-pq
```

`--restore` must be the first argument. `-d` accepts a database name or
libpq connection string. Use `-h`, `-p`, `-U`, libpq environment variables
or a password file to connect. Recovery detects the format. Optional `-F`
checks that the supplied format matches.

The loader checks the required SQL files, runs the pre-data script,
streams each table with `COPY FROM STDIN`, verifies columns and row counts,
and executes the post-data script. It runs any numbered scripts immediately
before their table loads. One transaction covers database objects and data.
A failed load rolls back transactional changes. As in PostgreSQL generally,
updates to existing sequence counters via `setval` are not rolled back.

### Restore in a caller's transaction

The installed `pg_dump_parquet_io` package lives beside the executable.
Put that parent directory on the Python import path. In a source checkout
use `modules/pg_dump_parquet`. Use a dedicated Psycopg 3 connection with
UTF-8 client encoding. Saved SQL can change session settings such as
`search_path`. Only load trusted backups.

```python
import psycopg
from pg_dump_parquet_io import restore_into

with psycopg.connect("dbname=shop_copy") as conn:
    with conn.transaction():
        result = restore_into(conn, "shop-pq", progress=print)
        # Run any additional checks before leaving the transaction.
        print(result["tables"], result["rows"])
```

`restore_into` never commits, prepares, rolls back or closes the connection.
It accepts an active transaction (including one started by `tpc_begin`)
or an idle connection with autocommit disabled. The latter starts a
transaction implicitly. The caller must roll back on **any** exception,
including file errors and progress callback failures. An idle autocommit
connection is rejected. Roles and tablespaces are always skipped. Provision
them separately before loading the database.

The optional callback receives a dictionary after the large objects and
after each table, with `event` set to `large_objects` or `table`. A table
event includes the destination `relation` as a list of identifiers and the
number of `rows` loaded. The return value contains `format`, `tables`, `rows`
and `large_objects`. The last is `None` or a dictionary with `layout`, `bytes`
and, for table and object layouts, `count`. Archive bytes measure the
encoded archive. Progress and totals describe work in the open transaction.

Use `data_only=True` or `table="public.orders"` for the equivalent of
`-a` or `-t`. Set `large_objects=False` to skip them or `True` to include
them with a table selection. The optional `iceberg_catalog`, `catalog_uri`,
`catalog_warehouse` and `catalog_namespace` arguments use the corresponding
CLI settings. Full exports use the saved Iceberg snapshot IDs.

### Manual and selective loads

For a new local export with no numbered scripts, you can also run the
database scripts directly with `psql`. Use an empty target with all required
roles and tablespaces. Each command below commits separately. Use the single
`--restore` invocation above for transactional recovery.

```sh
psql -X -v ON_ERROR_STOP=1 -d shop_copy -f shop-pq/pre-data.sql
pg_dump_parquet --restore -a -d shop_copy -f shop-pq
psql -X -v ON_ERROR_STOP=1 -d shop_copy -f shop-pq/post-data.sql
```

To append into existing tables and skip all database scripts, use `--restore -a`.
Use `-t` to load a single Parquet file or a standalone Iceberg metadata
file into a named existing table. This also works for third-party files
with compatible scalar columns. `-t` accepts a literal SQL identifier,
including schema qualification and double quoting. The loader matches
columns by name and never truncates the target.

```sh
pg_dump_parquet --restore -a -d staging -f shop-pq
pg_dump_parquet --restore -d staging -t public.orders -f orders.parquet
pg_dump_parquet --restore -d staging -t public.orders \
  -f s3://my-bucket/warehouse/orders/metadata/00001-example.metadata.json
```

A standalone Iceberg file uses its current snapshot unless
`--snapshot-id NUMBER` is provided. A complete export uses the exact
Iceberg snapshots recorded in its manifest. Override the selection with
`--iceberg-branch=NAME` or `--iceberg-tag=NAME`. The reference must exist
on every table. This changes table data only. The schema and sequence
definitions still come from the saved SQL scripts. Iceberg snapshot IDs
are independent of the PostgreSQL snapshot identifier passed to `--snapshot`.

### Data types and scope

| PostgreSQL | File representation |
| --- | --- |
| Boolean, smallint, integer, bigint, real, double precision | Native Arrow types. Iceberg widens smallint to int32 |
| Numeric with specified precision up to 38 and scale between 0 and precision | Decimal128 |
| Date, time without time zone, timestamp, timestamptz | Date32 or microseconds, with timestamptz normalized to UTC |
| Bytea | Binary |
| Other types, including unconstrained numeric, arrays, JSON, enums and extension types | UTF-8 PostgreSQL text, parsed by the target type on recovery |

Full database exports also work for databases without tables. Use
`--schema-only` or `--no-data` with a directory or S3 prefix to save just
the definitions of a populated database. The manifest marks SQL-only
exports with `schema_only` and an empty table list. Use the normal
`--restore` command to apply the SQL scripts.

The new formats require UTF-8 conversion. They reject
INSERT output, `--clean`, `--create` and tables with
no exportable columns. Values outside the native Arrow representations,
such as infinite dates or NaN in fixed-precision decimals, can fail the
export. Use the regular PostgreSQL formats for those databases.
The client exports one database per invocation. Cluster object options
do not add rows from other databases.

## Verify and benchmark

Install the extra test dependencies and PostgreSQL's Perl TAP prerequisites
(`prove` and `IPC::Run`). Run as an unprivileged user. The tests start
private PostgreSQL clusters, a loopback Moto S3 server and a REST catalog
backed by SQLite. The upstream runner places a copy of the new executable
named `pg_dump` beside a copy of `pg_dumpall`, then runs the unmodified
`src/bin/pg_dump/t/*.pl` suite.

```sh
python3 -m pip install -r modules/pg_dump_parquet/test/requirements.txt
make test-pg_dump_parquet
make -C modules/pg_dump_parquet bench
```

The benchmark uses four generated tables with one million rows each, the
same exported snapshot, Zstandard level 1 and `--no-sync`. It reports the
median of three runs on temporary local storage. Adjust `ROWS` per table
and `REPEATS` as needed. The four-job dumps are restored in a single
transaction and checked for row counts. Directory archives use
`pg_restore -1`. The new formats use `--restore`.

| PostgreSQL 19.0 client and format | Dump, 1 job | Dump, 4 jobs | Restore | Output |
| --- | ---: | ---: | ---: | ---: |
| pg_dump, directory | 0.683 s | 0.219 s | 1.377 s | 35.39 MB |
| pg_dump_parquet, directory | 0.672 s | 0.210 s | 1.373 s | 35.39 MB |
| pg_dump_parquet, Parquet | 0.880 s | 0.315 s | 1.624 s | 5.87 MB |
| pg_dump_parquet, Iceberg | 1.222 s | 0.657 s | 1.984 s | 5.90 MB |

These local results used PostgreSQL `29552d60514`, PyArrow 27.0.0 and
PyIceberg 0.11.1. The generated keys compress well with delta encoding.
Times include client startup, conversion and metadata generation. S3
traffic and production storage latency were outside this benchmark.

### External transaction managers

Use `--restore --prepare-transaction=GID` to load an empty database and
leave the transaction prepared. Provision roles and tablespaces separately
with `--restore --globals-only --include-globals` on a maintenance database.
The optional `--after-load-sql=PATH` executes trusted UTF-8 SQL in the load
transaction after post-data. Keep transaction control out of that script.

Enable prepared transactions and allocate a unique GID before starting.
The transaction manager owns the durable decision and completion with
`COMMIT PREPARED` or `ROLLBACK PREPARED`. The completion event includes
`prepared` with the GID. Reconcile interrupted commands with
`pg_prepared_xacts` and an application marker written by the hook.
