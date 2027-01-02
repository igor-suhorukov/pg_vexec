# Optional PostgreSQL 19 column reader

For unmodified PostgreSQL 19.0, vexec includes a
[stock cursor adapter](../vexec/README.md#adapters-for-unmodified-wrappers).
This optional build embeds the reader in the wrapper and adds binary fetches.

Build in an isolated prefix with matching server headers and PostgreSQL
sources. The two commands below build and then **replace the installed
postgres_fdw library** for that pg_config. Use a disposable installation
for testing. Restart existing sessions after installing.

```sh
make PG_SRC=/path/to/postgresql-19 PG_CONFIG=/path/to/pg_config
make PG_SRC=/path/to/postgresql-19 PG_CONFIG=/path/to/pg_config install
psql -X -f loopback.sql
```

The build stages contrib sources locally, registers the new reader in
the handler and keeps the original SQL extension, user mappings, remote
planning, transaction and cursor callbacks. Stock installations can use an adapter or slots. No changes are made to the input source tree.
The original contributions here are Apache-2.0. PostgreSQL sources and
their generated copies retain the PostgreSQL License.
`make install` places `LICENSE`, `NOTICE` and the PostgreSQL source tree's
`COPYRIGHT` in `$(pg_config --sharedir)/vexec_postgres_fdw/`.

Each cursor starts in text mode. Further fetches use binary results for
exactly matching built-in fixed-width types with no type modifiers.
Other fields use PostgreSQL input functions. Async paths and system
columns keep the ordinary reader. The loopback test needs a local socket
and a user permitted to create a server and connect to the same database.
