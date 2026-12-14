# pg_vexec

pg_vexec is a PostgreSQL 19 extension for analytical queries. When a report
scans thousands of orders to calculate a total, PostgreSQL can use pg_vexec
to process many rows at once. You can keep your existing tables, SQL queries,
and database client.

In `auto` mode, PostgreSQL compares the estimated cost of its usual operations
with the batch operations that pg_vexec offers for scans, filters, joins,
aggregates, and sorts. A single query can use both.

`force` mode exercises vector alternatives for testing. Queries that read
only system catalogs, including expanded metadata views, retain cost-based
selection in this mode so that selective index probes remain available.

## Run SQL from the shell

The [pgvexec CLI](cli/pgvexec/README.md) runs PostgreSQL SQL in an automatically
managed local workspace, with DuckDB-style command-line options. It starts
PostgreSQL with pg_vexec and Parquet enabled and removes temporary storage
when finished.

```sh
pgvexec --parquet sales=sales.parquet -csv -c \
  'SELECT region, sum(amount) FROM sales GROUP BY region'

cat sales.jsonl | pgvexec --read-jsonl sales=- -csv -c \
  'SELECT region, sum(amount) FROM sales GROUP BY region'

cat sales.csv | pgvexec --read-csv sales=- --write-parquet result.parquet -c \
  'SELECT * FROM sales WHERE amount > 0'

pgvexec --extension pgvector -csv -c \
  "SELECT '[1,2,3]'::vector <-> '[1,2,4]'::vector AS distance"
```

