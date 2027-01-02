# vexec_flight

Arrow Flight SQL for PostgreSQL 19, served only while
[vexec](../../README.md)'s vector executor is active
(`pg_vector_executor.md` §3.15, phase V10).  An extension of its own, with its
own dependencies; it needs nothing of the Cloudberry port's tree, and runs on
vanilla PostgreSQL 19 and on the port's coordinator.

- **Only with the vector executor.**  The acceptor starts only when
  `vexec_flight.listen_addresses` names an address, and exits with a WARNING
  when vexec is not loaded.  A statement runs only while `vexec.mode` is
  `auto` or `force` in the session, and fails with `FAILED_PRECONDITION`
  otherwise.  Every result goes to the client through vexec's egress API
  (`vexec_egress.h`), as Arrow IPC messages: the extension has no row path of
  its own.
- **PostgreSQL's process model.**  An acceptor without threads listens on the
  Flight port and asks the postmaster for a session worker for each
  connection, which takes the socket and owns it, as a backend does: one
  dynamic background worker, one thread, HTTP/2 and gRPC on nghttp2 in the
  session itself, its TLS an OpenSSL context of its own.  A message's body
  goes from the batch's buffers to the socket as it lies.
- **Logins** are PostgreSQL's: `pg_hba.conf` with the client's address and
  TLS, the role's password, `rolcanlogin`, `rolvaliduntil`, the role's and
  the database's connection limits.  Flight's basic authentication carries
  the credentials, and a `database` header the database.
- **Statements** go through portals, as a backend's do: the planner's hooks,
  permissions, row-level security, transactions, prepared statements and
  `pg_stat_statements` behave as over PostgreSQL's protocol.  Sessions are in
  `pg_stat_activity`, and `pg_cancel_backend()`, `pg_terminate_backend()` and
  Flight's `CancelFlightInfo` end their statements.

## Flight SQL

| Flight SQL | Here |
|---|---|
| `CommandStatementQuery`, `CommandPreparedStatementQuery` | parsed and analysed at `GetFlightInfo`, planned and run at `DoGet`; a statement that returns no rows runs at `GetFlightInfo`, whose FlightInfo then has no endpoint and its row count as `total_records` |
| `CommandStatementUpdate`, `CommandPreparedStatementUpdate` | their row counts, a prepared one's once for each parameter set, in one transaction; 0 for a statement whose command tag counts no rows, DDL or `SET`, as PostgreSQL's JDBC driver has it, where the Flight SQL JDBC driver would take -1 for a query's and run it again; a `CommandStatementUpdate` answered on its descriptor, without waiting for the end of the client's stream, which Arrow Java's `FlightSqlClient.executeUpdate()` does not end before it reads the result; a prepared `INSERT ... VALUES` of parameters alone, into a table without triggers or rules, once for all its sets, as an ingest's (below) |
| `DoPut` parameters | a set a row, read by vexec's IPC reader, as values of the parameters' types |
| `CommandStatementIngest` | the client's batches into a table, as `INSERT INTO t SELECT ... FROM vexec.ingest_stream(handle)`: the stream read off the socket as the statement runs, through vexec's egress API (minor 1); each batch a batch of vexec's `VecIngest`, its buffers taken as they lie where a column's Arrow type is its column's, written by `VecInsert` through the table's sink or `table_multi_insert()` (§3.16, VI).  The table made, appended to or replaced as the command's options say, in its transaction or the client's.  A client that ends its call before its stream's end loads nothing |
| `CreatePreparedStatement`, `ClosePreparedStatement` | a saved plan source, as `Parse` makes one |
| `BeginTransaction`, `EndTransaction`, `BeginSavepoint`, `EndSavepoint` | `BEGIN`, `COMMIT`, `ROLLBACK`, `SAVEPOINT`, `RELEASE`, `ROLLBACK TO` |
| `CommandGetCatalogs`, `...DbSchemas`, `...Tables`, `...TableTypes`, `...PrimaryKeys`, `...ExportedKeys`, `...ImportedKeys`, `...CrossReference` | SQL over `pg_catalog`, with the caller's privileges |
| `CommandGetSqlInfo`, `CommandGetXdbcTypeInfo` | arrays of the endpoint's own |
| `SetSessionOptions`, `GetSessionOptions`, `CloseSession` | `SET`, the settings, the session's end |
| `CancelFlightInfo`, `CancelQuery` | the statement's session signalled, as `pg_cancel_backend()` does |
| DoExchange | PostgreSQL query exchange described below |
| CommandStatementSubstraitPlan | not served |

## PostgreSQL query exchange

