# vexec_duckdb

An experimental PostgreSQL 19 table access method for analytics with immutable columnar files and transactional row versions.
DuckDB stores and compresses the columns in native database files. PostgreSQL
plans and executes the SQL, including joins, aggregates and sorts. The module
works with ordinary PostgreSQL slots and with pg_vexec's batch source and sink.

## Build and install

Use the matching **DuckDB v2.0.1** source headers and shared library on
64-bit Linux. The reader uses DuckDB's internal C++ storage API to seek
directly to a row group or fetch a row by ID. This ABI is version-specific.
Use a release build with the default 2,048-row vectors, exported C++ symbols
and a C++17 compiler. Keep the library in a trusted directory readable by
PostgreSQL. The module embeds that directory in its runtime library path.

Build from the release tag and set `DUCKDB_EXPLICIT_VERSION` so the library
reports the release version even in a shallow clone. The module checks the
version on first use. Start in the pg_accel checkout with a separate DuckDB
build directory writable by the build user.

```sh
export PG_CONFIG=/usr/local/pgsql/bin/pg_config
export DUCKDB_SRC=/opt/duckdb-2.0.1
git clone --depth 1 --branch v2.0.1 https://github.com/duckdb/duckdb.git "$DUCKDB_SRC"
cmake -S "$DUCKDB_SRC" -B "$DUCKDB_SRC/build/release" \
  -DDUCKDB_EXPLICIT_VERSION=v2.0.1 \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_UNITTESTS=OFF -DBUILD_SHELL=OFF
cmake --build "$DUCKDB_SRC/build/release" --target duckdb -j4
export DUCKDB_INCLUDE="$DUCKDB_SRC/src/include"
export DUCKDB_LIBDIR="$DUCKDB_SRC/build/release/src"
make -C modules/vexec_duckdb clean
make EXTENSIONS="vexec vexec_duckdb"
make EXTENSIONS="vexec vexec_duckdb" install
```

On first installation, add `vexec,vexec_duckdb` to `shared_preload_libraries`
and preserve existing entries. For an upgrade, rebuild and install the
module against the matching headers and library, restart PostgreSQL, and
run `ALTER EXTENSION vexec_duckdb UPDATE` in each database that uses it.
Version 1.1 adds row-version metadata and a backend identifier to the
manifest. Existing permanent DuckDB files retain their format and names.
Version 1.2 adds separate unlogged manifests for unlogged tables.
Version 1.3 adds the location catalog for tablespace moves.
Version 1.4 adds HOT links to the deletion catalogs. Earlier files and
row versions remain readable. Upgrade the extension to enable HOT updates.
The preload registers the access method's batch interfaces and transaction
callbacks. DuckDB starts in a backend on first use.

```sql
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION vexec_duckdb;
CREATE TABLE readings (device bigint, at timestamptz, value double precision, tag text)
  USING vexec_duckdb;

INSERT INTO readings
SELECT i % 100, timestamptz '2026-01-01 UTC' + i * interval '1 second',
       i / 10.0, 'sample'
FROM generate_series(1, 1000000) i;
ANALYZE readings;

SET vexec.mode = auto;
EXPLAIN (ANALYZE, VERBOSE, TIMING OFF)
SELECT device, avg(value) FROM readings GROUP BY device;
```

## Storage and transactions

Prefer `COPY FROM`, `CREATE TABLE AS` or large `INSERT ... SELECT`
statements. A writer creates a file for each flush, normally once per
statement. Small inserts pay database creation and checkpoint costs. The
file contains one native DuckDB table named `data` with columns named by
attribute number (`c1`, `c2`, ...). Column renames keep their mapping.
Files reside in the database's directory in the table's tablespace and
have names of the form `vd_<filenumber>_<id>.duckdb`. Temporary table
files also include the owning backend's number in their names.

* The writer checkpoints, closes and syncs the file and directory before
  publishing a row in the private PostgreSQL heap `vexec_duckdb.files`.
  PostgreSQL snapshots determine visibility. Writers on one table serialize
  until transaction end. Readers can proceed while another transaction writes.
* UPDATE appends a replacement row. UPDATE and DELETE insert a row into
  the private heap `vexec_duckdb.deleted`. Both ordinary and vectorized
  scans apply PostgreSQL's snapshot to these records. Each replacement
  has a new TID. When all non-summarizing index attributes are unchanged,
  a HOT link retains the index entries at the chain root, including for
  bitmap scans, concurrent index validation and index vacuuming. A changed
  BRIN attribute expands the root's summary. Resummarization includes all
  versions in that chain so older snapshots remain searchable.