Build with `make cli`; see the CLI guide for installation requirements,
stdin, persistent workspaces, extension profiles (`vector`, `gis`, `ml`, `full`)
and compatibility details. `--list-extensions` shows available and enabled
extensions, including compatibility with their vexec packs.
For scikit-learn inference, use
`--profile ml --param model_path=/models/score.joblib` with the
[CLI ML examples](cli/pgvexec/README.md#ml-inference-from-files).

## Quick start with Docker

Choose a prebuilt image from GitHub Container Registry. All tags support
Linux on AMD64 and ARM64.

| Image tag | When to use it |
| --- | --- |
| `19` | Run analytical queries on ordinary PostgreSQL tables. |
| `19-parquet` | Also read or write Parquet data on local storage or Amazon S3. |
| `19-full` | Parquet and CLI profiles with pgvector, PostGIS, pg_trgm, hstore and pgcrypto. |
| `19-ml` | Parquet, PL/Python, NumPy, SciPy, scikit-learn and joblib for batch inference. |

These tags follow the project's `main` branch. To keep a deployment on a
specific release, use its Git tag, adding `-parquet`, `-full` or `-ml` for those images.

With Docker installed, run the following in a terminal. Replace the password
and use `19-parquet` on the first line if you want Parquet support.

```sh
image=ghcr.io/igor-suhorukov/pg_vexec:19
docker pull "$image"
docker run -d --name vexec \
  -e POSTGRES_PASSWORD='replace-with-your-password' \
  -p 127.0.0.1:5433:5432 \
  -v vexec-data:/var/lib/postgresql \
  "$image" -c vexec.mode=auto
```

The database files are stored in the Docker volume `vexec-data`. To stop the
server and return to it later, use `docker stop vexec` and `docker start vexec`.

Check when PostgreSQL is ready. Once it reports `accepting connections`, open
`psql`, the SQL client included in the container.

```sh
docker exec vexec pg_isready -h 127.0.0.1 -U postgres
docker exec -it vexec psql -U postgres -d postgres
```

You can also connect from a PostgreSQL client on your computer. Use host
`127.0.0.1`, port `5433`, database `postgres`, user `postgres`, and the
password you chose above.

## Run your first query

In `psql`, check that the mode is `auto`. Then create 100,000 sample orders in
a temporary table and add up their amounts. The table lasts for this connection.

```sql
SHOW vexec.mode;

CREATE TEMP TABLE demo_orders AS
SELECT n AS order_id, 100 + (n % 100) AS amount_cents
FROM generate_series(1, 100000) AS orders(n);

ANALYZE demo_orders;
SELECT sum(amount_cents) AS total_cents FROM demo_orders;
```

The total is `14950000` cents. In the same connection, use `EXPLAIN ANALYZE`
to run the query again and see how PostgreSQL calculated it.

```sql
EXPLAIN (ANALYZE, VEXEC, COSTS OFF)
SELECT sum(amount_cents) FROM demo_orders;
```

Look for `Vec Seq Scan` or `Vec Aggregate`. These steps read rows or calculate
the total in batches. A plain `Seq Scan` is also a valid choice in `auto`
mode, especially for small tables. The `VEXEC` details show which alternatives
the planner considered.

To compare a query with ordinary PostgreSQL execution, switch off batch
processing for your connection, run the query again, and restore the default.

```sql
SET vexec.mode = off;
EXPLAIN (ANALYZE, COSTS OFF)
SELECT sum(amount_cents) FROM demo_orders;
RESET vexec.mode;
```

Type `\q` to leave `psql` when you are done.

## Work with Parquet and other integrations

With the `19-parquet` image, enable Parquet once in each database where you
want to use it. This example stores two temperature readings and calculates
their average, 21 °C.

```sql
CREATE EXTENSION IF NOT EXISTS vexec_parquet;
CREATE TABLE readings (station text, temperature_c integer) USING vexec_parquet;
INSERT INTO readings VALUES ('North', 18), ('South', 24);
SELECT avg(temperature_c) FROM readings;
```

| If you want to… | Guide |
| --- | --- |
| Query existing Parquet files or configure S3 storage | [Parquet tables](modules/vexec_parquet/README.md) |
| Send or receive Arrow data with a Flight SQL client | [Arrow Flight SQL setup](modules/vexec_flight/README.md#settings) |
| Use batch execution for pgvector distance calculations | [Supported pgvector versions and functions](modules/vexec_pgvector/README.md) |
| Use batch execution for PostGIS spatial queries | [Supported PostGIS versions and functions](modules/vexec_postgis/README.md) |

The images include the pg_vexec integrations for pgvector and PostGIS.
Install the corresponding pgvector or PostGIS extension separately to use its
types and functions.

## Run user-defined functions in batches

**Vectorized UDF support in pg_vexec is experimental.** Its API may change
between releases without backward compatibility.

A scalar SQL function can call a native, SQL, or PL/Python implementation once
per batch. Put one input column in each array and wrap the call in
`vexec.batch_value(...)`. For example, a native function that counts set
bits in an array of integers can serve this scalar SQL function.

```sql
CREATE FUNCTION count_bits(x integer) RETURNS integer
LANGUAGE SQL STABLE PARALLEL RESTRICTED
RETURN vexec.batch_value(bit_counts(ARRAY[x]));

SELECT count_bits(flags) FROM events;
```

The same definition works in ordinary PostgreSQL plans. Existing databases
can enable the SQL helper with `ALTER EXTENSION vexec UPDATE` after installing
the new library and restarting PostgreSQL. For the complete native CPU/CUDA
implementation, an in-database PyTorch example, and the batch contract, see
[Batch UDFs](examples/batch_udf/README.md).

For CPU inference with scikit-learn, the examples cache a trained
`StandardScaler` + `LinearRegression` pipeline in each backend and call
`predict()` on a batch. Both SQL-array and numeric-buffer functions preserve
NULLs. [scikit-learn examples](examples/batch_udf/README.md#scikit-learn)

Use a standard PostgreSQL `CREATE AGGREGATE` for batch aggregation. Its scalar
transition can call `vexec.batch_state(reducer(state, ARRAY[x], ...))`.
VecAgg passes one group's selected rows to the reducer and uses the declared
combine and final functions. A native transition can also expose an array
overload through `SUPPORT vexec.batch_aggregate`, including for an `internal`
state. The examples include a SQL dot product, a CPU/CUDA bit-count aggregate
and grouped PyTorch inference. [User-defined aggregates](examples/batch_udf/README.md#user-defined-aggregates)

Native functions can also read PostgreSQL or Arrow column buffers directly.
In vexec 1.3, declare `SUPPORT vexec.vector_function` on a scalar C function
or on the `SFUNC` of a standard `CREATE AGGREGATE`. A scalar handler writes
into the executor's output vector. A transition receives the input columns
and the state and row membership of each participating group. Both forms
avoid packing input columns into SQL arrays. The native bit-count example
implements both forms on CPU and CUDA. [Direct vector functions](examples/batch_udf/README.md#direct-vector-functions)

vexec 1.4 accepts aggregate-local `DISTINCT` and `ORDER BY` for batch and
native aggregate transitions. A C `WINDOW` function can consume ordered,
deduplicated frame batches or compute several results in one call.
`vexec.count_distinct` and `vexec.array_agg_by` expose both uses in SQL.
[Ordered aggregates and windows](examples/batch_udf/README.md#ordered-aggregates-and-windows)

## Stream embeddings to ML frameworks

Use SQL to select features and stream the results to a training or inference
process over Arrow Flight SQL. The model runs in the client process. To
store predictions in PostgreSQL, send an Arrow table of IDs and scores with
the Flight SQL ADBC driver's `adbc_ingest()` method.

On the server, preload `vexec` and `vexec_flight`, set
`vexec_flight.listen_addresses`, and use `vexec.mode = auto` or `force`.
Numeric embedding output is enabled by default. [Flight SQL setup](modules/vexec_flight/README.md#settings)

| PostgreSQL column | Arrow result |
| --- | --- |
| `vector(N)` or `halfvec(N)` | A fixed-shape tensor with `N` elements per row, in `float32` or `float16` respectively. |
| `vector` or `halfvec` without a declared dimension | A list of numbers per row. Lengths can vary. |
| `real[]` | A struct containing the numeric values, dimensions, and lower bounds. It preserves empty arrays and NULL elements. |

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

The PyTorch path has been tested end to end. TensorFlow and XGBoost can
consume the data through their Python APIs.

- **TensorFlow / Keras** can consume the fixed-shape column via
  `tf.convert_to_tensor(batch.column(1).to_numpy_ndarray())`. [TensorFlow tensor conversion](https://www.tensorflow.org/api_docs/python/tf/convert_to_tensor)
- **XGBoost** accepts a `pyarrow.Table` as input to `xgboost.DMatrix`.
  Select one numeric SQL column per feature for tabular training or scoring. [XGBoost input types](https://xgboost.readthedocs.io/en/release_3.0.0/python/python_intro.html#supported-data-structures-for-various-xgboost-functions)

Clients that expect text can select `embedding::text` or set
`vexec.arrow_embeddings = off` before preparing a query. [Embedding formats and compatibility](modules/vexec_flight/README.md#embeddings-and-real-arrays)

## Use an existing PostgreSQL 19 server

To install the core extension from a checkout, you need a C compiler, GNU
Make, and the server development headers for your PostgreSQL 19 installation.
Use that installation's `pg_config` path in both commands. Run the install
step with permission to write to the PostgreSQL installation.

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config EXTENSIONS=vexec
make PG_CONFIG=/usr/local/pgsql/bin/pg_config EXTENSIONS=vexec install
```

Add `vexec` to `shared_preload_libraries` in `postgresql.conf`, keeping any
libraries already listed. Set `vexec.mode = auto` and restart PostgreSQL.
These settings also apply when attaching an existing PostgreSQL 19 data
volume to the Docker image. The image configures preloading when it
initializes a new database cluster.

Preloading enables the planner. If you also want the SQL functions that
list available operations, run `CREATE EXTENSION vexec;` in your database.

## Further reading

- Try the opt-in [ASOF join for indexed time-series lookups](doc/benchmarks/2026-12-14-asof/README.md#using-the-experimental-operator) and review its measurements and limitations.
- See how the extension works with PostgreSQL and the Apache Cloudberry port in the [architecture overview](doc/vectorized-postgresql-extension.md).
- Compare query timings across configurations in the [ClickBench and TPC-H measurements](doc/vectorized-postgresql-extension.md#measurements).
- To build a Docker image yourself, use the [base image Dockerfile](docker/simple/Dockerfile.base), [Parquet image Dockerfile](docker/simple/Dockerfile.execparquet), [full image Dockerfile](docker/simple/Dockerfile.full), or [ML image Dockerfile](docker/simple/Dockerfile.ml).

## License

pg_vexec is licensed under Apache 2.0. Bundled third-party code retains its
license notices. The [Flight SQL authentication code](modules/vexec_flight/src/hba.c)
also carries the PostgreSQL License.