Clients needing PostgreSQL diagnostics can request the Flight DoExchange
command **vexec.postgresql.v1**. Send a FlightData application metadata
message with byte Q and the SQL in the client encoding, without a
trailing zero. The worker executes the query on the authenticated session.
This extension to Flight is separate from standard ADBC statement queries.

Each response uses FlightData application metadata. Byte P precedes one
or more complete PostgreSQL v3 control messages, including the original
RowDescription, NoticeResponse, ErrorResponse, CommandComplete and
ReadyForQuery. Byte A precedes a single encapsulated Arrow IPC schema or
record batch from the vexec receiver. Ordinary results use the same typed
Arrow columns as Flight SQL, including decimals, timestamps and embeddings.
Read the IPC schema for each result, even when RowDescription specifies
PostgreSQL text format. Clients expecting UTF-8 for every column can issue
`SET vexec_flight.result_format = postgres_text` before the query. This also
preserves display values outside Arrow's range, including infinite dates.
Consume the whole response and check for ErrorResponse even when
the RPC succeeds. Finish SQL transactions through the same exchange.
A Flight transaction handle cannot be used with this operation.

The server parses a complete simple query, including quoted semicolons.
Multiple statements share an implicit transaction unless SQL explicitly
changes transaction boundaries. Each result has its own schema and
command completion. A failed statement stops the batch. The exchange also
accepts F with a PostgreSQL v3 FunctionCall body for large object clients.

Login event triggers run before the session accepts queries. The first
exchange includes login notices and PostgreSQL parameter status messages.
Top-level LISTEN uses the background worker notification API. While idle
the worker drains PostgreSQL's shared queue, buffering up to 8 MiB of
messages locally for the next exchange. A listener can poll with an empty
query. Exceeding the pending message limit terminates the session.

For prepared queries send one v3 message type and body per exchange,
omitting the v3 length word. Parse, Bind, Describe, Execute, Close, Flush
and Sync are supported. Bind supports text and binary parameters and result
formats. Binary fields including FETCH from binary cursors carry the
PostgreSQL type's send representation in Arrow binary columns. Their
`pg_format=binary` field metadata distinguishes explicit binary requests
from a native Arrow binary column such as bytea. Binary requests take
precedence over the session text setting. Named statements use PostgreSQL's prepared statement
registry. Portals and the transaction command persist across calls until
Sync. The final ReadyForQuery of each RPC is a transport delimiter. Only
forward it to extended-query clients on Sync. Send Sync after an error
to resume execution. Calls must be serialized on a single Flight session.

For COPY TO STDOUT, consume the CopyOutResponse, CopyData and CopyDone
control messages. For COPY FROM STDIN, keep the request stream open.
Upon CopyInResponse, send one or more metadata items prefixed with d
followed by c alone to finish, or f to abort. Binary COPY is supported.
Input is buffered per COPY and limited to 64 MiB including the five
bytes of framing per chunk. No shared file path is needed.

## PostgreSQL text in Arrow columns

For a client that needs PostgreSQL display values, set
`vexec_flight.result_format = 'postgres_text'` before requesting a ticket
or preparing a statement. Each SQL result field uses Arrow UTF-8 and the
PostgreSQL type's output function. SQL NULL stays null. This preserves
values such as infinite dates, `24:00:00` and numeric NaN, and follows
the session's formatting settings. Field metadata still includes
`pg_type` and `pg_typmod`. Parameter types and catalog schemas are unchanged.
The default `arrow` preserves typed columns and rejects unrepresentable
values. Install matching builds of vexec and vexec_flight for the text option.

## Embeddings and real arrays

With pgvector installed, `SELECT embedding FROM items` returns a numeric
Arrow column. The SQL result type determines the schema even for empty results.

| PostgreSQL result type | Arrow result |
|---|---|
| `vector(N)` | `arrow.fixed_shape_tensor`, shape `[N]`, stored as a fixed-size list of `float32` |
| `halfvec(N)` | The same tensor with `float16` elements |
| `vector`, `halfvec` | Variable-size list of `float32` or `float16` |
| `real[]` | Struct with three lists. `values` contains the `float32` elements in PostgreSQL array order, including element NULLs. `dimensions` and `lower_bounds` contain one `int32` per axis. |

The Flight SQL JDBC 19 driver reads the underlying numeric list through
`ResultSet.getArray()`.

For one-dimensional `real[]` data, `batch.column(0).flatten()[0]` gives
the numeric lists with SQL NULL rows preserved. For finite, non-NULL elements,
`SELECT embedding::vector(768) FROM items` checks the dimension and returns
the same tensor representation. To request PostgreSQL text for an individual
column, select `embedding::text`. To use the previous UTF-8 schemas for a
session, set `vexec.arrow_embeddings = off` before preparing its queries.
Prepared parameters for these types continue to accept PostgreSQL text.

