# Batch UDFs

**Vectorized UDF support in pg_vexec is experimental.** API stability across
releases is not guaranteed. This applies to the pg_vexec SQL helpers, native
callback interfaces, and PL/Python batch and buffer interfaces used by scalar,
aggregate, window, and table functions.

[Install and preload vexec](../../README.md#use-an-existing-postgresql-19-server)
and run `CREATE EXTENSION vexec;` in the target database. To upgrade an
existing installation, install the new library, restart PostgreSQL and
run `ALTER EXTENSION vexec UPDATE;`.

- For SQL or PL/Python, start with the scalar example below or
  [score rows with scikit-learn](#scikit-learn).
- For Git source, a published native library or a Python wheel, use the
  [UDF registry](../../modules/vexec_udf_registry/README.md). It also works
  on standard PostgreSQL without vexec.
- For C or CUDA, see [native bit counting](#native-cpu-and-cuda) and
  [direct vector functions](#direct-vector-functions) that read PostgreSQL
  or Arrow buffers without packing columns into SQL arrays.
- For grouped or ordered data, see [user-defined aggregates](#user-defined-aggregates)
  and [ordered aggregates and windows](#ordered-aggregates-and-windows).

## Run a scalar function in batches

Use an ordinary PostgreSQL function for the batch implementation. Each
argument is a one-dimensional array containing one input column. Return a
one-dimensional array with one value per input row, in the same order.
`vexec.batch_value` opts a scalar call site into this contract. PostgreSQL
retains the types, overload resolution, privileges, and dependencies of the
original expression.

For example, these two definitions work on an installation of vexec 1.1
with standard PostgreSQL languages.

```sql
CREATE FUNCTION add_columns(xs integer[], ys integer[]) RETURNS integer[]
LANGUAGE SQL IMMUTABLE PARALLEL SAFE AS $$
  SELECT array_agg(x + y ORDER BY ord)
  FROM unnest(xs, ys) WITH ORDINALITY AS input(x, y, ord)
$$;

CREATE FUNCTION add_offset(x integer, delta integer DEFAULT 1) RETURNS integer
LANGUAGE SQL IMMUTABLE PARALLEL SAFE
RETURN vexec.batch_value(add_columns(ARRAY[x], ARRAY[delta]));

CREATE TEMP TABLE samples AS SELECT i FROM generate_series(1, 10000) i;
SET vexec.mode = force;
EXPLAIN (ANALYZE, VERBOSE, COSTS OFF)
SELECT add_offset(i) FROM samples WHERE i % 3 = 0;
```

Look for `Batch UDF Calls` and `Batch UDF Rows` on the vector node.
These count successful array calls and the rows they answered. A partial
batch can occur after a filter, in a conditional expression, or at the end
of a scan. The session's `vexec.batch_rows` sets the upper bound for an
input batch.

## Function contract

- Each output must depend only on the corresponding inputs. The result for a
  row must also be valid when the function receives just that row. Normalize
  against fixed model parameters. Normalization over the incoming batch,
  ranking, sequence advancement and training updates depend on batch
  boundaries and require a different SQL operation.
- Declare the batch function `IMMUTABLE` or `STABLE` according to its actual
  behavior. It must be free of externally visible side effects. Core
  PostgreSQL plans, including `vexec.mode = off`, invoke it on singleton
  arrays. A vector node may evaluate a whole batch before a parent consumes
  it. A recoverable function error sends those rows through PostgreSQL's
  singleton evaluation in demand order.
- Input arrays may contain NULL elements. Handle those explicitly and put
  NULLs in the corresponding result positions when appropriate. PostgreSQL's
  `STRICT` on the array implementation applies to the array argument as a
  whole. A non-NULL result of incorrect rank or length raises SQLSTATE
  `2202E`. A whole-array NULL leads to scalar evaluation.
- The expression compiler recognizes a direct call of the form
  `vexec.batch_value(f(ARRAY[x], ARRAY[y], ...))` after PostgreSQL planning.
  Each scalar argument may be a column, a constant, or a vectorizable
  expression. For a feature matrix, pass one scalar column per feature. A
  PostgreSQL `ARRAY` of arrays produces a multidimensional array and takes
  the scalar path. Use a simple `LANGUAGE SQL ... RETURN` wrapper with the default
  `CALLED ON NULL INPUT` so PostgreSQL can inline it. The SQL string body
  `AS 'SELECT ...'` works when PostgreSQL inlines it too.
- Volatile implementations, security-definer functions, functions with local
  `SET` clauses, and functions claimed by an fmgr hook retain PostgreSQL's
  execution. A wrapper that PostgreSQL keeps opaque, including a strict
  wrapper around these array constructors, also runs through its scalar
  entry point. The caller needs the usual EXECUTE privileges.
- Arrays cross the PostgreSQL function boundary in server memory. PL/Python
  converts these to Python lists. A CUDA implementation transfers data to and
  from the device. The function owns device selection, model lifetime and
  device buffers. No ML framework or CUDA toolkit is required by vexec.

### Lifetime of borrowed vector buffers

**Keeping a reference to a borrowed buffer after the function returns is an
error.** pg_vexec can immediately reuse or free the memory. The rule covers
input and output columns, validity and selection buffers, aggregate state
handles, and every object that shares their storage. It applies to scalar,
aggregate and window callbacks in either layout.

For example, saving a Python `memoryview`, a NumPy slice, a PyTorch tensor
or an Arrow array backed by a borrowed buffer in `SD`, `GD`, a closure or a
model cache is an error. Complete asynchronous work that reads or writes the
buffer before returning. If data must survive the call, make an independent
copy while the buffer is valid, such as `numpy_array.copy()` or
`tensor.detach().clone()`, and wait for any asynchronous copy to finish.

## Native CPU and CUDA

The native example counts set bits in 32-bit integers, including negative
values, and preserves NULLs. The C implementation uses PostgreSQL's array
buffer directly. Its optional CUDA implementation runs one thread per
non-NULL element. The same scalar call works with either implementation.

The [installation script](native/functions.sql) wraps the native
`bit_counts(integer[])` implementation in a scalar SQL function.

```sql
CREATE FUNCTION count_bits(x integer) RETURNS integer
LANGUAGE SQL STABLE PARALLEL RESTRICTED
RETURN vexec.batch_value(bit_counts(ARRAY[x]));

SELECT count_bits(flags) FROM events;
```

The wrapper also works in ordinary PostgreSQL plans, where each call
receives a one-element array. Build in `examples/batch_udf/native` using
the target server's `pg_config`. The final command installs both functions.

```sh
make PG_CONFIG=/path/to/pg_config
make PG_CONFIG=/path/to/pg_config install
psql -v ON_ERROR_STOP=1 -f functions.sql
```

For CUDA, start with a clean build, set `WITH_CUDA=1` for both make commands,
and put the CUDA runtime on the linker's and server's library paths.
`NVCC` and `NVCCFLAGS` can select a toolkit and GPU architecture. Installing
the C functions requires a role permitted to create `LANGUAGE C` functions.

```sql
SET vexec.mode = force;
SET vexec.gpu = off;
SELECT count_bits(-1), count_bits(0), count_bits(NULL); -- 32, 0, NULL
SET vexec.gpu = force;
EXPLAIN (ANALYZE, VERBOSE, COSTS OFF) SELECT count_bits(i) FROM samples;
```

In these examples, `off` selects CPU, `force` requires CUDA and `auto` selects
CUDA when available. Choosing the device inside a UDF also works on an
ordinary heap scan without a GPU scan provider.

## User-defined aggregates

Starting with vexec 1.2, define the aggregate with PostgreSQL's usual
`CREATE AGGREGATE`. Its `SFUNC` can use a SQL-standard `RETURN` body
to call `vexec.batch_state(reducer(state, ARRAY[x], ...))`. The reducer
returns one updated state for one group. A role that can create SQL
functions and aggregates in its schema can use this form.

This aggregate computes the sum of products of two integer columns.

```sql
CREATE FUNCTION dot_batch(s numeric, xs int[], ys int[]) RETURNS numeric
LANGUAGE SQL IMMUTABLE PARALLEL SAFE
RETURN s + (SELECT coalesce(sum(x::numeric*y),0) FROM unnest(xs,ys) t(x,y));

CREATE FUNCTION dot_step(s numeric, x int, y int) RETURNS numeric
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN vexec.batch_state(dot_batch(s, ARRAY[x], ARRAY[y]));

CREATE AGGREGATE dot_product(int,int)
(SFUNC = dot_step, STYPE = numeric, INITCOND = '0',
 COMBINEFUNC = numeric_add, PARALLEL = SAFE);

EXPLAIN (ANALYZE, VERBOSE, COSTS OFF)
SELECT i%3, dot_product(i,2) FILTER (WHERE i>10) FROM samples GROUP BY 1;
```

- The first parameter is the incoming PostgreSQL state. Each subsequent
  array contains one argument column for the same selected rows in input
  order. Folding any partition of those rows must produce the same state
  as applying the scalar transition repeatedly, including its NULL and
  error behavior. Use the declared state type for the result.
- PostgreSQL applies `INITCOND` and `STRICT` rules. A strict `SFUNC`
  skips a row if any input is NULL. With no initial value it takes the
  first eligible input as the state. A non-strict `SFUNC` can receive a
  NULL state and arrays with NULL elements. Empty groups follow the
  aggregate's usual finalization rules.
- VecAgg gathers interleaved rows by group for SQL wrappers. It keeps
  pending results until all eligible reducers succeed. On a recoverable
  exception it runs the original transitions in row order. Declare the
  wrapper and reducer `IMMUTABLE` or `STABLE` according to their behavior.
  PostgreSQL resolves the reducer by OID in the stored `RETURN` body and
  tracks its dependencies. The executing role needs permission on the
  reducer. A local `SET` clause, security-definer execution or a function
  hook selects the ordinary transition path.
- Partial aggregation uses the same reducer on each worker when the
  aggregate and its functions allow it. PostgreSQL's `COMBINEFUNC`,
  `SERIALFUNC`, `DESERIALFUNC` and `FINALFUNC` operate on the declared
  `STYPE`. `EXPLAIN (ANALYZE, VERBOSE)` shows `Batch SFUNC Calls` and
  `Batch SFUNC Rows` on the VecAgg node that invokes the reducer.
- The batch interface takes one or more scalar input columns. Array
  inputs and variadic calls use their ordinary PostgreSQL definitions.
  Queries with lazy input expressions can also use the scalar transition.
  See the ordered-set and window examples below.

### Native transition functions

An existing scalar transition, including a C function with `STYPE = internal`,
can declare `SUPPORT vexec.batch_aggregate`. Provide an overload in the same
schema with the same name and owner that takes `(state, input1[], ...)`
and returns the same state type. PostgreSQL requires a superuser to attach
a planner support function. The scalar entry point belongs in `SFUNC`.
The native overload receives the normal aggregate call context and can use
`AggCheckCallContext` to allocate its state in group memory. VecAgg
resolves the exact overload at executor startup. A missing overload or an
overload inaccessible to the caller leaves the ordinary `SFUNC` available.

For a native transition that may mutate an opaque state, VecAgg batches
consecutive selected rows of each group. When another transition could
raise first it uses PostgreSQL's row order. For a C reducer with a
SQL-visible state, the SQL wrapper form above also supports gathering
interleaved groups.

The native example defines `bit_total(integer)`. Its CPU path sums bit
counts locally. In CUDA mode each block reduces its counts on the GPU
and the backend receives one eight-byte total per call. Run
`psql -f examples/batch_udf/native/check_aggregate.sql` after installing
the CUDA example to check both paths.

## Direct vector functions

In vexec 1.3 a native library can provide a PostgreSQL row entry point and
a vector entry point for the same SQL function. Install vexec and its headers,
restart the preloaded server and run `ALTER EXTENSION vexec UPDATE` for an
existing installation. Build the native example as described above, then load
`native/vector_functions.sql`. It declares a scalar function and a transition
using ordinary PostgreSQL signatures.

```sql
CREATE FUNCTION count_bits_vector(integer) RETURNS integer
AS '$libdir/vexec_bits', 'vector_bit_count'
LANGUAGE C STABLE STRICT PARALLEL RESTRICTED SUPPORT vexec.vector_function;

CREATE FUNCTION bit_total_vector_step(bigint, integer) RETURNS bigint
AS '$libdir/vexec_bits', 'vector_bit_step'
LANGUAGE C STABLE STRICT PARALLEL RESTRICTED SUPPORT vexec.vector_function;

CREATE AGGREGATE bit_total_vector(integer)
(SFUNC = bit_total_vector_step, STYPE = bigint, INITCOND = '0',
 COMBINEFUNC = int8pl, PARALLEL = RESTRICTED);
```

Include `postgres.h` and `extension/vexec/vexec_vector.h`. Export the
companion for each C symbol with `VEXEC_VECTOR_FUNCTION`. Its descriptor
has independent `postgres` and `arrow` entries selected by
`vexec.batch_format`. Set the callback to NULL for an unsupported format.
For example, PostgreSQL and Arrow both store an `integer` in four bytes,
so they can share a handler.

```c
static const VexecVectorOps counts = {
    VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
    {.scalar = count_column}, {.scalar = count_column}
};
VEXEC_VECTOR_FUNCTION(vector_bit_count, counts)
```

- **Inputs.** Each call borrows the physical columns and the selected rows
  for its duration. Inspect each column's layout, stride and encoding.
  `vexec_vector_row` maps a selected ordinal to its logical row.
  `vexec_vector_slot` resolves constants, dictionaries, NULLs and join
  indirection. Its result indexes `vexec_vector_values(input)->values`,
  with a negative slot indicating NULL. A contiguous selection needs only
  its start and count.
- **Scalar output.** Write each answer at its logical row in `out->values`
  and set its bit with `vexec_vector_valid`. The next expression reads this
  vector directly. For PostgreSQL by-reference Datums, allocate retained
  values in `out->memory`. For Arrow views or offsets, `out->reserve_bytes`
  allocates the final payload once. Fill offsets for all physical rows and
  the end position, including gaps in a filtered batch.
- **Arrow consumers.** Include `extension/vexec/arrow_abi.h` or the Apache
  Arrow ABI header and call `input->borrow_arrow(input, &schema, &array)`.
  On success the Arrow C Data descriptors reference the input buffers.
  The row selection and join indices are separate. A constant contains a
  single value, and a dictionary exposes its codes and dictionary. Release
  both descriptors before returning. The call returns false for storage
  that requires conversion, including PostgreSQL varlena Datums. List
  and map inputs expose their children through the native descriptor.
  A scalar callback can advertise `VEXEC_VECTOR_INPUT_LIST`,
  `VEXEC_VECTOR_INPUT_MAP`, and `VEXEC_VECTOR_INPUT_STRUCT` in the flags
  for each layout it accepts. A compatible source can lend flat child
  columns across a vector projection. For a named composite, check the
  parent validity first, then read field `k` at `children[0][k]`.
  The parent width is its field count. Sources can supply ordinary
  PostgreSQL storage when a nested layout is unavailable.
- **Aggregate transition.** The `transition` callback receives a state
  per participating group. For selected ordinal `i`, update
  `groups->states[groups->ids ? groups->ids[i] : 0]`. Rows arrive in
  input order, and a batch can contain interleaved groups. Respect
  PostgreSQL's transition semantics throughout the fold, including a
  strict transition that returns NULL. Allocate retained `internal`
  state in `groups->memory`. A state already owned by the aggregate can
  be updated in place. A replacement pass-by-reference SQL state follows
  PostgreSQL's normal copy and ownership rules. The combine, serialization and
  final functions continue to operate on its declared state type.
- **Fallback.** Ordinary plans call the SQL function's row entry point.
  A vector callback can return false for an unsupported batch. A declining
  transition must leave the original states and their pointees intact for
  replay. PostgreSQL privileges, volatility, function configuration and
  hooks also govern eligibility. By default VecAgg preserves error order
  between transitions. A transition and row implementation that are both
  free of input-dependent errors can declare
  `VEXEC_VECTOR_TRANSITION_NEVER_RAISES` to batch independent transitions
  in the same query.
  With `VEXEC_VECTOR_ABI_V2` a scalar callback can opt into
  `VEXEC_VECTOR_SCALAR_ROW_REPLAY`. Call `vexec_vector_replay(out, row)`
  for each selected logical row needing ordinary evaluation, finish the
  other outputs and return true. A streaming window consumes the clean
  ranges from the borrowed batch and resolves exceptional rows on demand.

Run `EXPLAIN (ANALYZE, VERBOSE)` and check `Vector UDF Calls/Rows` for a
scalar or `Vector SFUNC Calls/Rows` for a transition. These count successful
direct calls and the rows passed to them. The CUDA example transfers host
buffers to the device and writes the result back into executor-owned host
storage. The same interface can wrap an ML runtime that accepts borrowed
buffers and caller-provided output. Ordinary PL/Python functions use the
array interface described above. [C interface](../../include/vexec_vector.h)
and [CPU/CUDA example](native/vector_bits.c)

With the CUDA example installed, `psql -f native/check_vectors.sql` compares
both functions against PostgreSQL for both formats and devices, including a
sparse selection and interleaved groups.

## Ordered aggregates and windows

With vexec 1.4, existing batch and direct-vector transition definitions
accept PostgreSQL's aggregate call syntax. For the native bit-count example:

```sql
SELECT sensor_id, bit_total_vector(DISTINCT flags ORDER BY flags DESC)
       FILTER (WHERE valid)
FROM events
GROUP BY sensor_id;
```

PostgreSQL orders the input across batch boundaries, using an ordered index
when economical or a sort that can spill under `work_mem`. For `DISTINCT`,
a Unique node compares the full argument tuple within each group. VecAgg
feeds the resulting rows to the existing transition. The plan preserves
`FILTER`, NULL ordering, collations and groups with no qualifying rows.
`EXPLAIN (ANALYZE, VERBOSE)` shows the order source and the transition call
count. With several ordered UDF aggregates over a repeatable base-table scan,
the planner costs an independently ordered branch per transition and joins
their results by the grouping keys, including NULL keys. Each branch sees
its own filter. A volatile scan or table sample uses PostgreSQL's executor.

PostgreSQL 19 rejects `agg(DISTINCT x) OVER (...)` and
`agg(x ORDER BY y) OVER (...)` during parse analysis. vexec supplies
ordinary SQL-callable window functions for these cases. In this example
`ts, event_id` determine which events belong to the frame. The returned
payloads are ordered by priority ascending with NULL priorities last.
Add a tie-breaker in a native handler's order spec when tied priorities
need a deterministic order.

```sql
SELECT sensor_id, event_id,
       vexec.count_distinct(flags) OVER w AS distinct_flags,
       vexec.array_agg_by(payload, priority) OVER w AS payloads_by_priority,
       vexec.array_agg_distinct(flags) OVER w AS sorted_flags
FROM events
WINDOW w AS (PARTITION BY sensor_id ORDER BY ts, event_id
             ROWS BETWEEN 20 PRECEDING AND CURRENT ROW);
```

`count_distinct` skips NULLs and returns zero for an empty frame.
`array_agg_distinct` keeps one NULL and orders values ascending, NULLs last.
Both array functions return SQL NULL for an empty frame. PostgreSQL
determines partition membership, peer groups and the window ordering.

### Native window UDFs

Declare the entry point with `CREATE FUNCTION ... LANGUAGE C WINDOW` and
include `extension/vexec/vexec_window.h`. Two callbacks are available:

- `vexec_window_visit` hands a reducer successive column batches from
  the current frame. Set `nvalues` to the number of leading value arguments.
  Supply an ordered list of zero-based SQL argument positions with direction
  and NULL placement. Set `distinct` to compare tuples of the value
  arguments using their PostgreSQL equality operators and collations.
  As for a PostgreSQL DISTINCT aggregate, sort keys must then be value
  arguments. The reducer owns its state. The executor owns the borrowed
  columns until each callback returns.
- `vexec_window_evaluate` hands a pure, total kernel one input batch,
  the row spans of multiple output frames, and an output vector. It returns
  true when it has produced the current SQL result. On false, call
  `vexec_window_visit` or use PostgreSQL's ordinary window API. The bundled
  integer distinct count maintains occurrence counts as rows enter and
  leave, including exclusions. The same callback ABI permits a synchronous
  device kernel that manages its own transfers.

The native example also declares `bit_total_distinct_window(integer)`.
Load `native/window_functions.sql` after `native/vector_functions.sql`.
This window function uses the frame visitor and reuses the CPU/CUDA
bit-count transition on distinct values. With a CUDA build, run
`psql -f native/check_windows.sql` to compare both the grouped and window
results against PostgreSQL for the two devices and layouts.

The multi-output path evaluates overlapping batches for ROWS, GROUPS and
RANGE, including calendar intervals, numeric offsets and bound parameters. The order column can differ from the function arguments. Each
batch ends before the first output whose complete frame would cross its
right edge. Frames larger than the batch budget and extension-defined range operators
use PostgreSQL's frame API. Calendar and numeric comparisons that can raise
a data error are replayed when their output row is requested. Lookahead requires plain arguments or
constants above a blocking PostgreSQL Sort. The ordered frame visitor uses PostgreSQL
tuplesort and can spill. Input from WindowAgg is materialized into host
columns in the selected PostgreSQL or Arrow layout. A native handler can
consume those buffers directly. [Public window API](../../include/vexec_window.h)
and [external C window function](../../modules/vexec_test/vector_test.c)

## In-database ML inference

Install PL/Python for your PostgreSQL build and place the framework in the
Python environment used by the database server. In a database with vexec
installed, enable `plpython3u` and run the example as a role allowed to
create functions in that language.

```sh
psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION IF NOT EXISTS plpython3u'
psql -v ON_ERROR_STOP=1 -f examples/batch_udf/pytorch.sql
```

```sql
SET vexec.mode = force;
SET vexec.gpu = force;
EXPLAIN (ANALYZE, VERBOSE, COSTS OFF)
SELECT predict(i::real, 1::real) FROM samples;
```

The example initializes a two-feature linear model once per backend and
device in PL/Python's `SD`. It transfers the selected rows together and runs
one inference call under `torch.inference_mode()`. It returns NULL for rows
with missing features. Connections have independent model caches. The
examples use `PARALLEL RESTRICTED` to keep model execution in the leader.

The same SQL signature can serve a deployed Keras or XGBoost model. For
example, given two features and a single numeric prediction per row, keep
the input selection and result placement from the PyTorch example and use
the following inference calls.

**TensorFlow / Keras**. With the TensorFlow backend, load the model once
per backend and device and evaluate it with training disabled. Set
`placement` to `"/CPU:0"` or an available `"/GPU:0"` and supply a versioned
model file readable by the server. [Keras model inference](https://keras.io/api/models/model_training_apis/)

```python
import keras
import numpy as np
import tensorflow as tf

features = np.asarray([[xs[i], ys[i]] for i in rows], dtype=np.float32)
with tf.device(placement):
    if placement not in SD:
        SD[placement] = keras.models.load_model("/models/score-v1.keras", compile=False)
    scores = SD[placement](features, training=False).numpy().reshape(-1).tolist()
```

**XGBoost**. Cache a booster for each selected device. For CPU inference
pass a NumPy matrix. For CUDA, use a CuPy matrix on the matching device and
copy the prediction vector back once. [XGBoost in-place prediction](https://xgboost.readthedocs.io/en/stable/prediction.html#in-place-prediction)

```python
import numpy as np
import xgboost as xgb

if device not in SD:
    booster = xgb.Booster()
    booster.load_model("/models/score-v1.ubj")
    booster.set_param({"device": device})
    SD[device] = booster
features = np.asarray([[xs[i], ys[i]] for i in rows], dtype=np.float32)
if device == "cuda":
    import cupy as cp
    scores = cp.asnumpy(SD[device].inplace_predict(cp.asarray(features))).tolist()
else:
    scores = SD[device].inplace_predict(features).tolist()
```


With both examples installed, run `psql -f examples/batch_udf/check.sql`.
It exercises scalar inference and the `positive_predictions(x,y)`
aggregate on CPU and CUDA. The aggregate calls `predict_batch` once per
group and batch, then adds the number of positive scores to its state.
The check compares the results to SQL expressions and verifies the
number of function calls in the plan.

### scikit-learn

The CPU examples use a saved scikit-learn `Pipeline` containing
`StandardScaler` and `LinearRegression`. The scaler uses parameters learned
from the fixed training set; inference does not fit or normalize against the
incoming SQL batch. The sample model predicts `2*x - y` within floating-point
rounding, giving the checks an independent SQL reference.

Install NumPy, scikit-learn and joblib in the Python environment used by
`plpython3u`. Run [sklearn_train.py](sklearn_train.py) in that environment,
outside the UDF, to create `/tmp/vexec-sklearn-v1.joblib` on the database
server's filesystem. The PostgreSQL operating-system user must be able to
read the file. To select another model without changing the UDF, use
`SET pgvexec.model_path='/models/score-v1.joblib'` in the SQL session, or
the CLI's generic `--param model_path=/models/score-v1.joblib`. An unset or
empty setting uses the example's
`/tmp/vexec-sklearn-v1.joblib` default. Each worker caches the selected model
and reloads it when the path changes. Deploy a new version under a new path.
Load only trusted joblib artifacts and keep the training and server package
versions the same. [scikit-learn model persistence](https://scikit-learn.org/stable/model_persistence.html)

```sh
python3 examples/batch_udf/sklearn_train.py /tmp/vexec-sklearn-v1.joblib
psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION IF NOT EXISTS vexec'
psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION IF NOT EXISTS plpython3u'
psql -v ON_ERROR_STOP=1 -f examples/batch_udf/sklearn.sql
psql -v ON_ERROR_STOP=1 -f examples/batch_udf/sklearn_buffers.sql
psql -v ON_ERROR_STOP=1 -f examples/batch_udf/check_sklearn.sql
```

[sklearn.sql](sklearn.sql) defines `sklearn_predict(x, y)` using
`vexec.batch_value`. Its PL/Python worker receives two SQL arrays as Python
lists, builds an `n_samples × 2` NumPy matrix and calls `model.predict()` once
for the rows with both features present. It returns one value per input row,
with NULL in positions missing either feature. The selected pipeline is kept
in the worker's `SD` cache until the model path changes. The function also works with
`vexec.mode = off`, when the worker receives singleton arrays.

[sklearn_buffers.sql](sklearn_buffers.sql) defines
`sklearn_predict_buffers(x, y)` with the same behavior through the numeric
buffer adapter. Its worker reads double-precision values with
`np.frombuffer`, combines the input validity bitmaps, gathers the valid
features into a NumPy matrix and returns prediction bytes followed by their
validity bitmap. This path copies at the `bytea` boundary and allocates a
feature matrix and a separate prediction array. It avoids SQL-array packing
and Python input lists.
Creating this example's `LANGUAGE C` declaration requires a superuser.

```sql
CREATE TEMP TABLE sklearn_samples AS
SELECT i, CASE WHEN i % 37 <> 0 THEN (i - 2000)::double precision END AS x,
          CASE WHEN i % 41 <> 0 THEN (i % 59)::double precision END AS y
FROM generate_series(1, 4103) i;

SET vexec.mode = force;
EXPLAIN (ANALYZE, VERBOSE, COSTS OFF)
SELECT sklearn_predict(x,y), sklearn_predict_buffers(x,y)
FROM sklearn_samples WHERE i % 3 = 1;
```

Look for `Batch UDF Calls` / `Batch UDF Rows` for the SQL-array function and
`Vector UDF Calls` / `Vector UDF Rows` for the numeric-buffer function. The
[check script](check_sklearn.sql) compares both implementations to `2*x - y`
and saved singleton predictions with a relative tolerance of `1e-9` (absolute
`1e-9` near zero). It exercises `off` and `force`, PostgreSQL and Arrow
layouts, batch limits of 1,024 and 2,048 rows, filters, constant inputs,
missing features, all-NULL results, empty selections and partial final
batches. It also checks that `force` performs batch calls.

The check passed with Python 3.12.10, scikit-learn 1.9.1, NumPy 2.5.4,
SciPy 1.18.1 and joblib 1.6.0. This verifies the saved pipeline above;
other estimators and preprocessing steps need their own checks against the
scalar UDF contract.
The ML image's checks also passed with Python 3.13.5, scikit-learn 1.4.2,
NumPy 2.2.4, SciPy 1.15.3 and joblib 1.4.2, with Parquet preloaded.

Each connection has its own model cache. Both examples use
`PARALLEL RESTRICTED` to run inference in the leader. They run on the CPU;
`vexec.gpu` does not select a device for these scikit-learn functions. Use
`predict()` or a fitted transform whose result for a row is independent of
the other rows in the batch. Training, `partial_fit()` and batch-dependent
transforms do not satisfy the scalar UDF contract.

For CSV/Parquet inference from the shell, including a prepared ML Docker
image and persistent workspaces, see [CLI ML inference](../../cli/pgvexec/README.md#ml-inference-from-files).

## Table functions

Declare a C function as `RETURNS SETOF type` or `RETURNS TABLE (...)`
with `SUPPORT vexec.vector_function`. Export its producer descriptor with
`VEXEC_TABLE_FUNCTION` and return `vexec_table_return(fcinfo, &ops)` from
the SQL entry point. The producer starts once per invocation, including
parameter changes in a LATERAL join. Each call to `next` writes up to the
given capacity in the executor's output columns and returns its row count.
Zero ends the stream. PostgreSQL plans can consume the same producer via
FunctionScan. [Table producer interface](../../include/vexec_table.h)

## Ordered-set aggregates

A user-defined `CREATE AGGREGATE name(direct_type ORDER BY input_type)`
can use the same batch or native SFUNC as an ordinary aggregate. This also
applies to `HYPOTHETICAL` and `FINALFUNC_EXTRA`. Each transition receives
only aggregated arguments. Its original WITHIN GROUP sort specification
is available to a native transition through `AggGetAggref`. PostgreSQL's
ordered-set contract puts ordering in the aggregate implementation.
VecAgg evaluates direct arguments such as a percentile or hypothetical
row once per group for the final function. Constants, parameters and
direct expressions over plain grouping columns are supported.

### Aggregate-local ordering in a window on PostgreSQL 19

`vexec.window_aggregate` applies an existing aggregate to each PostgreSQL
frame. Supply a typed NULL for the result type, the aggregate's
`regprocedure`, a DISTINCT flag, sort keys, a FILTER predicate, and the
aggregate's input arguments. Extra arguments can serve as sort keys.
Positive one-based key positions sort ascending with NULLs last and
negative positions sort descending with NULLs first. For explicit NULL
placement, pass pairs of signed position and NULLS FIRST flag. For example,
`ARRAY[[1,1],[-2,0]]` means key 1 ASC NULLS FIRST, then key 2 DESC NULLS LAST.
With DISTINCT, order
keys must refer to aggregate inputs. An empty key array keeps frame order.

```sql
SELECT i,
       vexec.window_aggregate(NULL::bigint, 'sum(integer)', true,
                              '{}', x > 0, x) OVER w AS distinct_sum,
       vexec.window_aggregate(NULL::integer[], 'array_agg(anynonarray)', false,
                              '{-2}', true, x, priority) OVER w AS by_priority
FROM readings
WINDOW w AS (ORDER BY i ROWS BETWEEN 6 PRECEDING AND CURRENT ROW);
```

The server's window executor determines membership, including peers and
EXCLUDE. The reducer applies FILTER before evaluating input expressions.
Registered native or SQL batch transitions receive the resulting rows.

An ordinary `my_aggregate(x) FILTER (WHERE ...) OVER (...)` uses the batch
reducer when the applicable transition opts in and the window and aggregate
paths are enabled. An aggregate can register just its moving transitions.
For repeatable inputs and a read-only final function, adjacent frames reuse
their transition state. A moving frame can use `MSFUNC`, `MINVFUNC`,
`MSTYPE`, `MINITCOND` and `MFINALFUNC` from the aggregate definition. Both
moving transitions can declare the same batch or native interface as SFUNC.
Returning NULL from the inverse transition restarts the current frame.
PostgreSQL computes the bounds, including value-offset RANGE. Frames with
exclusions or aggregate-local sorting use the frame visitor.

### Numeric buffer functions for PL/Python and ML

The scalar SQL function declares its usual input and result types. Use
`AS '$libdir/vexec','vexec_buffer_function' LANGUAGE C` and
`SUPPORT vexec.vector_function`. Define an overload with the same name,
schema and owner in PL/Python or another PostgreSQL language. Its first
argument is the selected row count (`integer`), followed by one `bytea`
per numeric input. The worker returns `bytea`. Mark it STABLE or IMMUTABLE,
consistent with the scalar declaration. Both paths check EXECUTE on the
worker. Creating the C declaration requires PostgreSQL superuser privileges.

Each input contains `n × width` native-endian value bytes followed by
`ceil(n/8)` validity bytes, least significant bit first. A zero bit marks
a NULL, whose input bytes are zero. Supported SQL types are smallint, integer,
bigint, real and double precision. The result uses its SQL type's width and
can omit the bitmap if every result is valid. The adapter gathers selected
rows, sends one batch per call and writes results into their vector slots.
PL/Python owns its bytes and can retain a view safely. There is a host copy
at the bytea boundary. The native C ABI above borrows the executor's buffers.

[PyTorch buffer UDF](pytorch_buffers.sql) implements two-feature inference
on CPU or CUDA and preserves NULLs. NumPy's `frombuffer` also feeds
`pyarrow.Array.from_buffers` or a matrix for other inference libraries.
For a Keras model cached in `SD["model"]`, use
`np.asarray(SD["model"](features, training=False), dtype=np.float32)`.
For an XGBoost Booster, use
`np.asarray(SD["model"].inplace_predict(features), dtype=np.float32)`.
Return one value per selected row in the original order. A singleton call
uses the same worker when pg_vexec is disabled.

For a buffer aggregate, declare the transition with the C symbol
`vexec_buffer_transition` and the same SUPPORT clause. The worker receives
the SQL state, row count and one binary column per aggregate input. Return
the next value of the declared state type. Grouped execution preserves
input order within each group. The following dot product uses PostgreSQL's
STRICT transition semantics to omit rows with a NULL feature.

```sql
CREATE FUNCTION dot_step(s bigint, n integer, x bytea, y bytea)
RETURNS bigint LANGUAGE plpython3u IMMUTABLE AS $$
import numpy as np
a = np.frombuffer(x, np.int32, count=n)
b = np.frombuffer(y, np.int32, count=n)
return s + sum(int(v)*int(w) for v, w in zip(a, b))
$$;
CREATE FUNCTION dot_step(bigint, integer, integer) RETURNS bigint
AS '$libdir/vexec', 'vexec_buffer_transition'
LANGUAGE C IMMUTABLE STRICT SUPPORT vexec.vector_function;
CREATE AGGREGATE dot(integer, integer)
(SFUNC=dot_step, STYPE=bigint, INITCOND='0');
```

### Native aggregate finalization

Declare the SQL `FINALFUNC` with its ordinary state argument and return type,
add `SUPPORT vexec.vector_function` and export its companion with
`VEXEC_FINAL_FUNCTION(symbol, ops)`. The PostgreSQL and Arrow callbacks receive
a `VexecFinalBatch` and write into `VexecVectorOutput`. State handles refer to
the live groups. For a strict function, iterate the selected rows and leave
NULL result slots untouched. Finalizers must be read-only, pure and total.
Keeping any borrowed state pointer, buffer or derived view after returning
is an error. For a by-reference PostgreSQL result, allocate the payload in
`out->memory`. Storing a pointer into the borrowed state in an output slot
would keep that reference alive after return.

VecAgg uses this path for catalog transition states when all aggregate
outputs have compatible one-argument finalizers. Direct arguments,
FINALFUNC_EXTRA and partial serialization retain PostgreSQL's finalization
rules. EXPLAIN ANALYZE reports `Vector FINALFUNC Calls`.

### Streaming native window functions

Declare a PostgreSQL `LANGUAGE C WINDOW` function with
`SUPPORT vexec.vector_function`. Export a `VEXEC_WINDOW_STREAM_FUNCTION`
companion from the same library. Its `state_size(frame_options, preceding)`
returns the bytes of private state required per partition or `SIZE_MAX` to
decline the frame. The executor zeroes that state at each partition boundary.
The PostgreSQL and Arrow callbacks receive selected rows in window order and
write their answers at the corresponding logical indices in the output vector.

`VecWindowFunction` borrows columns from a batch-producing child. A PostgreSQL
Sort can also supply ordered tuples, which the adapter collects into batches.
The direct interface handles `ROWS` frames ending at the current row, starting
at the current row, a constant preceding offset, or unbounded preceding.
A callback can support `EXCLUDE CURRENT ROW`. Other frames use the ordinary
window implementation. EXPLAIN ANALYZE reports `Borrowed Input Batches` and
`Window Kernel Calls`.

Saving an input or output pointer, or any view of it, after a callback returns
is an error. This applies even when the next callback belongs to the same
partition. Copy values needed by the next call into the partition state.
For a variable-width result, the output column allows a single auxiliary
buffer reservation per batch, which may contain several partitions.

### Direct PL/Python buffers

Build the optional adapter with the PostgreSQL 19 installation and Python
development files for the interpreter used by `plpython3u`.

```sh
make -C modules/vexec_python PG_CONFIG=/path/to/pg_config
make -C modules/vexec_python PG_CONFIG=/path/to/pg_config install
```

If PL/Python was packaged separately, set `PYTHON_CONFIG` to that
interpreter's `python3-config`. Install the adapter in the database with
`CREATE EXTENSION vexec_python CASCADE`. For the project's test build and
suite, `VEXEC_WITH_PYTHON=1` includes the adapter and its regression test.

Define a scalar function with its ordinary numeric SQL signature, the C
symbol `vexec_python_scalar` from `$libdir/vexec_python`, and
`SUPPORT vexec.vector_function`. Define its same-name PL/Python overload
as `(b vexec.batch_view) RETURNS void` with `TRANSFORM FOR TYPE
vexec.batch_view`. The overload writes the output column in place. For a
transition, use `vexec_python_transition` and define the Python overload as
`(state_type, vexec.batch_view) RETURNS state_type`. Register the C transition
with ordinary `CREATE AGGREGATE`. Both overloads must have the same owner and
compatible volatility and parallel declarations. The caller needs EXECUTE
on the worker. The same worker can process one row in ordinary SQL execution.

The Python argument is a dictionary. Its numeric values and bitmaps are
typed, native-endian `memoryview` objects over executor memory in either
layout. The numeric column types are `smallint`, `integer`, `bigint`,
`real` and `double precision`. Aggregate transitions also accept SQL `text`
input columns. With `vexec_python_transition`, the worker receives the
ordinary PL/Python representation of its SQL state and the selected rows
of one group.

| Field | How to use it |
| --- | --- |
| `count`, `first`, `rows` | Iterate `rows` when present, otherwise `range(first, first + count)`. Access only these selected logical rows. |
| `inputs` | Tuple of read-only column descriptors in declaration order. |
| `slots` | For selected ordinal `i` and logical row `r`, the physical slot `j` is `slots[i]` when present, otherwise `r`. A negative slot is NULL. |
| `validity` | Input with no bitmap has all physical slots valid. Otherwise test bit `j % 64` in word `j // 64` before reading. |
| `values`, `stride` | Read the input at `values[j * stride]`. Stride is in elements. |
| `output`, `nrows` | Scalar destination with capacity `nrows`. Write to `values[r * stride]` and set the validity bit for each non-NULL result. The bitmap starts clear. A transition receives `output=None`. |

**Saving the dictionary, a memoryview, or any array or tensor sharing its
storage after return is an error.** The prohibition includes storing it in
PL/Python's `SD` or `GD`. A model with independently owned weights can be
cached. A model retaining an input tensor from this call cannot. Make a copy
for retained data and finish device operations involving borrowed host memory
before returning.

The PyTorch example writes a dense CPU result with `torch.mul(..., out=...)`
and handles sparse inputs by logical index. NumPy ufuncs can likewise accept
a view of the output with `out=`. Frameworks that allocate their own output
require an explicit copy to that destination. GPU inference also requires
host/device transfers. [PyTorch direct-buffer example](pytorch_views.sql)

### PL/Python finalizers, window functions and table functions

Declare the SQL entry point with its PostgreSQL signature. Point it at the
corresponding symbol in `$libdir/vexec_python` and supply a same-name
`LANGUAGE plpython3u` overload in the same schema. Each overload declares
`TRANSFORM FOR TYPE vexec.batch_view` and follows the ownership, volatility,
parallel-safety and EXECUTE rules above. These declarations work with both
PostgreSQL and Arrow batches.

| SQL declaration | PL/Python worker signature |
| --- | --- |
| One-argument, read-only aggregate `FINALFUNC` using `vexec_python_final` | `(b vexec.batch_view) RETURNS void` |
| `WINDOW` function using `vexec_python_window` | `(b vexec.batch_view) RETURNS void` |
| `RETURNS TABLE (...)` or `RETURNS SETOF ...` using `vexec_python_table` | `(ordinary_input_args..., b vexec.batch_view) RETURNS integer` |

For example, these wrappers use three Python workers called `finish`,
`frame_sum` and `series`.

```sql
CREATE FUNCTION finish(bigint) RETURNS bigint
AS '$libdir/vexec_python', 'vexec_python_final'
LANGUAGE C IMMUTABLE STRICT SUPPORT vexec.vector_function;

CREATE FUNCTION frame_sum(integer) RETURNS bigint
AS '$libdir/vexec_python', 'vexec_python_window'
LANGUAGE C WINDOW IMMUTABLE SUPPORT vexec.vector_function;

CREATE FUNCTION series(integer) RETURNS TABLE (x integer, y bigint)
AS '$libdir/vexec_python', 'vexec_python_table'
LANGUAGE C IMMUTABLE STRICT SUPPORT vexec.vector_function;
```

**Finalizer.** Set `FINALFUNC = finish` in `CREATE AGGREGATE`. For each
selected logical row `r`, read `b['states']['nulls'][r]` before reading
`b['states']['values'][r]`. For a pass-by-value numeric SQL state these are
read-only, strided memoryviews of the group-state handles. For `text` and
`bytea`, each non-NULL entry is a read-only byte view of the PostgreSQL
payload. Text uses the server encoding. PostgreSQL fetches or decompresses
TOAST values when necessary. Write the numeric result at logical row `r` of
`b['output']` and set its validity bit. A strict wrapper receives only
non-NULL states. Ordinary PostgreSQL invokes the same worker for one state.

**Window.** Implement both modes of the worker for the same SQL result.
With `b['mode'] == 'stream'`, `VecWindowFunction` supplies selected input
rows in partition order and writable numeric output at the same logical
indices. `position` is the zero-based partition position of the first
selected row. `preceding` is the number of preceding rows or `-1` for
unbounded preceding. `exclude_current` identifies `EXCLUDE CURRENT ROW`.
Keep rolling values in `b['state']`, a dictionary shared across batches
and reset at every partition. Streaming workers and finalizers must be pure
and total over their declared inputs.

With `b['mode'] == 'frame'`, PostgreSQL's WindowAgg supplies the members
of the current frame in batches after applying its boundaries and exclusions.
Here `position` is the current output row's partition position and `state`
is fresh for each frame. Each call writes the cumulative frame result into
output slot **0**. The last chunk supplies the SQL result. An empty frame
produces one call with `count == 0`. This supports ordinary plans and frames
such as `RANGE`, `GROUPS` and frames ending in `FOLLOWING`.

**Table function.** The worker receives ordinary SQL inputs followed by
the view. Fill the numeric column descriptors in `b['outputs']` in SQL
declaration order, setting validity bits for non-NULL values. Return the
number of rows written, from zero through `b['nrows']`. Zero ends the scan.
`position` counts rows already emitted. The `state` dictionary belongs to
one invocation, including each outer row of a `LATERAL` join. A
`VecTableFunction` consumer reads the filled columns directly. A regular
FunctionScan materializes those results in PostgreSQL's tuplestore.

**Keeping a borrowed buffer or a derived view after the worker returns is
an error**, including in the window or table `state` dictionary. Store
independently owned values there. The regression example contains the full
Python bodies and compares the results in ordinary and vector plans.
[Runnable SQL declarations and workers](../../modules/vexec_python/sql/vexec_python_roles.sql)

### Direct partial aggregation functions

Use PostgreSQL's ordinary `CREATE FUNCTION` and `CREATE AGGREGATE`
declarations for parallel aggregation. Add `SUPPORT vexec.vector_function`
to each C function that supplies a vector implementation. The companion
symbol is specific to its role, so the same SQL function can also have a
separate scalar or transition companion. Each role can be registered
independently. Ordinary PostgreSQL plans use the row functions. A vector
combiner or deserializer can decline a batch for row-by-row evaluation.
The wire representation must be identical on both paths.

```sql
CREATE FUNCTION merge_states(internal, internal) RETURNS internal
AS '$libdir/my_udfs', 'merge_states'
LANGUAGE C IMMUTABLE PARALLEL SAFE SUPPORT vexec.vector_function;
CREATE FUNCTION encode_state(internal) RETURNS bytea
AS '$libdir/my_udfs', 'encode_state'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE SUPPORT vexec.vector_function;
CREATE FUNCTION decode_state(bytea, internal) RETURNS internal
AS '$libdir/my_udfs', 'decode_state'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE SUPPORT vexec.vector_function;

CREATE AGGREGATE total_readings(integer) (
  SFUNC = add_reading, STYPE = internal, FINALFUNC = finish_total,
  COMBINEFUNC = merge_states, SERIALFUNC = encode_state,
  DESERIALFUNC = decode_state, PARALLEL = SAFE
);
```

| SQL role | C declaration and buffer ownership |
| --- | --- |
| `SERIALFUNC` | Export `VEXEC_SERIAL_FUNCTION(symbol, ops)` with `VexecFinalOps`. Its pure, total callback reads the selected group states in `VexecFinalBatch` and writes the final `bytea` column to `VexecVectorOutput`. For a Datum result allocate each `bytea` in `out->memory`. Arrow views and offsets use the output's value and auxiliary buffers. |
| `DESERIALFUNC` | Export `VEXEC_DESERIAL_FUNCTION(symbol, ops)` with `VexecVectorOps.scalar` for each supported layout. Read the selected wire values from the single `bytea` input. Write decoded state pointers to `((Datum *) out->values)[row]` and mark non-NULL rows valid. Allocate the objects in `out->memory`, which lasts through the subsequent combine. Return false for unsupported or malformed input so the ordinary functions can evaluate the original rows in order. |
| `COMBINEFUNC` | Export `VEXEC_COMBINE_FUNCTION(symbol, ops)` with `VexecVectorOps.transition`. The input is one column of partial SQL states, or a `VEXEC_DATUM` column of decoded pointers for `internal`. Update the selected groups in input order. Allocate new retained internal states in `groups->memory`. A callback returning false must leave the groups and their contents intact. |

Ordinary PostgreSQL strictness and initial-state rules apply. A strict
deserializer skips NULL wire inputs. An `internal` combiner must be
non-strict and handle a NULL incoming state. Saving a borrowed wire buffer
or decoded state pointer in a group after return is an error. Copy any
contents the next call needs into group-owned memory.

In `EXPLAIN (ANALYZE, VERBOSE)`, `Vector SERIALFUNC Calls` is reported by the
partial producer. `Vector DESERIALFUNC Calls` and `Vector COMBINEFUNC Calls`
are reported by the combining stage. A normal Gather or partition exchange
can copy the serialized bytes between PostgreSQL processes. The direct
interface removes packing into SQL arrays and unpacking callback results at
the UDF boundary. When a partial VecAgg provides direct state columns,
VecRepartition groups row indices by destination and writes its frames from
those columns. `Frame Preparation Slot Rows` counts input rows staged
through tuple slots by the frame path. `Frame Gather Bytes` counts value
buffers assembled for encoding. `Frame Bytes Written` counts encoded
frames before the partition store adds its record header. These counters
describe the reporting participant. [C implementations used by the regression test](../../modules/vexec_test/vector_test.c)

### Reading a text column in a PL/Python aggregate

Both `vexec_python_transition` and `vexec_python_grouped_transition` accept
`text` inputs in `vexec.batch_view` and `vexec.raw_batch_view`. Call
`col['text_at'](i)` with the selected ordinal, from zero to `b['count'] - 1`.
The accessor applies the batch selection, join indices, dictionary codes,
and NULL bitmap. It returns `None` for SQL NULL and a read-only byte
`memoryview` for a value, including a zero-length view for an empty string.
For example, this aggregate sums byte lengths in the server encoding.

```sql
CREATE FUNCTION add_octets(s bigint, b vexec.batch_view) RETURNS bigint
LANGUAGE plpython3u IMMUTABLE TRANSFORM FOR TYPE vexec.batch_view AS $$
text_at = b['inputs'][0]['text_at']
total = s
for i in range(b['count']):
    value = text_at(i)
    if value is not None:
        total += len(value)
return total
$$;

CREATE FUNCTION add_octets(bigint, text) RETURNS bigint
AS '$libdir/vexec_python', 'vexec_python_transition'
LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;

CREATE AGGREGATE total_octets(text)
  (SFUNC = add_octets, STYPE = bigint, INITCOND = '0');
```

`col['layout']` identifies the physical representation as `datum`, `view`
or `offsets`. The accessor borrows the individual value's bytes directly.
PostgreSQL fetches or decompresses selected toasted Datums when necessary.
Decoding into a Python `str` is optional and allocates a string. Retaining
the accessor, the returned memoryview, or a derived view after the worker
returns is an error.

A `raw_batch_view` worker can call `col['text_buffers']()` once to borrow
the entire physical Arrow column. For `offsets` it returns
`(offsets, data)` with native int32 byte offsets and one byte buffer.
Value slot `j` is the slice `data[offsets[j]:offsets[j + 1]]`. For
`view` it returns `(records, *data_buffers)` with the 16-byte Arrow
StringView records, including their inline values. For `datum` it returns
`None`. Apply the selection, `row_validity`, and any join or dictionary
indices before reading a slot from these read-only buffers.

### Updating several groups in one PL/Python call

Declare a numeric transition with its normal SQL signature using
`'$libdir/vexec_python', 'vexec_python_grouped_transition'` and
`SUPPORT vexec.vector_function`. Its same-name PL/Python overload takes
`(b vexec.batch_view) RETURNS void` with the batch view transform. For selected
ordinal `i`, group `g = b['group_ids'][i]` (zero when the field is None)
owns `b['states']['values'][g]` and `b['states']['nulls'][g]`. Both state
views are writable, with one slot per participating group. Read input
columns in selection order and set the NULL flag when updating a state.
The state type must be a supported pass-by-value numeric type. PostgreSQL
applies STRICT and seeds a strict state without an initial value before the
batch call. Ordinary plans call the same worker with a single input and
group. Keep borrowed arrays and group-state views within the call.

### Evaluating overlapping frames in PL/Python

Use the window entry point `vexec_python_window_frames` with the same SQL
and worker signatures as `vexec_python_window`. Implement `mode == 'frames'`
and the ordinary `'frame'` mode. When WindowAgg can evaluate several frames
safely, all frames share the input columns. For output slot `i` from zero to
`frame_count - 1`, the read-only integer view `frames` holds eight integers
starting at `8*i`. The first is the current input row, the second the number
of spans (0 to 3), followed by pairs of inclusive start and exclusive end
indices in the input. Write the result at output slot `i`. The partition
position of that output is `position+i`. PostgreSQL applies peer boundaries
and exclusions. When a frame exceeds the chunk budget or lookahead cannot
preserve demand order, the worker receives ordinary frame chunks.

### Borrowing physical indices in PL/Python

With vexec_python 1.1, declare the worker's last parameter as
`b vexec.raw_batch_view` and use `TRANSFORM FOR TYPE vexec.raw_batch_view`.
Existing installations can run `ALTER EXTENSION vexec_python UPDATE`.
All worker roles accept this type. Keep a single matching worker signature
per role. If both view types are declared, the ordinary `batch_view`
overload takes precedence.

For each selected logical row, read `row_index[row]` if a join supplied an
index, otherwise use the logical row. For `encoding == 'constant'`, use
physical position zero. Check that position in `row_validity` before
reading its dictionary code. A missing bitmap means all entries are valid.
For `encoding == 'dictionary'`, `codes[position]` indexes the values.
For flat and constant inputs the position itself indexes the values.
Multiply the value index by `stride` when indexing the typed `values`
view. The maps and input buffers are read-only. These steps allocate no
array of resolved indices.

A worker can call `col['resolve_slots']()` once and reuse its result for
the duration of the invocation. It returns `None` for an unindexed flat
column or materializes one integer per selected row, with -1 for a NULL.
Retaining a batch, a derived view, or the resolver after return is an error,
including in Python globals, model objects, and asynchronous work.