* PostgreSQL B-tree, GiST, SP-GiST and BRIN indexes can use these TIDs.
  A small PostgreSQL storage fork reserves logical TID blocks for indexed
  tables. Reservations survive transaction abort so stale index entries
  cannot point to later inserts. Row locking uses relation-wide lock modes
  separately from the writer lock, and mutations acquire the strongest
  row-lock mode until transaction end. System attributes preserve the
  inserting transaction and command IDs. Explicit row locks acquired by
  the current transaction are reflected in xmax, including replacements
  created by an upsert and lock release on savepoint rollback.
  These internal locks use the access method's private object-lock
  namespace. Prepared transactions left by earlier releases retain their
  advisory locks, and new writers honor those locks until they resolve.
* Statement errors, savepoint rollback and transaction abort discard new
  files. TRUNCATE and DROP defer deletion of old files until commit.
  A process or machine crash can leave unreferenced files.
* Parallel scans with fewer than 32 row groups assign workers one
  2,048-row vector at a time. Larger scans use 122,880-row groups.
  Each DuckDB reader runs single-threaded and projects just the requested
  columns. Readers and writers disable DuckDB's separate asynchronous I/O
  pool because the adapter accesses local files directly. Later filter
  and output columns can skip entire vectors. Fixed
  values and validity masks are borrowed from DuckDB where possible. Strings
  use offsets, dates are converted to PostgreSQL's epoch, and timestamps
  retain PostgreSQL's microseconds.
  A bounded sort can fetch only the winning rows by TID. Unfiltered
  `count(*)` can use the manifest where no visible deletion records exist.
* Each backend caches the last read-only database handle. Its DuckDB buffer
  limit is 128 MiB. Each active writer has a 1 GiB DuckDB buffer limit.
  These allocations are separate from PostgreSQL's `work_mem`.

**Use a standalone server and keep a reloadable source or logical dump.**
PostgreSQL WAL covers the manifest only. The DuckDB files have no PostgreSQL
WAL replay, streaming replication or point-in-time recovery support. Never
modify the files, reservation fork or metadata tables separately.
The main fork size reported through the table access method describes its
logical TID blocks for BRIN and ANALYZE. Administrators can inspect
`file_bytes` and `nrows` in the manifest for the physical DuckDB files.

Supported column types are boolean, smallint, integer, bigint, real,
double precision, date, timestamp, timestamptz, text, varchar, char(n),
bytea, numeric, json, jsonb, xml, OID and its aliases, xid, cid, xid8,
oid8, pg_lsn, money, time, timetz, interval, name, internal `"char"`, tid,
uuid, macaddr, macaddr8, point, lseg, line, box and circle, plus PostGIS
geometry and geography when PostGIS is installed. OID and its aliases
use the same 32-bit integer storage as PostgreSQL integer; oid8, xid8,
pg_lsn, money and time use 64-bit integer storage. The remaining fixed-width
types use DuckDB BLOB columns containing their PostgreSQL datum bytes.
Variable-length PostgreSQL types including bit strings, inet, cidr, path,
polygon, tsvector, tsquery, vectors, transaction snapshots, arrays, ranges
and multiranges use BLOB columns containing the detoasted datum payload.
This preserves array dimensions and lower bounds, null elements, range
flags and the other metadata needed by PostgreSQL operators.
Domains share their base type's storage; PostgreSQL checks domain constraints
when assigning a value. Enums, composites and user-defined base types are
also supported. Fixed-width pass-by-value types use the corresponding
integer representation where possible, and other types use BLOB columns
with their PostgreSQL datum bytes. These internal representations, like
heap tuples, depend on the PostgreSQL server's type definitions and ABI.
Numeric and JSONB use DuckDB BLOB columns containing the
PostgreSQL binary send representation, preserving arbitrary numeric
precision, special values and JSONB semantics. Text uses BLOB to preserve
datum bytes in every encoding. Existing VARCHAR files in UTF-8 databases
remain readable.
New timestamp and timestamptz columns in DuckDB files use BIGINT with
PostgreSQL's epoch and infinity sentinels, preserving the full PostgreSQL
range. Existing files with native DuckDB timestamps remain readable.

