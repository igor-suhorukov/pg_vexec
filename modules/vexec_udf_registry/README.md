# vexec_udf_registry

Install versioned PostgreSQL functions from an OCI registry, a Nexus Raw
repository, a Python package index or a Git commit. This module is experimental.

For a complete SQL or PL/pgSQL file, [install directly from a Git link](#direct-git-links).
For a reviewed CI/CD deployment, use the manifest workflow below.

1. A deployment operator reviews a local JSON manifest and stages the package
   with `vexec-udf-registry`. This Rust program uses `oci-client` for OCI,
   `reqwest` for Raw, gix for Git and embedded uv crates for Python.
   Only this step needs registry access.
2. A PostgreSQL superuser calls `vexec_udf_registry.install` with the staged
   directory and a new schema name. The extension creates the functions and
   records the installation in one transaction.
3. Applications call ordinary schema-qualified SQL functions. Eligible
   pg_vexec plans can run the vector and batch implementations.

**Only install code and manifests you trust.** C and PL/Python run inside
PostgreSQL with the server process's operating-system access. A digest
checks the bytes against a pin. Review the source of that pin, the SQL
signatures and the code. Keep the deployment tree and its parent directories
under administrator control, readable by PostgreSQL and protected from writes
by the database service and untrusted users.

## Build and install

The registry runs on standard PostgreSQL without pg_vexec or any preload.
Use a Rust toolchain with Cargo (Rust 1.98 or later), a C/C++ build
toolchain, CMake and the target server's PGXS installation. From the
repository root run

```sh
export PG_CONFIG=/usr/local/pgsql/bin/pg_config
make EXTENSIONS=vexec_udf_registry
make EXTENSIONS=vexec_udf_registry install
export PATH="$("$PG_CONFIG" --bindir):$PATH"
```

Version 1.4 includes a small PostgreSQL shared library for parsing function
DDL. Build and install it with the target server's `pg_config`. Use a clean
build directory when switching PostgreSQL major versions.

In each target database run

```sql
CREATE EXTENSION vexec_udf_registry;
```

To upgrade from an earlier version, install the new files and run
`ALTER EXTENSION vexec_udf_registry UPDATE;` in each database. Version 1.2
removes the registry's dependency on vexec and keeps existing registrations.

Python packages also require
`CREATE EXTENSION plpython3u` and the matching Python interpreter on the
deployment host. The installer embeds uv's resolver and wheel installer.
It needs neither a uv executable nor pip. Keep the uv crates and Cargo.lock
in sync when updating the pinned Rust API.

## Optional pg_vexec acceleration

The same manifests work with and without pg_vexec. At registration the
registry checks for each helper in the database's installed vexec extension.

| Manifest mode | Standard PostgreSQL | With the corresponding vexec helper |
| --- | --- | --- |
| `scalar` | Ordinary PostgreSQL function | Same function |
| `batch` | Calls the worker with one-element arrays and checks the result shape | Uses `vexec.batch_value` for eligible batch plans |
| `vector` | Calls the ordinary PostgreSQL C entry point | Adds `SUPPORT vexec.vector_function` for the vector companion |

For acceleration, [install and preload pg_vexec on PostgreSQL 19](../../README.md#use-an-existing-postgresql-19-server)
and run `CREATE EXTENSION vexec;` in the target database. New registrations
pick up the available helpers automatically. For packages registered before
adding or upgrading vexec, a superuser can enable the available helpers in
place, either for one schema or for all pending packages.

```sql
SELECT vexec_udf_registry.enable_vexec('finance_v2');

SELECT target_schema, vexec_udf_registry.enable_vexec(target_schema)
FROM vexec_udf_registry.packages
WHERE pending_vexec <> '{}';
```

The result counts newly enabled functions. Repeated calls return zero
when nothing more can be enabled. Function identities, dependent views
and grants stay intact. No download or restaging is needed. Accelerated
functions depend on their vexec helpers. To stop acceleration while keeping
them registered, use `SET vexec.mode = off;`. Before dropping vexec, remove
the packages that depend on those helpers.

## Native library from OCI

Build the [native example](../../examples/batch_udf/native) against the
target server and pg_vexec headers. Publish `vexec_bits.so` as a single
uncompressed OCI layer using the media type `application/vnd.pg-vexec.udf.v1`
or `application/octet-stream`. The following commands illustrate publishing
to your own registry using ORAS.

```sh
make -C examples/batch_udf/native PG_CONFIG="$PG_CONFIG"
cd examples/batch_udf/native
sha256sum vexec_bits.so
oras push registry.example.org/analytics/bits:1.0 \
  vexec_bits.so:application/vnd.pg-vexec.udf.v1
```

Save this manifest as `bits.json`, replacing the reference and digest.
Specify a fully qualified registry host or an explicit host and port.
Use the lowercase SHA-256 of the library itself. A reference may use a tag
or a manifest digest. The installer also checks the selected layer against
the library digest, including when a registry tag changes.

```json
{
  "name": "bits",
  "version": "1.0",
  "source": {
    "type": "oci",
    "reference": "registry.example.org/analytics/bits:1.0",
    "sha256": "<64 lowercase hex digits>"
  },
  "functions": [
    {
      "name": "count_bits",
      "arguments": ["int4"],
      "returns": "int4",
      "entry": "vector_bit_count",
      "mode": "vector"
    }
  ]
}
```

Run on the server or deploy the resulting tree to the same absolute path
on each server that can execute the function.

```sh
vexec-udf-registry stage bits.json --root /srv/pg-udfs
```

The command prints the completed directory. Register it once per database.

```sql
SELECT vexec_udf_registry.install('/srv/pg-udfs/bits/1.0', 'bits_v1');
SELECT bits_v1.count_bits(7);  -- 3
```

Use `scalar` for a conventional PostgreSQL C symbol and `vector` for an
entry with a [vector companion](../../examples/batch_udf/README.md#direct-vector-functions).
PostgreSQL uses the ordinary entry when the vector path is unavailable.
Supply a library built for the server's PostgreSQL major, operating system
and CPU. Vector companions must also match the pg_vexec ABI. On standalone
servers the library itself must load without pg_vexec.
PostgreSQL validates the module and symbol at function creation with
`check_function_bodies` enabled. Only the package author can ensure the
declared types match the native code.

## Native library from Nexus Raw

Replace the `source` object in the same manifest and use the same staging
and registration commands.

```json
{
  "type": "nexus_raw",
  "url": "https://nexus.example.org/repository/pg-udfs/bits/1.0/vexec_bits.so",
  "sha256": "<64 lowercase hex digits>"
}
```

Raw expects a direct HTTPS download with HTTP 200. Redirects are disabled.
Native downloads are limited to 128 MiB. For authenticated OCI or Raw
downloads, supply `VEXEC_REGISTRY_USER` and `VEXEC_REGISTRY_PASSWORD` or
`VEXEC_REGISTRY_TOKEN` for the staging command. Scope credentials to the
intended registry. Keep secrets out of manifests, receipts and SQL.

## Git source files

### Direct Git links

Version 1.5 accepts `git+https://HOST/REPO@REVISION#PATH` for a complete
[function DDL script](#complete-sql-and-plpgsql-scripts). No manifest is needed.
Quote the link in the shell. Percent-encode literal delimiters in the revision
or path. Use `HEAD`, a branch, a tag, a full ref or a full commit ID.

```sh
link='git+https://git.example.org/team/finance.git@v2.0#udfs/finance.sql'
vexec-udf-registry install "$link"
```

The CLI fetches once, checks the file and sends the definitions through
`psql` using the standard libpq environment (`PGHOST`, `PGDATABASE`,
`PGUSER`, etc.). The client needs `psql` on its PATH and Git access.
The target database needs the registry extension and a superuser connection.
Use the [example script](examples/udfs/finance.sql) for the calls below.

| Metadata | Inference |
| --- | --- |
| Package name | File stem, e.g. `finance.sql` becomes `finance` |
| Schema | Package name by default. Override with `--schema` or `target_schema` |
| Version | Tag name if valid as a package version, otherwise the full commit ID. Branches and HEAD use the commit ID |
| Provenance | Repository, requested revision, resolved commit, file path and SHA-256 of the exact bytes |
| Functions | PostgreSQL parses the script and records the installed signatures in declaration order |

Names and versions must start with an ASCII letter or digit and contain up
to 128 ASCII letters, digits, dots, underscores, plus or minus signs. Choose
an explicit schema for long names. The schema must be new and the package
name and version unique. Use a manifest to override package naming.

**Production verification.** Get the digest from an independently
approved copy of the file. Supply 64 hexadecimal digits. An incorrect
digest aborts installation before the schema is created. Without this
option the tool records the fetched digest without verifying prior approval.

```sh
approved=$(sha256sum approved/finance.sql | cut -d ' ' -f 1)
vexec-udf-registry install "$link" --schema finance_v2 --expected-sha256 "$approved"
```

Alternatively, a database superuser can fetch from the server via SQL.
The following examples are alternative ways to install the same package.

```sql
SELECT vexec_udf_registry.install_git(
    'git+https://git.example.org/team/finance.git@v2.0#udfs/finance.sql',
    target_schema => 'finance_v2'
);

-- In psql, supply the approved digest with -v approved=...
SELECT vexec_udf_registry.install_git(
    repository => 'https://git.example.org/team/finance.git',
    revision => 'v2.0',
    path => 'udfs/finance.sql',
    target_schema => 'finance_v2',
    expected_sha256 => :'approved'
);

SELECT finance_v2.calculate_tax(1000);
SELECT package_name, package_version, source->>'commit', sha256, signatures
FROM vexec_udf_registry.packages WHERE target_schema = 'finance_v2';
SELECT caller, callee FROM vexec_udf_registry.function_dependencies
WHERE target_schema = 'finance_v2';
```

The SQL fetch uses `COPY FROM PROGRAM` to run the installed Rust CLI from
the PostgreSQL binary directory. It needs server network access and the
[Git credentials](#pin-a-revision) of the database service for private
repositories. Only use trusted hosts with those credentials. Keep secrets
out of SQL and URLs. Direct installs store a commit-pinned Git link in
`packages.directory` and require no permanent staging directory. Queries
and restores use the installed definitions offline. The dependency view
reports references tracked by PostgreSQL in `pg_depend`. Dynamic SQL and
references resolved only at execution may be absent.

### From a link to CI/CD

Start from a link or a [handwritten manifest](examples/git-ddl.json).
Review and retain the pinned output for deployment. The manifest's
`source.sha256` also accepts the input spelling `source.expected_sha256`.

```sh
vexec-udf-registry pin "$link" --expected-sha256 "$approved" > pinned.json
vexec-udf-registry stage pinned.json --root /srv/pg-udfs
```

`stage` also accepts a link directly with optional `--expected-sha256`.
Use the printed path with `vexec_udf_registry.install` for offline
registration. Function bodies, Python modules and binary packages keep
their existing manifest workflows.

### Pin a revision

Start with the [example manifest](examples/git.json). Set `repository` to
the HTTPS clone URL of a trusted Git server. Set `revision` to a branch,
tag or full commit ID. Use `refs/heads/main` or `refs/tags/v2.3.1` to
disambiguate names. For a private repository, supply either
`VEXEC_GIT_USER` and `VEXEC_GIT_PASSWORD` for HTTP Basic authentication
or `VEXEC_GIT_TOKEN` for a bearer token. A provider that accepts a personal
access token as a password uses the Basic pair. Scope the credentials to
the intended repository and use read-only access.

```sh
vexec-udf-registry pin git.json > pinned.json
```

Review the resulting full `source.commit` and `source.sha256` against
the approved commit and the SHA-256 of the exact file bytes. If you
specify a requirements file, review its `requirements_sha256` too.
Save the approved manifest. Pinning records what the remote served and
does not authenticate a publisher's signature. You can also supply the
full commit as `revision` and the hashes yourself.

Both `lock` and `stage` fetch the pinned commit directly. The original
branch or tag may move without changing that selection. If the server
stops serving the commit, the command fails. To move to a new commit,
pin the original manifest again with a new package version.

The installer uses gix over Git smart HTTPS. SSH remotes are unsupported.
It disables redirects, credential prompts and external credential helpers. It makes
a shallow bare fetch into a temporary directory and reads regular UTF-8
files up to 8 MiB each directly from the commit tree. It never checks out
the tree or follows symbolic links or submodules. The server may transfer
other objects in that snapshot. The CLI needs no Git executable.

### Python with optional dependencies

A Git Python package supplies a single module. The example uses
`udfs/risk.py` and its callable `risk:score_batch`. For example, the
repository might contain this module and a sibling `requirements.txt`
with the line `numpy>=2,<3`.

```python
import numpy as np

def score_batch(xs, ys):
    return [None if x is None or y is None else float(np.hypot(x, y))
            for x, y in zip(xs, ys)]
```

Set `source.requirements` to a repository-relative path. It may point
to a text file with one Python index requirement per line or a
`pyproject.toml` with static `[project].dependencies`. The installer
reads it from the same commit as the module. URL requirements, nested
requirements files, pip directives and dynamic build hooks are excluded.
Use `source.index` to select a private Python index and the separate
[uv credentials](#python-wheels) when required.

```sh
vexec-udf-registry lock pinned.json --python /usr/bin/python3 > wheels.lock
# Review the resolved versions and hashes before staging.
vexec-udf-registry stage pinned.json --python /usr/bin/python3 \
  --lock wheels.lock --root /srv/pg-udfs
```

Use the interpreter matching PL/Python for both steps. To pin the
approved wheel lock itself, add its lowercase SHA-256 to
`source.lock_sha256` in `pinned.json`. The installer verifies it before
installing wheels. With no external dependencies, omit `requirements`
from the original manifest and skip `lock`. Run
`vexec-udf-registry stage pinned.json --root /srv/pg-udfs`.

```sql
CREATE EXTENSION IF NOT EXISTS plpython3u;
SELECT vexec_udf_registry.install('/srv/pg-udfs/finance-analytics/2.3.1', 'finance_v2');
SELECT finance_v2.score(3, 4);  -- 5
SELECT source->>'revision', source->>'commit', sha256, source->>'lock_sha256'
FROM vexec_udf_registry.packages WHERE target_schema = 'finance_v2';
```

Registration verifies the staged module and, if present, the wheel
lock. The same [Python execution and import rules](#python-wheels)
apply to Git modules and wheels.

### Complete SQL and PL/pgSQL scripts

With version 1.4, set `source.format` to `ddl` and omit the manifest's
`functions` list. The Git file supplies the complete definitions, including
names, argument types, defaults, return types and execution attributes.
PostgreSQL applies its own defaults for omitted DDL attributes.

Use the [DDL manifest](examples/git-ddl.json) with the
[example script](examples/udfs/finance.sql). Put the script in the Git
repository at `udfs/finance.sql` and point the manifest to that repository
and revision.

```sh
vexec-udf-registry pin git-ddl.json > pinned.json
# Review the commit, file contents and SHA-256 before staging.
vexec-udf-registry stage pinned.json --root /srv/pg-udfs
```

```sql
SELECT vexec_udf_registry.install('/srv/pg-udfs/finance/2.0', 'finance_v2'); -- 2
SELECT finance_v2.calculate_tax(1000);  -- 200.00
SELECT finance_v2.customer_label(NULL); -- Guest
```

The server checks the staged file's digest and parses the entire script
with PostgreSQL's parser. Both `.sql` and `.plpgsql` files can contain
multiple `CREATE FUNCTION` or `CREATE OR REPLACE FUNCTION` statements in
SQL or PL/pgSQL. Unqualified names go into the new package schema. Explicit
qualifiers must match it. Overloads are supported. Repeated definitions of
the same signature fail, including with `OR REPLACE`.

Declare dependencies before their callers. SQL-standard bodies can bind to
earlier definitions during registration. Qualify references in string
bodies that will be resolved at call time. Removal drops functions in
reverse declaration order. A failed script rolls back the entire package.

Only install reviewed code. The registry rejects other top-level statements,
procedures, other languages, `SECURITY DEFINER`, `LEAKPROOF` and `SUPPORT`.
Apply grants after installation. For a generated batch wrapper, use body
mode below.

### SQL and PL/pgSQL bodies

For a function body such as `SELECT $1 + 3` in `udfs/plus.sql`, use a
single declaration without `entry`. A `.plpgsql` file contains a body
such as `BEGIN RETURN $1 + 3; END;`. The registry supplies the
`CREATE FUNCTION` statement and quotes the entire body. This is the default
when `source.format` is omitted. You can also specify `"format": "body"`.

```json
{
  "name": "arithmetic",
  "version": "1.0",
  "source": {
    "type": "git",
    "repository": "https://git.example.org/team/analytics.git",
    "revision": "main",
    "path": "udfs/plus.sql"
  },
  "functions": [
    {"name": "plus", "arguments": ["int4"], "returns": "int4", "mode": "scalar"}
  ]
}
```

Pin and stage as above without a lock. Then call
`SELECT vexec_udf_registry.install('/srv/pg-udfs/arithmetic/1.0', 'arithmetic_v1');`.
In `batch` mode the body receives one SQL array per argument and must
return a single array of the same length. SQL and PL/pgSQL packages
need no Python installation.

## Python wheels

Try the supplied [packaging example](examples/packaging.json) from the
repository root. Choose the Python executable matching PL/Python, including
its minor version. Use the same platform for resolution and deployment.

```sh
spec=modules/vexec_udf_registry/examples/packaging.json
vexec-udf-registry lock "$spec" --python /usr/bin/python3 > packaging.lock
# Review and retain the resolved package versions and hashes.
vexec-udf-registry stage "$spec" --python /usr/bin/python3 \
  --lock packaging.lock --root /srv/pg-udfs
```

```sql
CREATE EXTENSION IF NOT EXISTS plpython3u;
SELECT vexec_udf_registry.install('/srv/pg-udfs/packaging/25.0', 'pkg');
SELECT pkg.canonicalize_name('My_Python.Package');  -- my-python-package
```

The manifest name and version identify the Python distribution. The
`entry` names an importable module and a callable. The default index is
PyPI. For a private package with a batch implementation, a Nexus PyPI
group can serve the package and its dependencies through one endpoint.

```json
{
  "name": "finance-analytics",
  "version": "2.3.1",
  "source": {
    "type": "pip",
    "index": "https://nexus.example.org/repository/pypi-group/simple/"
  },
  "functions": [
    {
      "name": "score",
      "arguments": ["float8", "float8"],
      "returns": "float8",
      "entry": "finance_analytics.risk:score_batch",
      "mode": "batch"
    }
  ]
}
```

Use `UV_INDEX_VEXEC_USERNAME` and `UV_INDEX_VEXEC_PASSWORD` for the
named index on both commands. Use a clean deployment environment. Index
overrides such as `UV_INDEX` and `UV_EXTRA_INDEX_URL` are rejected.
`lock` resolves transitive dependencies. `stage` requires exact pins and
SHA-256 hashes and installs only wheels into a private `site/` tree. It
copies files independently of uv's cache. SQL rechecks the lockfile digest
at registration. Protect the installed files themselves against modification.

In `scalar` mode the Python callable receives individual values. In `batch`
mode the installer creates a PL/Python array worker and a SQL wrapper.
For the example above, a possible worker is

```python
def score_batch(xs, ys):
    return [None if x is None or y is None else 2*x-y for x, y in zip(xs, ys)]
```

Return one result per position in input order, including for singleton
batches when pg_vexec is off. Keep each result independent of other rows.
See the [batch function contract](../../examples/batch_udf/README.md#function-contract).

PL/Python shares a module cache within a database connection. The wrapper
temporarily adds the staged directory to the Python search path and checks
for conflicting imports on first use. Use fresh connections when switching
versions or conflicting dependencies. There is no interpreter isolation.
Python imports and callable lookup occur at first use.

## Scalar function attributes

Version 1.3 adds three optional fields to each `scalar` declaration for
native code, Python, SQL and PL/pgSQL. Omitted fields retain their previous
defaults. For example, a SQL body `SELECT coalesce($1, 0) + 3` can handle
NULL input itself.

```json
{
  "name": "plus",
  "arguments": ["int4"],
  "returns": "int4",
  "mode": "scalar",
  "volatility": "immutable",
  "strict": false,
  "parallel": "safe"
}
```

| Field | Allowed values | Default |
| --- | --- | --- |
| `volatility` | `immutable`, `stable`, `volatile` | `stable` |
| `strict` | `true` skips calls with NULL input, `false` passes NULL to the function | `true` |
| `parallel` | `safe`, `restricted`, `unsafe` | `restricted` |

These fields are promises to PostgreSQL. Check that the implementation
supports the selected behavior, particularly before passing NULL to C
code or allowing execution in parallel workers. Upgrade the extension before
using manifests with explicit attributes. Older versions reject those
receipts. The existing batch and vector contracts stay fixed.

## Permissions, upgrades and removal

- Generated UDFs take 1 to 100 built-in scalar arguments. Vector and batch
  functions are `STABLE PARALLEL RESTRICTED`. Native vector entries are
  strict. Batch workers must handle NULL elements.
- Each package version has a new schema. The installer revokes access from
  `PUBLIC`. Grant schema usage and function execution to application roles.
  Include the generated array workers for batch calls.

```sql
GRANT USAGE ON SCHEMA bits_v1 TO reports;
GRANT EXECUTE ON ALL FUNCTIONS IN SCHEMA bits_v1 TO reports;
SELECT package_name, package_version, target_schema, source, sha256
FROM vexec_udf_registry.packages;
```

- Staging uses an atomic directory rename and refuses to overwrite an
  existing version. Use a new version and schema for upgrades. SQL rollback
  leaves staged files available for a retry. Keep the same files at the same
  absolute paths on replicas and when restoring a dump.
- Remove a package with `SELECT vexec_udf_registry.uninstall('bits_v1');`.
  Removal stops on dependent objects or unrelated schema contents and leaves
  the files in place. Retire the files once all databases and sessions
  have stopped using them. Uninstall registered packages before dropping
  the registry extension.

## Tests

After installation, run as a non-root user with the target PostgreSQL
server and its development headers.

```sh
make -C modules/vexec_udf_registry PG_CONFIG="$PG_CONFIG" installcheck
```

The suite needs Git with `git http-backend` to serve a private fixture.
It builds the native example, creates Python wheels, runs loopback OCI,
Raw, Git and Python index fixtures and starts a private PostgreSQL
cluster. It tests branch movement after pinning, annotated tags, private
authentication and file hashes. It exercises direct CLI and SQL installation
against a private Git server, then shuts down the registries for offline
registration. The standalone suite checks scalar execution, batch and
native fallbacks, privileges, dump and restore and removal. With vexec
and its headers installed, it also tests enabling acceleration in place.
Install PL/Python as well for the full upgrade, tampering, rollback and
batch layout tests. `--loopback-http` enables the local HTTP fixtures on
127.0.0.1. Normal deployments use HTTPS.
