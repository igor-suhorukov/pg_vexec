# vexec_cluster

> **Experimental.** The SQL API for HDBSCAN and K-means may change in future releases.

[PostgreSQL in Docker](#cluster-vectors-in-docker) ·
[HDBSCAN with Vulkan](#run-hdbscan-with-vulkan) ·
[Analyze support tickets](#analyze-support-tickets-with-lance-and-sparql)

This optional [pg_vexec](../../README.md) extension clusters a column of
vectors on PostgreSQL 19. It reads the source with
the caller's privileges through PostgreSQL's executor. HDBSCAN supports CPU
and Vulkan execution, medoids and cluster quality scores. K-means supports
local and [distributed execution](#distributed-k-means) with CPU or Vulkan assignments.
[Distributed HDBSCAN](#distributed-hdbscan) can compute one global hierarchy
or fit each K-means cell independently.

## Build and install

Use a C++17 compiler, GNU patch, Git and PostgreSQL 19 development files.
The default root build includes `vexec_cluster`. When `HDBSCAN_SRC` is unset
or empty, the first build clones
[duckdb-hdbscan](https://github.com/igor-suhorukov/duckdb-hdbscan)
at commit [`4e0cc2a350ef668067a0aa858a10cef6c2ea3d0c`](https://github.com/igor-suhorukov/duckdb-hdbscan/commit/4e0cc2a350ef668067a0aa858a10cef6c2ea3d0c) under
`modules/vexec_cluster/.cache/`. Subsequent builds reuse that checkout,
including after `make clean`. The module compiles the C++ compute kernels
directly. It needs no upstream SQL engine, submodules, pgvector or Lance.
Build patches apply only to private copies of the kernel sources.

By default, `HDBSCAN_VULKAN=auto` detects `glslc` and Vulkan headers with
`VK_KHR_cooperative_matrix`. Use `HDBSCAN_VULKAN=1` to require them or
`HDBSCAN_VULKAN=0` to build for CPU only. Pass the same setting to
`make` and `make install`. On Debian trixie, install `glslc libvulkan-dev`
for the build. The shaders are embedded in the extension. GPU execution
requires the Vulkan loader (`libvulkan1` on Debian) and a Vulkan 1.2 compute
driver on the PostgreSQL server. The loader is opened on demand, so CPU
queries work even when it is absent.

To build just vexec and the clustering module from the pg_vexec root, run

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config EXTENSIONS="vexec vexec_cluster"
make PG_CONFIG=/usr/local/pgsql/bin/pg_config EXTENSIONS="vexec vexec_cluster" install
```

For offline builds set `export HDBSCAN_SRC=/absolute/path/to/duckdb-hdbscan`
before both commands. The supplied checkout is used as is and can be
read-only. To populate the cache separately, run
`make -C modules/vexec_cluster fetch-hdbscan` with the same `PG_CONFIG`.

The [image workflow](../../.github/workflows/publish-image.yml) builds
`vexec_cluster` with `HDBSCAN_VULKAN=1` on both `linux/amd64` and `linux/arm64`.
It tests HDBSCAN and K-means on Mesa's software Vulkan device (`llvmpipe`)
in a separate image, so the runners need no GPU.

The Docker build fetches the pinned sources using BuildKit. For a private
repository, set the Actions secret `HDBSCAN_TOKEN` in pg_vexec to a token
with read access to the contents of duckdb-hdbscan. The build mounts the
credential only for `fetch-hdbscan`. Public access needs no secret.

Install matching binaries on the gateway and all workers. Follow the
[preload instructions for vexec](../../README.md#use-an-existing-postgresql-19-server)
to use its vectorized planner. The clustering library loads on demand.
Use a fresh database for the new worker API.

```sql
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION vexec_cluster;

CREATE TABLE samples (id bigint PRIMARY KEY, embedding real[]);
INSERT INTO samples
SELECT i, ARRAY[100 * (i / 6), i % 6] FROM generate_series(0, 11) i;

SELECT * FROM vexec_cluster.kmeans('samples', 'id', 'embedding', 2) ORDER BY id;
SELECT * FROM vexec_cluster.hdbscan('samples', 'id', 'embedding',
                                    min_cluster_size => 3, min_samples => 2)
ORDER BY id;
```

## Cluster vectors in Docker

The [full, ML and MobilityDB images](../../README.md#docker-image-tags)
include `vexec_cluster` and support CPU execution without GPU drivers.
The base and Parquet images omit it. The [full and ML profiles](../../cli/pgvexec/README.md#extensions-and-profiles)
enable clustering automatically. Try the following command with
`v0.7.0-ml` and `--profile ml`, or use `v0.7.0-full` and `--profile full`.

```sh
docker run --rm --user postgres --entrypoint pgvexec \
  ghcr.io/igor-suhorukov/pg_vexec:v0.7.0-ml --profile ml -csv \
  -c "CREATE TEMP TABLE samples AS
        SELECT i AS id, ARRAY[100*(i/6),i%6]::real[] AS v FROM generate_series(0,11) i;
      SELECT * FROM vexec_cluster.hdbscan_medoids('samples','id','v',3,2) ORDER BY medoid_id"
```

For CPU execution start the following disposable PostgreSQL server and
enable the extension in each database as shown below. For GPU execution
skip this command and start the [Vulkan image](#run-hdbscan-with-vulkan)
instead. Both examples use the same table and SQL.

```sh
docker run -d --rm --name vexec-cluster --network none \
  -e POSTGRES_PASSWORD="$(openssl rand -hex 24)" \
  ghcr.io/igor-suhorukov/pg_vexec:v0.7.0-ml -c vexec.mode=auto
```

### Create sample data

Wait for the server, then create two groups of six points. All commands
connect through the container's local socket.

```sh
docker exec vexec-cluster sh -ec '
  for i in $(seq 1 60); do
    pg_isready -q -h 127.0.0.1 -U postgres && exit 0
    sleep 1
  done
  exit 1'

docker exec -i vexec-cluster psql -X -U postgres -v ON_ERROR_STOP=1 <<'SQL'
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_cluster;
CREATE TABLE samples (id bigint PRIMARY KEY, embedding real[]);
INSERT INTO samples
SELECT i, ARRAY[100 * (i / 6), i % 6] FROM generate_series(0, 11) i;

SELECT cluster_id, array_agg(id ORDER BY id) AS members
FROM vexec_cluster.kmeans('samples', 'id', 'embedding', 2)
GROUP BY cluster_id ORDER BY min(id);

SELECT cluster_id, array_agg(id ORDER BY id) AS members
FROM vexec_cluster.hdbscan('samples', 'id', 'embedding', 3, 2, backend => 'cpu')
GROUP BY cluster_id ORDER BY min(id);

SELECT * FROM vexec_cluster.hdbscan_medoids('samples', 'id', 'embedding', 3, 2)
ORDER BY medoid_id;
SQL
```

Expect groups 0–5 and 6–11 with medoids 2 and 8. Cluster numbers may
differ between runs. [K-means](#k-means) uses FP32 by default. Pass
`compute_precision => 'fp64'` for double precision. Run
`docker stop vexec-cluster` when finished or before starting another
container. This removes the sample data.

To run on a GPU, give the PostgreSQL process access to the device at
container startup. Follow the instructions for [Intel or AMD](#intel-or-amd)
or [NVIDIA](#nvidia).

## Run HDBSCAN with Vulkan

HDBSCAN runs inside PostgreSQL. The following Linux example adds the
Vulkan loader and Mesa drivers to the `19-ml` image.
Build it from the repository root, then start **one** container below.

```sh
docker build --build-arg BASE_IMAGE=ghcr.io/igor-suhorukov/pg_vexec:19-ml \
  -t pg-vexec:cluster-vulkan - < docker/simple/Dockerfile.hdbscan-vulkan
```

### Intel or AMD

Choose the render node on the host. Pass it to the container with
[`--device`](https://docs.docker.com/reference/cli/docker/container/run/#device)
and grant the PostgreSQL process access to its group.

```sh
ls -l /dev/dri/by-path/*-render
render=/dev/dri/renderD128
docker run -d --rm --network none --name vexec-cluster \
  --user postgres --device="$render" --group-add "$(stat -c %g "$render")" \
  -e PGDATA=/tmp/pgdata -e POSTGRES_PASSWORD="$(openssl rand -hex 24)" \
  pg-vexec:cluster-vulkan -c vexec.mode=auto
```

### NVIDIA

Configure the [NVIDIA Container Toolkit](https://docs.nvidia.com/datacenter/cloud-native/container-toolkit/latest/docker-specialized.html)
on the host. Expose GPU 0 with the `graphics` driver capability for Vulkan.

```sh
docker run -d --rm --network none --name vexec-cluster --runtime=nvidia \
  -e NVIDIA_VISIBLE_DEVICES=0 -e NVIDIA_DRIVER_CAPABILITIES=graphics,utility \
  -e POSTGRES_PASSWORD="$(openssl rand -hex 24)" \
  pg-vexec:cluster-vulkan -c vexec.mode=auto
```

If the runtime uses CDI, check the available names with `nvidia-ctk cdi list`.
Use `-e NVIDIA_VISIBLE_DEVICES=nvidia.com/gpu=0` for the first GPU or
`-e NVIDIA_VISIBLE_DEVICES=nvidia.com/gpu=all` for every GPU. Keep the
`graphics` capability for Vulkan.

### Verify GPU selection

[Create the sample data](#create-sample-data) in the running GPU container,
then run these commands. The trace reports the actual device and execution
backend for distances, minimum spanning tree (MST) and medoids.

```sh
docker exec -i vexec-cluster psql -X -U postgres -v ON_ERROR_STOP=1 <<'SQL'
SELECT index, name, device_type, int64_atomics, coopmat, selected
FROM vexec_cluster.hdbscan_vulkan_devices();
SELECT vexec_cluster.hdbscan_gpu_info(), vexec_cluster.hdbscan_backend();
SELECT * FROM vexec_cluster.hdbscan_vulkan_capabilities();
SELECT * FROM vexec_cluster.hdbscan_vulkan_support(4096, 512, min_samples => 5);

SET vexec_cluster.vulkan_trace = on;
SELECT * FROM vexec_cluster.hdbscan_with_medoids(
    'samples','id','embedding',3,2,backend => 'vulkan') ORDER BY id;
SELECT * FROM vexec_cluster.hdbscan_medoids(
    'samples','id','embedding',3,2,backend => 'vulkan') ORDER BY medoid_id;
SELECT * FROM vexec_cluster.hdbscan_last_profile();
SELECT * FROM vexec_cluster.kmeans(
    'samples','id','embedding',2, backend => 'vulkan') ORDER BY id;
SELECT vexec_cluster.hdbscan_vulkan_release();
SQL
```

On a GPU with 64-bit shader atomics the expected trace for this example
includes `distances=vulkan, MST=vulkan, medoids=vulkan`. The medoid vectors
are `{0,2}` and `{100,2}`. For a software test without GPU access, start
the Vulkan image without device flags and explicitly select
`device => 'llvmpipe'`. A device of type `cpu` runs shaders in software.
Stop the disposable server with `docker stop vexec-cluster`.

## Analyze support tickets with Lance and SPARQL

Which issues do enterprise customers report most often? Use SPARQL to
select customers from a knowledge graph, join their IDs to tickets in
Lance, then cluster the matching tickets by embedding. An AI agent can
use the counts and one representative subject per cluster to summarize
the results. The agent and any [MCP server](../../mcp/README.md) run
outside pg_vexec. If customer records already live in PostgreSQL,
[R2RML mappings](https://github.com/igor-suhorukov/pg_knowledge_base#r2rml)
can expose them as RDF without copying their rows.

This example uses the [ML image](../../cli/pgvexec/README.md#ml-docker-image)
and a temporary PostgreSQL database. The two-dimensional embeddings are
illustrative. With your own data, supply embeddings from your model.
Clustering works on `real[]` without pgvector. For
[Lance nearest-neighbor search](https://github.com/igor-suhorukov/pg_lance_tam#vector-search)
on `vector(n)` or `halfvec(n)` columns, install pgvector separately in the ML image.

```sh
docker run --rm -i --network none --user postgres --entrypoint pgvexec \
  ghcr.io/igor-suhorukov/pg_vexec:v0.7.0-ml --profile ml \
  --preload lance_tam --extension lance_tam \
  --extension pg_knowledge_base -bail -csv <<'SQL'
SELECT kb.sparql_update('INSERT DATA { <urn:enterprise> <urn:customerId> 101, 102 }');

CREATE TABLE tickets (id int, customer_id int, subject text, embedding real[]) USING lance;
INSERT INTO tickets VALUES
  (1, 101, 'Invoice missing',       '{0,0}'),
  (2, 102, 'Cannot find invoice',   '{0,1}'),
  (3, 101, 'No invoice for March',  '{0,2}'),
  (4, 102, 'Sign-in takes forever', '{10,0}'),
  (5, 101, 'Slow sign-in',          '{10,1}'),
  (6, 102, 'Login is slow',         '{10,2}'),
  (7, 101, 'Delay after sign-in',   '{10,3}'),
  (8, 102, 'Login stalls',          '{10,4}'),
  (9, 103, 'Login timed out',       '{10,5}');

CREATE TEMP TABLE selected AS
SELECT id, subject, embedding
FROM tickets
JOIN kb.sparql('SELECT ?customer_id WHERE { <urn:enterprise> <urn:customerId> ?customer_id }')
  AS customers(customer_id int) USING (customer_id);

SELECT count(*) AS tickets, max(subject) FILTER (WHERE is_medoid) AS example
FROM vexec_cluster.hdbscan_with_medoids('selected', 'id', 'embedding', 3, 2, 'cpu')
JOIN selected USING (id)
WHERE cluster_id >= 0
GROUP BY cluster_id
ORDER BY tickets DESC, example;
SQL
```

The join excludes customer 103. The final query counts the members of
each cluster and returns the subject of its medoid, the ticket with the
smallest sum of distances to the others in its cluster.

| tickets | example |
| ---: | --- |
| 5 | Login is slow |
| 3 | Cannot find invoice |

[HDBSCAN](#hdbscan) is experimental. It keeps
the input matrix in memory. The query excludes tickets it labels as noise
(`cluster_id = -1`).

## Input and results

The first arguments are `source regclass`, `id_column name` and
`embedding_column name`. Use a unique, non-NULL smallint, integer or bigint
ID for unambiguous joins and deterministic tie breaking. For composite keys use
[`kmeans_distributed`](#distributed-k-means). Uniqueness is the
caller's responsibility. Rows with NULL embeddings are skipped. Vectors
must be nonempty, one-dimensional and of equal length, with only finite,
non-NULL coordinates. Both methods default to Euclidean distance. Result order
is unspecified.

| Column | Required extensions besides vexec and vexec_cluster |
| --- | --- |
| `real[]`, `double precision[]`, `smallint[]`, `integer[]`, `bigint[]`, `numeric[]` | None on heap |
| `vector`, `halfvec`, `sparsevec` | `vector` (pgvector) |
| Numeric array in a table `USING lance` | `lance_tam` |
| `vector(n)` or `halfvec(n)` in a table `USING lance` | `lance_tam` and `vector` |

The table functions and aggregates resolve column types at call time. They check extension
ownership in the current database. Installing or dropping the optional
extensions requires no change to `vexec_cluster`. The Lance access method
exposes ordinary PostgreSQL and pgvector values. pgvector's own casts
convert its types to arrays. Sparse vectors are densified via `vector`
and are subject to its dimension limit.

### K-means

`kmeans(source, id_column, embedding_column, k, max_iterations => 100,
tolerance => 0.0001, distributed => false, backend => 'cpu',
device => '', compute_precision => 'fp32')` returns
`(id bigint, cluster_id integer, distance double precision)`. The cluster
number starts at zero. Distance is measured to the nearest final center.

Choose a positive `k` up to the number of
distinct vectors. The first center is the point with the smallest ID.
Each next point maximizes the distance to its nearest center, with smaller
IDs winning ties. Assignment ties go to the lower cluster number. Each
Lloyd iteration replaces nonempty centers with their means and retains
empty centers. Fitting stops when the largest center displacement is at
most `tolerance` or after `max_iterations` updates. Local fitting scans
the source once and retains the matrix in memory.

Both local and distributed K-means accept the following backends.

| Backend | How assignments are computed |
| --- | --- |
| `cpu` (default) | All work runs on the CPU. |
| `vulkan` or `gpu` | Require the nearest-center shader. An unavailable device or unsupported precision raises an error. |
| `auto` | For each batch, try a discrete GPU when rows × dimensions × centers reaches 4 million. A named device also enables smaller batches and integrated GPUs. Fall back to CPU if needed. |

The threshold is a heuristic. Driver startup, batch size and data transfers
can make the CPU faster on small inputs. Pass a device index or a substring
such as `device => 'NVIDIA'`. A software driver requires an explicit selector.
`SET vexec_cluster.vulkan_trace = on` reports the first assignment batch.

FP32 is the default for coordinates, distances and updated centers. The CPU
accumulates partial sums in FP64 in both modes. Seed selection, reductions
and convergence checks run on the CPU. The Vulkan shader assigns points
to centers during each update and the final pass. A local fit that fits in
one batch uploads the points once. With `compute_precision => 'fp64'` the
shader requires `shader_float64`. Use FP64 for close points or large values
that round together in FP32, such as 16777216 and 16777217.

```sql
SELECT * FROM vexec_cluster.kmeans('samples','id','embedding',2,
                                   backend => 'auto');
SELECT * FROM vexec_cluster.kmeans('samples','id','embedding',2,
                                   backend => 'vulkan', compute_precision => 'fp64');
```

With `vexec_cluster.vulkan_coopmat = on`, supported GPUs can compute FP32
assignments using FP16 matrix inputs and FP32 accumulation. This experimental
path can change distances and assignments. It falls back to ordinary FP32
for unsupported devices and coordinates outside the FP16 range. Explicit
FP64 uses a separate shader.

### Distributed K-means

Install `vexec_cluster` on every participant and load a provider on the
gateway. The `vexec_dist` provider in `disributed_ai_postgres` uses its managed
foreign tables and returns `tenant` as `partition_id`. For a managed relation
`docs(tenant int, id bigint, embedding real[])` with unique `(tenant,id)`, run

```sql
SELECT partition_id AS tenant, id, cluster_id, distance
FROM vexec_cluster.kmeans_distributed('docs', 'id', 'embedding', 8)
ORDER BY tenant, id;
```

The fit spans all visible tenants. The partition ID identifies the input
row and breaks equal-ID seed ties. It does not create separate models.
Seeds break ties by ascending `(id, partition_id)`. The remaining options
match `kmeans`, with distributed execution implicit. When IDs are globally
unique, `kmeans('docs','id','embedding',8,distributed => true)` returns the
usual three columns. A missing provider raises an error. Local fitting over
a foreign table reads the vectors into the calling backend.

The gateway resolves the input once, sends the current centers on each
pass and combines sums and counts in FP64. The seed phase requires one
scan per center. Each Lloyd update needs one more scan. Workers return
individual assignments only after the last update. Floating-point summation
order can affect nearly tied assignments. Vulkan workers batch up to 65,536
rows or 16 MiB of coordinates, whichever is smaller, with at least one row.

#### Standalone workers

`kmeans_step` runs one pass on a table or view under the caller's permissions.
Any PostgreSQL client can call it. Keep the input and settings fixed across
passes. This example uses the [sample table](#build-and-install).

```sql
SELECT * FROM vexec_cluster.kmeans_step('samples','id','embedding','seed');
SELECT cluster_id, point_count, coordinates
FROM vexec_cluster.kmeans_step('samples','id','embedding','update',
                               '{{0,0},{100,0}}') ORDER BY cluster_id;
SELECT row_id, cluster_id, distance
FROM vexec_cluster.kmeans_step('samples','id','embedding','assign',
                               '{{0,2.5},{100,2.5}}') ORDER BY row_id;
```

| Phase | Centers (`float8[]`) | Response on each worker |
| --- | --- | --- |
| `seed` | Empty for the first seed, then one row per selected center | At most one candidate with ID, partition, coordinates and **squared** distance to its nearest center. Choose the largest distance globally, breaking ties by key. |
| `update` | Current matrix | One count and coordinate sum per center, including zeros. Add the sums and divide by the total count. Retain empty centers. |
| `assign` | Final matrix | One ID, partition, cluster and Euclidean distance per usable vector. |

Optional arguments after `centers` are `backend`, `device`, `compute_precision`,
`coopmat`, `partition_column`, `bucket` and `buckets`. The partition defaults
to zero. With an integer partition column the worker returns its value
and scans rows whose nonnegative remainder modulo `buckets` equals `bucket`.
Use the defaults 0 and 1 to scan the entire relation.

A C transport can register the [provider interface](../../include/vexec_kmeans.h)
at library load time. Its plan owns routing and snapshot consistency.
Its dispatch function calls the receiver for every typed worker row in
deterministic order. The coordinator owns seeding, reductions, convergence
and result materialization. It frees the dispatch workspace after each pass.

The provider also accepts archived buckets and shared Lance datasets.
Archive and live reads use disjoint date ranges. Shared scans pin one
manifest and divide its fragments between owners. With no integer
`tenant` column the provider returns partition 0.

### Distributed HDBSCAN

Install matching builds of `vexec_cluster` on all nodes and load the
`vexec_dist` provider on the gateway. Use a fresh installation. The two
modes share the same SQL interface and distributed K-means routing step.

```sql
-- One density hierarchy with cross-cell neighborhoods.
SELECT partition_id, id, kmeans_id, cluster_id, probability
FROM vexec_cluster.hdbscan_distributed(
    'docs', 'id', 'embedding',
    min_cluster_size => 12, min_samples => 5, k => 6, mode => 'global')
ORDER BY partition_id, id;

-- Independent fits on up to four nodes, including nodes with no docs buckets.
SELECT kmeans_id, cluster_id, count(*) AS points, avg(probability) AS strength
FROM vexec_cluster.hdbscan_distributed(
    'docs', 'id', 'embedding',
    min_cluster_size => 12, min_samples => 5, k => 8, mode => 'local',
    max_workers => 4)
GROUP BY kmeans_id, cluster_id
ORDER BY kmeans_id, cluster_id;

-- Inspect the completed fit in the same session.
SELECT worker, count(*) AS cells, sum(n_rows) AS points
FROM vexec_cluster.hdbscan_distributed_last_workers()
GROUP BY worker ORDER BY worker;

SELECT * FROM vexec_cluster.hdbscan_distributed_last_profile();
```

Each non-NULL vector produces one row. The pair `(partition_id, id)` must
be unique. The gateway sorts by `(id, partition_id)` for deterministic
ties. `kmeans_id` identifies the routing cell. `cluster_id` identifies a
density cluster across the whole result, starting at zero. Noise always
has label `-1`. `probability` is the HDBSCAN membership strength.

| Option | Default | Meaning |
| --- | --- | --- |
| `k` | 4 | Maximum K-means cells. Routing stops early when distinct vectors run out. Empty cells are skipped. |
| `mode` | `global` | `global` computes a single exact fit. `local` runs independent fits and can split a cluster at a cell boundary. |
| `max_workers` | 0 | Limit concurrent local density fits. Zero uses up to one worker per nonempty cell. |
| `workers` | `'{}'::text[]` | Restrict local fits to named workers in preference order. The empty array enables automatic selection. |
| `min_cluster_size`, `min_samples` | 5, -1 | Minimum cluster size and neighbor rank excluding self. -1 uses the minimum cluster size. |
| `metric`, `alpha` | `euclidean`, 1 | HDBSCAN supports `euclidean`, `sqeuclidean` and `l1`. K-means routing always uses squared L2. |
| `cluster_selection_method`, `cluster_selection_epsilon` | `eom`, 0 | Select by stability or use `leaf`. A positive epsilon merges fine splits. |
| `allow_single_cluster`, `max_cluster_size`, `max_cluster_size_fraction` | false, 0, 0 | Apply selection limits per fit. In local mode the fraction refers to the cell size. |
| `max_iterations`, `tolerance` | 20, 0.0001 | K-means stopping criteria. |
| `backend`, `device`, `compute_precision` | `cpu`, empty string, `fp32` | K-means assignment settings. Density searches run on the CPU in FP32. |

In **local** mode the gateway combines each K-means cell across all
source buckets and queues the largest cells first. Each selected worker
receives one whole cell at a time. It builds a KD-tree, computes core
distances, builds a mutual reachability tree with Borůvka's algorithm
and selects clusters independently. As soon as a worker finishes it can
take another cell. The gateway offsets nonnegative labels in cell order,
so completion order does not affect the result.

The gateway chooses accepting workers with unexpired leases from
`vexec_dist.worker` on the authority. It tries source owners first and can
use additional nodes even when one owner holds every input row. Each
selected node receives raw coordinates and needs a matching installation,
server permissions and a user mapping. To confine computation to specific
nodes, pass e.g. `workers => ARRAY['alpha','beta']`. Unknown or inactive
names fail the query. An imported MVCC snapshot restricts computation to
the input owners. The worker limit applies to the density step only.
The usual resource limits still apply to both steps.

Concurrency is bounded by the number of nonempty cells, eligible nodes
and any positive `max_workers` limit. One cell occupies one node. Choose
`k` above the worker count to give faster workers more tasks, keeping in
mind that changing `k` also changes the boundaries of independent fits.

In **global** mode workers search within cells and across unordered cell
pairs. Each worker returns its closest distances. The gateway merges the
lists to find the global core distance of each point. Large neighbor
ranks can use the shorter list of farthest distances. Workers then build
partial spanning trees with those global core distances. KD-tree bounds
and component membership prune candidate subtrees. Cell pairs can be
skipped when their lower bound cannot improve either neighborhood or the
current connected tree. The gateway reduces the partial trees with
Kruskal's algorithm, verifies connectivity and runs hierarchy selection
once. Equal-weight edges use both endpoint indices as tie-breakers.

The profile describes the last successful distributed fit in this backend.
It reports input rows and dimensions, nonempty cells, source owners,
executed and skipped tasks, and point-to-point distance evaluations during
density search. The counter excludes K-means work and bounding-box tests.
`owners` counts input owners. `hdbscan_distributed_last_workers()` reports
`kmeans_id`, `worker`, `n_rows` and `distance_evaluations` per completed
cell for the same role and session. A global fit or empty input clears
the worker list.

**Gateway memory and temporary storage.** The final K-means pass streams
vectors to a PostgreSQL temporary file on the gateway. Allow up to 4 × N × D
bytes of temporary storage for N vectors of D dimensions, in addition to
ordinary query spills. The file follows `temp_tablespaces` and
`temp_file_limit`. PostgreSQL removes it on completion or abort.

The gateway reads the file in chunks for both modes, including `k = 1`.
Each outgoing FP32 coordinate chunk targets the smaller of `work_mem` and
1 MiB. The resource provider can lower that target. At least one complete
vector must fit. Serialization and libpq buffers require additional space.
The profile reports the logical FP32 input size in `spooled_bytes`, the
number of coordinate chunks sent in `point_chunks` and the largest FP32
payload in `max_chunk_bytes`. These counters exclude protocol overhead.

For C populated cells and effective neighbor rank M, the gateway keeps
O(N) keys, row positions and labels, plus K-means centers and cell bounds.
Global mode also needs O(N × min(M, N−M)) neighbor storage, O(C²) task
descriptors and O(N) edges for tree reduction. The gateway holds metadata
and replies for up to one job per active worker. Each worker builds its KD-tree in
memory for one cell or, in global mode, a pair of cells. PostgreSQL
allocation limits still apply to a worker's matrix and result arrays.
Global mode may exchange O(C × N × D) coordinates. Local mode sends each
point to one density worker. High dimensions, overlapping cells and ties
can weaken pruning. There is no general subquadratic runtime guarantee.

### HDBSCAN

The three functions take the same arguments. The first five are compatible
with version 1.0. All subsequent arguments are optional.

| Function | Result columns |
| --- | --- |
| `hdbscan` | `id bigint, cluster_id integer, probability real` |
| `hdbscan_with_medoids` | The same columns plus `is_medoid boolean` |
| `hdbscan_medoids` | `cluster_id integer, medoid_id bigint, embedding real[]` |

A medoid is the cluster member with the smallest sum of distances to other
members. The lowest ID wins an exact tie. The returned vector contains the
float32 coordinates used for the fit. Noise has cluster number `-1` and
never contributes a medoid. Use `hdbscan_with_medoids` to get labels and
representatives in a single fit.

| Option | Default | Meaning |
| --- | --- | --- |
| `min_cluster_size` | `5` | Minimum cluster size, at least 2 |
| `min_samples` | `-1` | Neighbors for core distance. `-1` uses the minimum cluster size |
| `backend` | `'auto'` | `cpu`, `vulkan` (alias `gpu`) or `auto` |
| `device` | `''` | Session choice, or a quoted device index or case-sensitive name substring |
| `metric` | `'euclidean'` | Also accepts `sqeuclidean`, `cosine` and `l1` |
| `alpha` | `1` | Positive distance scaling parameter |
| `cluster_selection_epsilon` | `0` | Nonnegative cluster merge threshold |
| `cluster_selection_method` | `'eom'` | Excess of mass or `leaf` |
| `allow_single_cluster` | `false` | Allow the root cluster |
| `max_cluster_size` | `0` | Upper size limit during selection, 0 disables it |
| `max_cluster_size_fraction` | `0` | For a fraction in (0, 1), relabel clusters at or above this share as noise |

`cpu` uses one CPU thread. With no device specified, `auto` considers a
discrete GPU when rows² × dimensions reaches 30 billion, or 1 billion with
a cached context. Naming a device also enables small workloads in `auto`.
It falls back to CPU when the requested device or kernel is unavailable.
`vulkan` requires a working device and skips the cost thresholds.
The GPU distance kernel requires `min_samples` at most 32 and less than
the number of input rows. When this limit is exceeded, functions returning
medoids can still compute medoid sums on the GPU after a CPU fit. Explicit
Vulkan calls without medoids reject unsupported neighbor counts. If the device
lacks 64-bit atomics, Vulkan can still compute distances and the CPU builds
the MST. Cluster selection and final labeling always run on the CPU.
Medoid sums use Vulkan when eligible, with CPU fallback. Floating-point
rounding can change near ties.

`hdbscan_vulkan_devices()` lists devices and capabilities. An empty result
means no usable device or a CPU-only build. `hdbscan_gpu_info()` probes
the chosen device and reports the reason when unavailable.
`hdbscan_backend()` reports the preferred backend for large jobs.
All three functions accept an optional `device` argument.
`SET vexec_cluster.vulkan_device = '0'` sets a session default.
A nonempty per-call selector overrides it. PostgreSQL reuses pipelines in
the session and releases them on device change or disconnect.
`SELECT vexec_cluster.hdbscan_vulkan_release();` frees the pipelines and
logical device immediately. The Vulkan instance and driver stay loaded
until the session ends. This avoids repeated driver loads that can exhaust
static TLS space in NVIDIA containers. Reconnect after changing the
driver configuration.

Additional session settings default to `off`.

| Setting | Effect |
| --- | --- |
| `vexec_cluster.vulkan_trace` | Show actual stages in a notice and log per-round progress on the server |
| `vexec_cluster.vulkan_force_medoids` | Skip the medoid cost threshold for Vulkan fits in `auto` |
| `vexec_cluster.vulkan_expanded` | Experiment with distances computed from squared norms and dot products |
| `vexec_cluster.vulkan_coopmat` | Try FP16 cooperative matrices on supported devices for metrics other than `l1`, with FP32 fallback |

The experimental distance modes can change labels and probabilities.
The standalone `hdbscan` function computes pairwise distances locally,
with quadratic work in row count. For distributed KD-tree search use
[`hdbscan_distributed`](#distributed-hdbscan). Both local algorithms retain the input
matrix in backend memory under PostgreSQL's single-allocation limit.
Allow additional memory for IDs, algorithm state and GPU buffers.

### Cluster each group

`hdbscan_agg(id, embedding [, options])` returns an array of
`hdbscan_member` records ordered by ID. Each record contains the same four
columns as `hdbscan_with_medoids`. `hdbscan_relative_validity_agg(label,
embedding [, options])` returns the score for each group. Both aggregates
accept `hdbscan_options(...)` with the named options above. Options must
be constant within each group. Omit them for the defaults. NULL embeddings
are skipped and groups with no usable vectors return NULL. Each group keeps
its matrix in memory. The aggregates have no partial combine step.

```sql
WITH batches AS (
    SELECT batch, id, embedding
    FROM samples CROSS JOIN generate_series(1,2) batch
), fitted AS (
    SELECT batch, vexec_cluster.hdbscan_agg(id, embedding,
               vexec_cluster.hdbscan_options(3,2, backend => 'auto')) AS members
    FROM batches GROUP BY batch
)
SELECT batch, m.* FROM fitted CROSS JOIN LATERAL unnest(members) m
WHERE m.is_medoid ORDER BY batch, m.id;
```

### Score an existing clustering

`hdbscan_relative_validity(source, label_column, embedding_column,
min_samples => 5, backend => 'auto', device => '', metric => 'euclidean',
alpha => 1)` computes the approximate DBCV score using the same distance
and MST kernels. Supply an integer label column. NULL and negative labels
represent noise. The result is NULL for fewer than two points or all noise.

```sql
CREATE TEMP TABLE labeled AS
SELECT s.embedding, h.cluster_id
FROM samples s JOIN vexec_cluster.hdbscan('samples','id','embedding',3,2) h USING (id);
SELECT vexec_cluster.hdbscan_relative_validity('labeled','cluster_id','embedding',2);
```

### Inspect device limits and time individual stages

`hdbscan_vulkan_capabilities([device])` reports measured subgroup width,
workgroup limits, FP64 support, cooperative matrix shapes and the largest
device-local and host-visible device-local heaps. The last value measures
memory visible to the host, which can indicate the effect of Resizable BAR
on a discrete GPU. Integrated GPUs can expose shared memory this way too.

`hdbscan_vulkan_support(n_rows, dimensions, min_samples, metric, alpha,
device, medoid_rows, medoid_pairs)` checks the kernel limits without
allocating a dataset. Only the first two arguments are required. The
medoid check defaults to a single cluster. For a known clustering pass
the total membership of non-singleton clusters and the sum of their
squared sizes. The check includes the normal medoid cost threshold.
Use `SET vexec_cluster.vulkan_force_medoids = on` to skip that threshold.
An eligible input can still exceed available GPU memory.

`hdbscan_last_profile()` reports the most recent successful HDBSCAN
computation in this session, including the last evaluated group for an
aggregate. Stage times are elapsed milliseconds, including dispatch and
transfers. The first stage includes device setup. Selection includes CPU
postprocessing or scoring. SQL input scans and output conversion are excluded.

## Tests

With `HDBSCAN_SRC` exported, the [test harness](../../test/vexec/run.sh)
includes the module in `test/vexec/run.sh suite vanilla`. To run only the module tests from this directory
against installed binaries, use

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config installcheck
psql -X -d fresh_database -f test/optional.sql
psql -X -d fresh_lance_database -v lance=1 -f test/optional.sql
```

Run `psql -X -v device=NVIDIA -f test/vulkan.sql` against a database with
the extension installed. Substitute a listed name or index. The following
commands compare CPU and Vulkan across dimensions, sizes, metrics and
precisions, then time HDBSCAN stages and end-to-end K-means runs. The image
workflow runs both correctness tests on Mesa's software device.

```sh
psql -X -v device=NVIDIA -f test/vulkan_matrix.sql
psql -X -v device=NVIDIA -v rows=2048 -v dims=64 -v runs=3 -f bench/vulkan.sql
```

The two optional tests each need a fresh database with pgvector available.
For the Lance test preload `lance_tam` and configure `lance.default_location`
on the server. The `disributed_ai_postgres` sandbox runs the two-gateway
test when `DIST_KMEANS=1` is set.