Permanent, unlogged and temporary tables support INSERT, UPDATE, DELETE, ordinary and concurrent
index creation, row locking, adding and dropping columns, and TRUNCATE.
Tables with zero columns store a hidden boolean column to retain row
cardinality; columns added later receive their PostgreSQL missing values.
PostgreSQL evaluates defaults and generated columns. Virtual generated
columns occupy a NULL placeholder in DuckDB files and are evaluated by
PostgreSQL, including after changing a virtual column's declared type.
Existing files supply the catalog's missing value for columns added without
a rewrite.
VACUUM cleans up index entries when all snapshots can discard the row
versions. It also removes wholly dead files and their deletion records
at commit, provided no retained HOT chain depends on those files and an
exclusive table lock is immediately available. VACUUM (TRUNCATE OFF) skips
file reclamation. Logical TID reservations survive reclamation. VACUUM FULL,
CLUSTER and non-concurrent REPACK rewrite the live rows, rebuild indexes and
reclaim the old files at commit. CLUSTER arranges the rows in index order.
Like a table-rewriting ALTER TABLE, these rewrites are not MVCC-safe for
transactions with snapshots taken before the rewrite commits.

Unlogged tables retain their rows across clean shutdowns, and PostgreSQL
resets their file and deletion manifests, indexes and TID reservations
after crash recovery. As with other DuckDB files, crashes can leave
unreferenced files on disk. ALTER TABLE SET LOGGED and SET UNLOGGED rewrite
the data into the corresponding manifest.

TABLESAMPLE uses PostgreSQL sampling methods over logical TID blocks and
offsets, including SYSTEM, BERNOULLI and REPEATABLE seeds. Gaps and deleted
row versions are skipped under the scan snapshot.

ALTER TABLE SET TABLESPACE copies the immutable files and reservation fork
to the target tablespace while retaining logical TIDs, deletion records,
and MVCC visibility. Old files are removed at commit, and a rolled-back
move removes the destination files. The location catalog records the
physical locator and its stable manifest key for moved tables.

Prepared transactions retain files and metadata until PostgreSQL resolves
the prepared transaction. A synced journal in `pg_vexec_duckdb` records
which files should be removed on commit or rollback, including after
restart. Compatible relation-wide row locks can coexist, and prepared
writes to unindexed tables reserve their TIDs before releasing the allocator
lock. Indexed prepared writers retain the allocator lock until resolution.

Concurrent REPACK remains unsupported. Small indexed writes and updates can
be expensive because each statement checkpoints a DuckDB file.
Recursive updates issued by index operator functions while a backend holds
off interrupts can use HOT when all indexed attributes are unchanged.
Such updates acquire writer locks without waiting. Recursive writes that
require new index entries remain unsupported because the caller may already
hold an index page lock.

## PostGIS columns

Install PostGIS before declaring spatial columns. The module resolves the
extension's types through PostgreSQL's catalogs and uses their binary send
and receive functions. Non-point geometry reads use PostGIS's hexadecimal
EWKB input path so malformed rings and one-point lines accepted by PostGIS
remain readable. PostGIS can be outside `public`. DuckDB's spatial
extension is optional. Preload and install `vexec_postgis` to use its
vectorized kernels.

```sql
CREATE EXTENSION IF NOT EXISTS postgis;
CREATE TABLE stops (
    id bigint,
    point geometry(Point,4326),
    location geography(Point,4326)
) USING vexec_duckdb;
INSERT INTO stops VALUES
    (1, 'SRID=4326;POINT(-111.76 34.87)', 'SRID=4326;POINT(-111.76 34.87)');
SELECT id, ST_X(point), ST_Y(point), ST_SRID(location) FROM stops;
```

PostGIS geometry maps to DuckDB's native `GEOMETRY`. Each geometry `cN`
has two companion columns at the end of the table. DuckDB normalizes EWKB
to WKB, so `cN_srid` stores each row's SRID, including 0 for unknown.
For shapes outside DuckDB's geometry model, such as circular strings,
`cN` is NULL and `cN_ewkb` holds the original PostGIS EWKB. A SQL NULL
has all three fields NULL. PostgreSQL reconstructs the geometry and
applies the column's type modifier on read. For repeated finite 2D points
with the same SRID, the reader reuses the validated PostGIS v2 header
returned by the column's receiver and copies the two coordinates.

Vector scans can skip entire DuckDB row groups using native geometry
bounds for a single constant `&&` or `ST_Intersects` restriction, or
`ST_DWithin` on planar XY points with a literal point or axis-aligned
rectangle. The original predicate checks the remaining rows. Groups
with unknown bounds or possible EWKB fallback values are always read.
The [SF1 experiments](../../doc/benchmarks/2026-12-19-spatialbench-duckdb-tuning/README.md)
report the measurements behind these changes.

DuckDB 2.0.1 has no separate geography type. A geography column uses a
DuckDB `BLOB` containing PostGIS EWKB. PostgreSQL restores the geography
type for geodetic operations. Existing bytea columns are unchanged.
To migrate EWKB from bytea, load a new table with `ST_GeomFromEWKB` or
`ST_GeogFromWKB` in the loading query. PostgreSQL spatial indexes can be
created directly on stored PostGIS columns.

