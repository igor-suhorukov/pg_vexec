# vexec_pgvector

[vexec](../../README.md)'s kernel pack for [pgvector](https://github.com/pgvector/pgvector)
(`pg_vector_executor.md` §3.17, phase VK).  An extension of its own: it
declares, in vexec's registry of kernel packs, what vexec cannot know of
pgvector's distances, so that a qual or a target over them runs a batch's
rows at a time in vexec's vector nodes, where it ran row by row.  It brings
no kernel of its own: vexec calls pgvector's own functions through fmgr,
with one prepared call frame, so every result is pgvector's.

- **What it declares.**  Every distance of `vector` and `halfvec` --
  `l2_distance`, `inner_product`, `cosine_distance`, `l1_distance`,
  `vector_l2_squared_distance`, `vector_negative_inner_product`,
  `vector_spherical_distance`, and `halfvec`'s seven -- raises in one place
  only: when its arguments' dimensions differ.  Each is declared with a
  check, that the dimensions agree.  vexec calls the function on the rows the
  check passes; any other row goes to PostgreSQL's evaluator in row order,
  where pgvector raises its own error, where PostgreSQL would.  `<->`,
  `<=>`, `<#>` and `<+>` are these functions.
- **Supported pgvector versions.** 1.0.0, 0.8.7 and 0.8.6. Functions run
  row by row on other versions or when the pack is absent.
- **No kernel ABI.**  The pack's check is a C function of fmgr's version-1
  convention; it includes only PostgreSQL's headers and vexec's
  `vexec_kernels.h`, and needs nothing of pgvector's to build: it reads a
  value's dimensions from the layout pgvector's headers document.
- **Preloaded**, on every server -- a coordinator, each segment, one node --
  in any order with vexec: `shared_preload_libraries = 'vexec_pgvector,vexec'`.
  The SQL extension supplies `vexec_pgvector.declarations()`,
  `vexec_pgvector.dims_check()` and [`batch_topk`](#exact-batch-nearest-neighbors).
  The function `vexec.declared_calls()` lists what binds in a database.
  For example, `EXPLAIN VERBOSE` names the pack and the check for L2 distance.
  `Declared Calls: l2_distance(vector,vector) [vexec_pgvector: check]`.

## Enable pgvector

The [full and MobilityDB images](../../README.md#docker-image-tags) include
pgvector 1.0.0 and PostGIS. For other images, install pgvector separately.
Enable pgvector in each database where you use it. Add the kernel pack's
SQL extension for [exact batch nearest neighbors](#exact-batch-nearest-neighbors).

```sql
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS vexec_pgvector;
```

## Upgrading to pgvector 1.0.0

For a source installation, build and install v1.0.0 with the target server's `pg_config`.
pgvector 1.0.0 requires PostgreSQL 15 or later.
[pgvector installation instructions](https://github.com/pgvector/pgvector/blob/v1.0.0/README.md#installation)

HNSW now enables iterative index scans by default, and IVFFlat defaults
to probing `sqrt(lists)` lists.
[pgvector 1.0 upgrade notes](https://github.com/pgvector/pgvector/blob/v1.0.0/README.md#10)

After installing the extension files, run this in each existing database
that uses pgvector.

```sql
ALTER EXTENSION vector UPDATE TO '1.0.0';
SELECT extversion FROM pg_extension WHERE extname = 'vector';
```

## Building and testing

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config          # vexec installed there
make PG_CONFIG=... install
test/run.sh test       # the pack's suites on one node, with the pack and without it
test/run.sh corpus     # pgvector's own regression tests through vexec's differential runner
test/run.sh cluster    # a coordinator and its segments of the Cloudberry port
```

The legs run in the Cloudberry port image with its bundled pgvector version.
The port's current pin is 0.8.6. vexec is built from the tree this pack is
in, `../..` (`VEXEC_SRC`), and `VEXEC_PORT_STAGE` names the port's modules.
The suites cover the following behavior.

- `declarations` -- pgvector's own functions against the check, called
  directly, without vexec, over random vectors of 1 to 16,000 dimensions and
  edges: zero vectors, negative zeros, the largest and smallest floats,
  values stored out of line.  None raises where the check passes; each
  raises pgvector's error where it fails.
- `answers` -- queries over every distance, in quals, targets, sort keys and
  aggregates, give PostgreSQL's answers -- rows and errors -- in vexec's
  force mode in both batch formats; the same expected output with the pack
  and without it.
- `plans` -- the qual eager, the declared calls named, a nearest-neighbour
  search's VecSort fed the scan's batches.
- `versions` -- `ALTER EXTENSION vector UPDATE` to a version the pack does
  not name, in another session, unbinds the declarations in this one.

## Exact batch nearest neighbors

`batch_topk` scans the candidate relation once and retains up to `k` rows for
each query vector. It returns the array subscript, integer candidate ID and L2
distance. Ties use ascending ID. NULL candidates and NULL IDs are skipped.
Both `vector[]` and `halfvec[]` are supported. A view can supply a filtered
candidate set. The scan uses the caller's privileges and row visibility.

```sql
SELECT * FROM vexec_pgvector.batch_topk(
  'items', 'id', 'embedding', ARRAY['[0,1]', '[1,0]']::vector[], 10)
ORDER BY query_index, distance, id;
```

## Licence

Apache-2.0.  pgvector is under the PostgreSQL licence; nothing of its code
is copied here.