## Stream embeddings to ML frameworks

Use SQL to select features and stream the results to a training or inference
process over Arrow Flight SQL. The model runs in the client process. To
store predictions in PostgreSQL, send an Arrow table of IDs and scores with
the Flight SQL ADBC driver's `adbc_ingest()` method.

On the server, preload `vexec` and `vexec_flight`, set
`vexec_flight.listen_addresses`, and use `vexec.mode = auto` or `force`.
See [server settings](#settings) and [embedding formats](#embeddings-and-real-arrays).
Numeric embedding output is enabled by default.

The example below uses a Flight SQL ADBC connection `conn`, an
`items.embedding` column of type `vector(768)`, and a trained PyTorch model
on the CPU. With PyArrow 26, each batch becomes a tensor of shape
`(batch_rows, 768)` that shares the Arrow values buffer.

```python
import torch

model.eval()
with conn.cursor() as cur, torch.inference_mode():
    cur.execute("SELECT id, embedding FROM items WHERE embedding IS NOT NULL")
    for batch in cur.fetch_record_batch():
        ids = batch.column(0)
        features = torch.from_dlpack(batch.column(1))
        scores = model(features)  # One score for each ID in this batch.
```

This PyTorch path has been tested end to end. For a NumPy view of the
same CPU buffer, use `batch.column(1).to_numpy_ndarray()` and pass the
result to `torch.from_numpy()`.

Other frameworks can consume the data through their Python APIs.

- **TensorFlow / Keras** can consume the fixed-shape column via
  `tf.convert_to_tensor(batch.column(1).to_numpy_ndarray())`. [TensorFlow tensor conversion](https://www.tensorflow.org/api_docs/python/tf/convert_to_tensor)
- **XGBoost** accepts a `pyarrow.Table` as input to `xgboost.DMatrix`.
  Select one numeric SQL column per feature for tabular training or scoring. [XGBoost input types](https://xgboost.readthedocs.io/en/release_3.0.0/python/python_intro.html#supported-data-structures-for-various-xgboost-functions)

## Settings

| Setting | Default | Context | What |
|---|---|---|---|
| `vexec_flight.listen_addresses` | empty | postmaster | where the acceptor listens; empty: no acceptor |
| `vexec_flight.port` | 32010 | postmaster | the Flight port |
| `vexec_flight.ssl_cert_file`, `vexec_flight.ssl_key_file` | the server's `ssl_cert_file`, `ssl_key_file` | sighup | TLS; without them, plaintext, which `hostssl` lines reject |
| `vexec_flight.max_sessions` | 16 | postmaster | sessions at once, each a background worker counted in `max_worker_processes` |
| `vexec_flight.idle_session_timeout` | 10 min | sighup | a session idle this long ends |

The port serves TLS and plaintext both, told apart by the client's first
byte, as `hostssl` and `hostnossl` lines need.

## Building and testing

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config          # vexec installed there
make PG_CONFIG=... install
test/run.sh images [vanilla|port]                      # vexec_flight/dev:<leg>
test/run.sh test [vanilla|port]                        # the clients' tests
test/run.sh bench [vanilla|port]                       # TPC-H Q1, Flight SQL against libpq's binary COPY
test/run.sh ingest [vanilla|port]                      # lineitem into tables: Flight's ingest and prepared
                                                       # INSERT, against COPY of CSV and adbc's binary COPY
test/run.sh serve [vanilla|port]                       # the tests' server, left running for docker exec
```

It needs nghttp2, protobuf-c and its compiler, protobuf's well-known
`.proto` files, and OpenSSL. The test image also provides NumPy, pyarrow,
the ADBC drivers for Flight SQL and PostgreSQL, and the Flight SQL JDBC
driver. The vanilla test image installs pgvector 1.0.0. The Cloudberry leg
uses the pgvector version from its base image. The legs build vexec from
the tree this module is in, `../..`, or from `VEXEC_SRC`.

## Licences

Original vexec_flight code is licensed under [Apache 2.0](../../LICENSE).
Apache Arrow supplies the [Flight protocols](proto/README) and
[C Data Interface](src/arrow_abi.h) under Apache 2.0. The authentication
functions adapted from PostgreSQL in [hba.c](src/hba.c) retain the
PostgreSQL License in [NOTICE](../../NOTICE).

`make install` places `LICENSE` and `NOTICE` in
`$(pg_config --sharedir)/vexec_flight/`. When building a separate copy of
this module, set `VEXEC_ROOT` to the matching pg_vexec source tree.