The [SpatialBench SF1 comparison](../../doc/benchmarks/2026-12-19-spatialbench-duckdb/README.md)
measures all 12 queries on typed DuckDB and heap tables, with the same
indexed heap inputs. It includes an earlier run using bytea and EWKB views.

### PostGIS 3.7.0 BRIN indexes

PostGIS 3.7.0's 2D BRIN inclusion summaries can omit matching empty
geometries and lose nonempty bounds when a range starts with an empty
geometry. For DuckDB tables, the planner detects the affected PostGIS
operator family, omits its unsafe spatial index conditions and preserves
the original row-level predicates. Bitmap scans can still use other
index conditions, but the affected spatial conditions cannot prune
ranges. This also protects existing indexes built with stock PostGIS.

To enable selective 2D BRIN range pruning with correct empty-geometry
handling, apply [the PostGIS source patch](patches/postgis-3.7.0-brin-empty.patch)
to a clean PostGIS 3.7.0 source tree before building and installing
PostGIS. Create the extension in a fresh database using the rebuilt
extension SQL so its 2D BRIN family registers the corrected consistency
function. Rebuild any BRIN indexes carried over from the old
implementation. Existing databases with the original operator family
continue to use the planner safeguard.

The number returned by `brin_summarize_new_values` depends on logical
block allocation and `pages_per_range`. When running the upstream core
suite with DuckDB storage or with the corrected PostGIS implementation,
apply [the regression patch](patches/postgis-3.7.0-brin-regression.patch)
to the PostGIS source tree. It checks that summarization processes new
ranges and is complete on a second call. It also expects all qualifying
empty geometries regardless of the table layout. With `vexec.mode=auto`,
the suite can report `Vec Seq Scan` in place of `Seq Scan` in plan
output. The PostGIS corpus harness applies
[`normalize_plans.py`](../vexec_postgis/test/normalize_plans.py) to a
temporary copy of the core tests before running them. For standalone
PostGIS runs, run the same script with Python 3 and the copied
`regress/core` directory.

## Tests

Run `make -C modules/vexec_duckdb installcheck` with the build variables above
and a dedicated PostgreSQL 19 test server. Use the usual `PGHOST`, `PGPORT`
and `PGUSER` settings. Set `vexec.pool_workers = 0` for repeated installchecks
so persistent workers do not hold open the test database. The regression
and two-session isolation tests cover batch and slot paths, filtered scans,
parallel reads, TIDs, constraints, indexed updates and deletes, upserts,
savepoints, concurrent writers, temporary tables and DDL.
When PostgreSQL provides `postgis.control`, installcheck also tests
mixed SRIDs, Z/M coordinates, empty geometries, curves, geography and
comparison with a heap table, including forced BRIN scans over mixed
empty and nonempty ranges and complete summarization of appended rows.
The repository's container harness also accepts `VEXEC_WITH_DUCKDB=1`
with the two DuckDB paths exported inside the build container.

## ClickBench comparison

On a dedicated server, also build and preload `vexec_parquet`. Use a fresh
database and a server-readable copy of the
[10-million-row fixture](../../doc/benchmarks/2026-12-14-clickbench-parquet/README.md#reproduction).
The local comparison used the following server settings.

```ini
shared_preload_libraries = 'vexec,vexec_parquet,vexec_duckdb'
max_worker_processes = 40
max_parallel_workers = 16
max_parallel_workers_per_gather = 16
vexec.pool_workers = 16
vexec.exchange_memory = '2176MB'
shared_buffers = '512MB'
```

```sh
python3 modules/vexec_duckdb/test/clickbench.py \
  --setup /data/hits_10m.parquet --rounds 7 --output timings.csv
```

The script loads `cb_duckdb.hits` from `cb_parquet.hits` serially, requests
16 parallel workers on both tables and runs ANALYZE. Omit `--setup` to reuse
the tables. It reads the PostgreSQL SQL from the repository's measurement
archive. A persistent psql session runs all 43 queries with
`vexec.mode=auto`, Arrow batches and 64 MB work_mem. The two tables alternate
first place each round. After one warmup, the script reports the median
of full sweep times and per-query medians in milliseconds. Loading and
analysis are excluded. It compares the returned rows and separately reruns
queries with differing output using deterministic tie breakers.

On the [local 10-million-row run](../../doc/benchmarks/2026-12-19-duckdb-table-am/README.md),
the seven-sweep medians were 1.398 s for DuckDB 2.0.1 and 1.909 s for Parquet.
DuckDB used 2.13 times the file space. These warm results depend on worker
reuse and the data distribution.
