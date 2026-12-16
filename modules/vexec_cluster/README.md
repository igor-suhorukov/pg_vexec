# vexec_cluster

> **Experimental.** The SQL API for HDBSCAN and K-means may change in future releases.

[PostgreSQL in Docker](#cluster-vectors-in-docker) ·
[HDBSCAN with Vulkan](#run-hdbscan-with-vulkan)

This optional [pg_vexec](../../README.md) extension clusters a column of
vectors on PostgreSQL 19 and the Cloudberry port. Both functions read the
source with the caller's privileges through PostgreSQL's executor. They
return one row per non-NULL embedding and leave the source unchanged.

## Build and install

Use a C++17 compiler, GNU patch, Git and PostgreSQL 19 development files.
The default root build includes `vexec_cluster`. When `HDBSCAN_SRC` is unset
or empty, the first build clones
[duckdb-hdbscan](https://github.com/igor-suhorukov/duckdb-hdbscan)
at `2a86f42bc51f3e9fd4104abf4a40f70ca1bb0b4a` under
`modules/vexec_cluster/.cache/`. Subsequent builds reuse that checkout,
including after `make clean`. Only the CPU engine is compiled. The build
applies two cancellation checks to a private copy of `cpu_hdbscan.cpp`.
DuckDB, Vulkan, pgvector and Lance are all unnecessary for the build.

To build just vexec and the clustering module from the pg_vexec root, run

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config EXTENSIONS="vexec vexec_cluster"
make PG_CONFIG=/usr/local/pgsql/bin/pg_config EXTENSIONS="vexec vexec_cluster" install
```

For offline builds set `export HDBSCAN_SRC=/absolute/path/to/duckdb-hdbscan`
before both commands. The supplied checkout is used as is and can be
read-only. To populate the cache separately, run
`make -C modules/vexec_cluster fetch-hdbscan` with the same `PG_CONFIG`.

The [image workflow](../../.github/workflows/publish-image.yml) fetches
the dependency in the Docker build stage using BuildKit. For a private
repository, set the Actions secret `HDBSCAN_TOKEN` in pg_vexec to a token
with read access to the contents of duckdb-hdbscan. The build mounts the
credential only for `fetch-hdbscan`. Public access needs no secret.

Install the same binaries on each Cloudberry node. Follow the [preload instructions
for vexec](../../README.md) to use its vectorized planner. The clustering
library loads on demand. On the port install `gp_core` before `vexec_cluster`
so that the installer registers the segment worker.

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

The PostgreSQL extension runs both algorithms on the CPU. You can also
[run HDBSCAN with Vulkan](#run-hdbscan-with-vulkan) on the same data outside
PostgreSQL.

From the pg_vexec repository root, build the base image from the current
commit with Docker Buildx. If the HDBSCAN repository is private, export a
read-only token as `HDBSCAN_TOKEN` first. Both image builds below pass the
credential through a BuildKit secret.

```sh
git archive HEAD | \
  HDBSCAN_NETRC="${HDBSCAN_TOKEN:+machine github.com login x-access-token password $HDBSCAN_TOKEN}" \
  docker buildx build --load --secret id=hdbscan_netrc,env=HDBSCAN_NETRC \
  --build-arg REVISION="$(git rev-parse HEAD)" \
  -f docker/simple/Dockerfile.base -t pg-vexec:cluster -
```

Start a disposable PostgreSQL 19 instance with no network access. The
commands below connect through the container's local socket.

```sh
docker run -d --rm --name vexec-cluster --network none \
  -e POSTGRES_PASSWORD="$(openssl rand -hex 24)" \
  pg-vexec:cluster -c vexec.mode=auto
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
FROM vexec_cluster.hdbscan('samples', 'id', 'embedding', 3, 2)
GROUP BY cluster_id ORDER BY min(id);
SQL
```

Each query should return two groups, IDs 0–5 and IDs 6–11. Compare the
members of each group because cluster numbers can differ across runs.
Keep this container running for the export below. When finished, run
`docker stop vexec-cluster` to remove the container and its sample data.

## Run HDBSCAN with Vulkan

This Linux example runs the upstream HDBSCAN implementation in a separate
`hdbscan:vulkan` container. Only this container needs GPU access. The
PostgreSQL function `vexec_cluster.hdbscan` always uses the CPU.

From the pg_vexec repository root, build the [Vulkan image](../../docker/simple/Dockerfile.hdbscan-vulkan).
It uses the same HDBSCAN revision as pg_vexec and includes Mesa drivers for
Intel and AMD GPUs. On NVIDIA hosts the container runtime supplies the driver.

```sh
HDBSCAN_NETRC="${HDBSCAN_TOKEN:+machine github.com login x-access-token password $HDBSCAN_TOKEN}" \
  docker buildx build --load --secret id=hdbscan_netrc,env=HDBSCAN_NETRC \
  -t hdbscan:vulkan - < docker/simple/Dockerfile.hdbscan-vulkan
```

In a fresh working directory, export the sample vectors from the running
PostgreSQL container. `array_to_json` converts each array to a bracketed list.

```sh
docker exec vexec-cluster psql -X -U postgres -v ON_ERROR_STOP=1 \
  -c 'COPY (SELECT id, array_to_json(embedding) AS embedding FROM samples ORDER BY id)
      TO STDOUT WITH (FORMAT csv, HEADER)' > samples.csv
```

Save this SQL script next to `samples.csv` and run it with one of the GPU
commands below. It lists the devices visible inside `hdbscan:vulkan`,
reports the selected device and clusters the exported vectors.

```sh
cat > cluster.sql <<'SQL'
SELECT index, name, device_type, selected FROM hdbscan_vulkan_devices();
SELECT hdbscan_gpu_info();
CREATE TABLE points AS
SELECT * FROM read_csv('samples.csv', header = true,
                        columns = {'id':'BIGINT', 'embedding':'FLOAT[]'});
SELECT label, list(key ORDER BY key) AS members
FROM hdbscan('SELECT id, embedding FROM points ORDER BY id',
             min_cluster_size := 3, min_samples := 2, backend := 'vulkan')
GROUP BY label ORDER BY min(key);

-- Release cached Vulkan resources before the CLI exits.
SET hdbscan_vulkan_device = '__no_device__';
SET VARIABLE cleanup_info = hdbscan_gpu_info();
SQL
```

The final two statements work around a shutdown crash observed with NVIDIA
driver 570.195.03. In this revision, changing the selector and calling
`hdbscan_gpu_info()` releases the previous device. The name `__no_device__`
deliberately matches nothing. Keep these statements after the last GPU query.

### Intel or AMD

Choose the GPU's render node on the Docker host. Docker's
[`--device` flag](https://docs.docker.com/reference/cli/docker/container/run/#device)
passes that device to the container. Adjust the path to match the host.
For Intel, replace `AMD` with `Intel` in the SQL setting.

```sh
ls -l /dev/dri/by-path/*-render
render=/dev/dri/renderD128
docker run --rm -i --network none --device="$render" \
  -v "$PWD/samples.csv:/data/samples.csv:ro" hdbscan:vulkan \
  -cmd "SET hdbscan_vulkan_device = 'AMD';" < cluster.sql
```

### NVIDIA

Configure the [NVIDIA Container Toolkit](https://docs.nvidia.com/datacenter/cloud-native/container-toolkit/latest/docker-specialized.html)
on the Docker host. This command exposes GPU 0 and requests the `graphics`
driver capability for Vulkan.

```sh
docker run --rm -i --network none --runtime=nvidia \
  -e NVIDIA_VISIBLE_DEVICES=0 -e NVIDIA_DRIVER_CAPABILITIES=graphics,utility \
  -v "$PWD/samples.csv:/data/samples.csv:ro" hdbscan:vulkan \
  -cmd "SET hdbscan_vulkan_device = 'NVIDIA';" < cluster.sql
```

### Verify GPU selection

Check the row with `selected = true` and the name from `hdbscan_gpu_info()`.
For a hardware run, look for `integrated` or `discrete` in `device_type`.
The expected groups are again IDs 0–5 and 6–11.

Both commands select a device by a case-sensitive substring of its name.
The query fails if no device matches. For a software check, omit
`--device="$render"` and the `-cmd` option with its SQL argument from the
Intel or AMD command. Mesa's `llvmpipe` runs Vulkan on the CPU.

## Input and results

The first arguments are `source regclass`, `id_column name` and
`embedding_column name`. Use a unique, non-NULL smallint, integer or bigint
ID for unambiguous joins and deterministic tie breaking. Uniqueness is the
caller's responsibility. Rows with NULL embeddings are skipped. Vectors
must be nonempty, one-dimensional and of equal length, with only finite,
non-NULL coordinates. Both methods use Euclidean distance. Result order
is unspecified.

| Column | Required extensions besides vexec and vexec_cluster |
| --- | --- |
| `real[]`, `double precision[]`, `smallint[]`, `integer[]`, `bigint[]`, `numeric[]` | None on heap |
| `vector`, `halfvec`, `sparsevec` | `vector` (pgvector) |
| Numeric array in a table `USING lance` | `lance_tam` |
| `vector(n)` or `halfvec(n)` in a table `USING lance` | `lance_tam` and `vector` |

The two entry points resolve column types at call time. They check extension
ownership in the current database. Installing or dropping the optional
extensions requires no change to `vexec_cluster`. The Lance access method
exposes ordinary PostgreSQL and pgvector values. pgvector's own casts
convert its types to arrays. Sparse vectors are densified via `vector`
and are subject to its dimension limit.

### K-means

`kmeans(source, id_column, embedding_column, k, max_iterations => 100,
tolerance => 0.0001, distributed => false)` returns
`(id bigint, cluster_id integer, distance double precision)`. The cluster
number starts at zero. Distance is measured to the nearest final center.

K-means uses double precision. Choose a positive `k` up to the number of
distinct vectors. The first center is the point with the smallest ID.
Each next point maximizes the distance to its nearest center, with smaller
IDs winning ties. Assignment ties go to the lower cluster number. Each
Lloyd iteration replaces nonempty centers with their means and retains
empty centers. Fitting stops when the largest center displacement is at
most `tolerance` or after `max_iterations` updates. Local fitting scans
the source once and retains the matrix in memory.

### Distributed K-means on Cloudberry

Run on the coordinator over a hash- or randomly distributed table.

```sql
CREATE TABLE parts (id bigint, embedding real[]) DISTRIBUTED BY (id);
INSERT INTO parts SELECT * FROM samples;
SELECT * FROM vexec_cluster.kmeans('parts', 'id', 'embedding', 2,
                                   distributed => true) ORDER BY id;
```

The port's `EXECUTE ON ALL SEGMENTS` dispatches the worker for each pass.
Each segment scans its own rows once per seed and returns one candidate.
During each update the coordinator broadcasts the centers and combines
per-cluster sums and counts from every segment. Only the final scan sends
individual assignments to the coordinator. The coordinator holds the
centers and partial statistics during fitting. Input vectors stay on the
segments apart from seed candidates. Different floating-point summation
orders can affect assignments near ties.

Distributed mode rejects replicated tables and requires a Cloudberry
coordinator. Use the local mode to fit a replicated table or to gather
distributed rows for a local fit.

### HDBSCAN

`hdbscan(source, id_column, embedding_column, min_cluster_size => 5,
min_samples => -1)` returns `(id bigint, cluster_id integer, probability real)`.
Noise has cluster number `-1` and probability zero. `min_cluster_size` must
be at least two. Use a positive neighbor count or `-1` to use the cluster
size. Input is ordered by ID for reproducible edge ties.

The CPU implementation uses float32 coordinates, excess of mass cluster
selection and one thread per backend. It runs locally, including on the
Cloudberry coordinator, with quadratic distance work in the row count.
Both local algorithms allocate the input matrix in backend memory under
PostgreSQL's single-allocation limit. Allow additional memory for row IDs,
algorithm state and results. Large integers and decimals can lose precision
when converted to floating point.

## Tests

With `HDBSCAN_SRC` exported, the [test harness](../../test/vexec/run.sh)
includes the module in `test/vexec/run.sh suite vanilla` and
`test/vexec/run.sh cluster`. To run only the module tests from this directory
against installed binaries, use

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config installcheck
psql -X -d fresh_database -f test/optional.sql
psql -X -d fresh_lance_database -v lance=1 -f test/optional.sql
psql -X -d cloudberry_database -f test/cloudberry.sql
```

The two optional tests each need a fresh database with pgvector available.
For the Lance test preload `lance_tam` and configure `lance.default_location`
on the server. The coordinator test uses the port's `gp_core` and `gp_sql`.
It checks contributions from each segment and compares both planner
settings. If pgvector is available, it also exercises distributed fitting
with all three pgvector types.
