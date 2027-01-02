/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include <float.h>
#include <math.h>

#include "access/xact.h"
#include "catalog/pg_type_d.h"
#include "miscadmin.h"
#include "storage/buffile.h"
#include "utils/builtins.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

#include "kmeans.h"
#include "vexec_resource.h"

typedef struct Vertex
{
	int64		id;
	int			partition;
	int			cell;
	int			input;
} Vertex;

typedef struct Placement
{
	int			cell;
	int			rows;
	NameData	worker;
	int64		evaluations;
} Placement;

typedef struct Cell
{
	int			n;
	int		   *vertices;
	float	   *low;
	float	   *high;
	int			nlabels;
} Cell;

typedef struct Pair
{
	int			a;
	int			b;
	float		lower;
} Pair;

typedef struct DensityProfile
{
	int			rows, dim, cells, owners;
	bool		local;
	int64		tasks, skipped, evaluations;
	int64		spooled_bytes, point_chunks, max_chunk_bytes;
} DensityProfile;

static DensityProfile last_profile;
static Placement *last_placements;
static Oid	last_user;

typedef struct Density
{
	DensityProfile stats;
	VxcOptions	opts;
	Step		routing;
	BufFile    *spool;
	float	   *point;
	int			capacity;
	int			chunk_rows;
	Vertex	   *vertices;
	Cell	   *cells;
	int			k;
	int			rank;
	float	   *nearest;
	float	   *scratch;
	float	   *core;
	int		   *parents;
	int			edge_count;
	float		bottleneck;
	VxcEdge    *edges;
	VexecHdbscanQueue queue;
	Placement  *placements;
	int64_t    *labels;
	float	   *probabilities;
} Density;

static VxcOptions
density_options(FunctionCallInfo fcinfo, int start, int metric)
{
	Datum		args[11];

	args[0] = PG_GETARG_DATUM(start);
	args[1] = PG_GETARG_DATUM(start + 1);
	args[2] = CStringGetTextDatum("cpu");
	args[3] = CStringGetTextDatum("");
	for (int i = 4; i < 11; ++i)
		args[i] = PG_GETARG_DATUM(metric + i - 4);
	return vxc_options(args);
}

static void *
workspace(Size count, Size width)
{
	return vexec_buffer_alloc(CurrentMemoryContext, mul_size(count, width), 0,
							  MCXT_ALLOC_ZERO, VEXEC_BUFFER_ML);
}

/* Both int4 and float4 are dense 4-byte elements on the wire. */
static ArrayType *
matrix(Oid type, Size n, int dim)
{
	int			dims = dim ? 2 : 1;
	Size		len = add_size(ARR_OVERHEAD_NONULLS(dims), mul_size(n, sizeof(int32)));
	ArrayType  *a;

	if (!n)
		return construct_empty_array(type);
	if (!AllocSizeIsValid(len))
		elog(ERROR, "HDBSCAN block exceeds PostgreSQL array limit");
	a = workspace(1, len);
	SET_VARSIZE(a, len);
	ARR_ELEMTYPE(a) = type;
	ARR_NDIM(a) = dims;
	ARR_DIMS(a)[0] = dim ? n / dim : n;
	ARR_LBOUND(a)[0] = 1;
	if (dim)
	{
		ARR_DIMS(a)[1] = dim;
		ARR_LBOUND(a)[1] = 1;
	}
	return a;
}

static void
check_array(ArrayType *a, Oid type, Size n)
{
	if (ARR_ELEMTYPE(a) != type || ARR_NDIM(a) != (n ? 1 : 0) ||
		(n && ARR_DIMS(a)[0] != n) || ARR_HASNULL(a))
		elog(ERROR, "invalid HDBSCAN block array");
}

static void
check_engine(const char *error)
{
	CHECK_FOR_INTERRUPTS();
	if (*error)
		elog(ERROR, "distributed HDBSCAN failed: %s", error);
}

/* A pinned participant executes one task at a time. Only that worker
 * materializes the complete cell (pair) needed by its KD-tree. Staging
 * does not require temp DDL or a writable participant transaction. */
typedef struct WorkerInput
{
	MemoryContext context;
	MemoryContextCallback cleanup;
	SubTransactionId subid;
	Oid			user;
	int			rows, dim, used;
	float	   *values;
} WorkerInput;

static WorkerInput *pending_input;

static void
forget_input(void *arg)
{
	if (pending_input == arg)
		pending_input = NULL;
}

static WorkerInput *
append_chunk(ArrayType *chunk, int rows, int start)
{
	WorkerInput *input = pending_input;
	int			dim = ARR_DIMS(chunk)[1];
	int			count = ARR_DIMS(chunk)[0];

	if (start == 0)
	{
		MemoryContext context;
		Size		bytes = mul_size(mul_size(rows, dim), sizeof(float));

		if (!AllocSizeIsValid(bytes))
			elog(ERROR, "HDBSCAN worker matrix exceeds PostgreSQL allocation limit");
		if (input)
			MemoryContextDelete(input->context);
		context = AllocSetContextCreate(CurTransactionContext, "HDBSCAN worker input",
									   ALLOCSET_SMALL_SIZES);
		input = MemoryContextAllocZero(context, sizeof(*input));
		input->context = context;
		input->user = GetUserId();
		input->subid = GetCurrentSubTransactionId();
		input->rows = rows;
		input->dim = dim;
		input->values = vexec_buffer_alloc(context, bytes, 0, 0, VEXEC_BUFFER_ML);
		input->cleanup.func = forget_input;
		input->cleanup.arg = input;
		MemoryContextRegisterResetCallback(context, &input->cleanup);
		pending_input = input;
	}
	if (!input || input->subid != GetCurrentSubTransactionId() || input->user != GetUserId() ||
		input->rows != rows || input->dim != dim || input->used != start || count > rows - start)
		elog(ERROR, "missing or out-of-order HDBSCAN point chunk");
	memcpy(input->values + (Size) start * dim, ARR_DATA_PTR(chunk), (Size) count * dim * sizeof(float));
	input->used += count;
	return input;
}

/* Prefix chunks only. The last chunk travels with the normal task request. */
PG_FUNCTION_INFO_V1(vxc_hdbscan_append);
Datum
vxc_hdbscan_append(PG_FUNCTION_ARGS)
{
	ArrayType  *chunk = PG_GETARG_ARRAYTYPE_P(0);
	int			rows = PG_GETARG_INT32(1);
	int			start = PG_GETARG_INT32(2);

	if (ARR_NDIM(chunk) != 2 || ARR_HASNULL(chunk) || start < 0 || start >= rows ||
		ARR_DIMS(chunk)[0] >= rows - start)
		elog(ERROR, "invalid HDBSCAN point chunk");
	PG_RETURN_INT32(append_chunk(chunk, rows, start)->used);
}

PG_FUNCTION_INFO_V1(vxc_hdbscan_block);
Datum
vxc_hdbscan_block(PG_FUNCTION_ARGS)
{
	ArrayType  *vertices = PG_GETARG_ARRAYTYPE_P(0);
	ArrayType  *points = PG_GETARG_ARRAYTYPE_P(1);
	ArrayType  *core = PG_GETARG_ARRAYTYPE_P(2);
	int			split = PG_GETARG_INT32(3);
	char	   *phase = text_to_cstring(PG_GETARG_TEXT_PP(4));
	VxcOptions	opts = density_options(fcinfo, 5, 7);
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;
	VxcTask		task;
	int			n, dim;
	WorkerInput *input = NULL;
	const float *values;
	ArrayType  *edges, *weights;
	int64_t		evaluations = 0;
	char		error[512];
	Datum		row[3];
	bool		nulls[3] = {false};

	InitMaterializedSRF(fcinfo, 0);
	if (!strcmp(phase, "neighbors"))
		task = VXC_NEIGHBORS;
	else if (!strcmp(phase, "farthest"))
		task = VXC_FARTHEST;
	else if (!strcmp(phase, "tree"))
		task = VXC_TREE;
	else if (!strcmp(phase, "local"))
		task = VXC_LOCAL;
	else
		elog(ERROR, "unknown HDBSCAN phase");
	if (ARR_NDIM(points) != 2 || ARR_HASNULL(points))
		elog(ERROR, "expected a dense HDBSCAN matrix without NULLs");
	if (ARR_NDIM(vertices) != 1 || ARR_DIMS(vertices)[0] < ARR_DIMS(points)[0])
		elog(ERROR, "invalid HDBSCAN block array");
	n = ARR_DIMS(vertices)[0];
	dim = ARR_DIMS(points)[1];
	if (split < 0 || split >= n || (task == VXC_LOCAL ? split != 0 : n < 2))
		elog(ERROR, "invalid HDBSCAN block split or row count");
	check_array(vertices, INT4OID, n);
	check_array(core, FLOAT4OID, task == VXC_TREE ? n : 0);
	if (n > ARR_DIMS(points)[0])
		input = append_chunk(points, n, n - ARR_DIMS(points)[0]);
	values = input ? input->values : (const float *) ARR_DATA_PTR(points);
	for (int i = 0; i < n; ++i)
	{
		const float *point = values + (Size) i * dim;
		double		bound = sqrt(FLT_MAX / (8.0 * dim));

		if (task == VXC_TREE)
		{
			float		d = ((float *) ARR_DATA_PTR(core))[i];

			if (!isfinite(d) || d < 0)
				elog(ERROR, "invalid HDBSCAN core distance");
		}
		for (int j = 0; j < dim; ++j)
			if (!isfinite(point[j]) || fabs(point[j]) > bound)
				elog(ERROR, "invalid HDBSCAN coordinate");
		CHECK_FOR_INTERRUPTS();
	}
	edges = matrix(INT4OID, task == VXC_TREE ? 2 * (n - 1) : task == VXC_LOCAL ? n : 0, 0);
	weights = matrix(FLOAT4OID, task == VXC_TREE ? n - 1 :
					 task == VXC_LOCAL ? n : (Size) n * Min(opts.samples, n - 1), 0);
	vxc_search_block(task, (int *) ARR_DATA_PTR(vertices), values,
					 (float *) ARR_DATA_PTR(core), n, dim, split, &opts, (int *) ARR_DATA_PTR(edges),
					 (float *) ARR_DATA_PTR(weights), &evaluations, error, sizeof(error));
	if (input)
		MemoryContextDelete(input->context);
	check_engine(error);
	row[0] = PointerGetDatum(edges);
	row[1] = PointerGetDatum(weights);
	row[2] = Int64GetDatum(evaluations);
	tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
	PG_RETURN_NULL();
}

/* Append once, even when a cell will participate in many pairs. The
 * sorted key map retains the physical row number in the fixed-width file.
 * PostgreSQL owns the temporary file and cleans it up on abort. */
static void
collect_vertex(void *state, int32 partition, int64 id, int cell, int dim, const double *point)
{
	Density    *fit = state;
	Cell	   *c = &fit->cells[cell];
	int			i = fit->stats.rows;
	Size		width = sizeof(float) * (Size) dim;

	if (!fit->spool)
	{
		Size		bytes = (Size) Min(work_mem, 1024) * 1024;

		fit->stats.dim = dim;
		fit->chunk_rows = Max(1, bytes / width);
		fit->spool = BufFileCreateTemp(false);
		fit->point = workspace(dim, sizeof(float));
	}
	if (dim != fit->stats.dim)
		elog(ERROR, "inconsistent vector dimensions");
	if (i == fit->capacity)
	{
		Size		limit = MaxAllocSize / sizeof(Vertex);

		if (i >= limit)
			ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
							errmsg("HDBSCAN key map exceeds PostgreSQL allocation limit")));
		fit->capacity = Min(limit, i ? 2 * (Size) i : 256);
		fit->vertices = repalloc_array(fit->vertices, Vertex, fit->capacity);
	}
	hdbscan_point(fit->point, point, dim);
	if (!fit->stats.local)
	{
		if (!c->n)
		{
			c->low = workspace(dim, sizeof(float));
			c->high = workspace(dim, sizeof(float));
		}
		for (int j = 0; j < dim; ++j)
		{
			if (!c->n || c->low[j] > fit->point[j])
				c->low[j] = fit->point[j];
			if (!c->n || c->high[j] < fit->point[j])
				c->high[j] = fit->point[j];
		}
	}
	BufFileWrite(fit->spool, fit->point, width);
	fit->stats.spooled_bytes += width;
	fit->vertices[i] = (Vertex) {id, partition, cell, i};
	fit->stats.rows++;
	c->n++;
}

static ArrayType *
read_points(void *state, const int *ids, int rows)
{
	Density    *fit = state;
	int			dim = fit->stats.dim;
	Size		width = sizeof(float) * (Size) dim;
	ArrayType  *chunk;
	char	   *dst;

	if (rows < 1 || rows > fit->chunk_rows)
		elog(ERROR, "invalid HDBSCAN point chunk size");
	chunk = matrix(FLOAT4OID, (Size) rows * dim, dim);
	dst = ARR_DATA_PTR(chunk);
	for (int i = 0; i < rows; ++i)
	{
		pgoff_t		offset;

		if (ids[i] < 0 || ids[i] >= fit->stats.rows)
			elog(ERROR, "invalid HDBSCAN vertex");
		offset = (pgoff_t) fit->vertices[ids[i]].input * width;
		if (BufFileSeek(fit->spool, 0, offset, SEEK_SET) != 0)
			elog(ERROR, "could not seek in HDBSCAN point file");
		BufFileReadExact(fit->spool, dst + (Size) i * width, width);
		if ((i & 255) == 0)
			CHECK_FOR_INTERRUPTS();
	}
	fit->stats.point_chunks++;
	fit->stats.max_chunk_bytes = Max(fit->stats.max_chunk_bytes, (int64) (rows * width));
	return chunk;
}

static int
vertex_order(const void *l, const void *r)
{
	const Vertex *a = l, *b = r;

	if (a->id != b->id)
		return a->id < b->id ? -1 : 1;
	return (a->partition > b->partition) - (a->partition < b->partition);
}

static void
group_cells(Density *fit)
{
	int			n = fit->stats.rows;

	qsort(fit->vertices, n, sizeof(Vertex), vertex_order);
	for (int c = 0; c < fit->k; ++c)
	{
		Cell	   *cell = &fit->cells[c];

		if (!cell->n)
			continue;
		fit->stats.cells++;
		cell->vertices = palloc_array(int, cell->n);
		cell->n = 0;
	}
	for (int i = 0; i < n; ++i)
	{
		Cell	   *cell = &fit->cells[fit->vertices[i].cell];

		if ((i & 1023) == 0)
			CHECK_FOR_INTERRUPTS();
		if (i && vertex_order(&fit->vertices[i - 1], &fit->vertices[i]) == 0)
			elog(ERROR, "duplicate (partition_id, id) in distributed HDBSCAN input");
		cell->vertices[cell->n++] = i;
	}
}

/* The largest one-axis gap gives a conservative bound even with float32
 * reductions. Never round a pruning bound above a candidate distance. */
static float
pair_bound(Density *fit, int a, int b)
{
	Cell	   *x = &fit->cells[a], *y = &fit->cells[b];
	float		gap = 0;

	for (int i = 0; i < fit->stats.dim; ++i)
		gap = Max(gap, Max(x->low[i] - y->high[i], y->low[i] - x->high[i]));
	if (!strcmp(fit->opts.metric, "l1"))
		return gap;
	if (!strcmp(fit->opts.metric, "sqeuclidean"))
		return gap * gap;
	return sqrtf(gap * gap);
}

static int
pair_order(const void *l, const void *r)
{
	const Pair *a = l, *b = r;

	if (a->lower != b->lower)
		return a->lower < b->lower ? -1 : 1;
	if (a->a != b->a)
		return a->a - b->a;
	return a->b - b->b;
}

static int
edge_order(const void *l, const void *r)
{
	const VxcEdge *a = l, *b = r;

	if (a->weight != b->weight)
		return a->weight < b->weight ? -1 : 1;
	if (a->u != b->u)
		return a->u - b->u;
	return a->v - b->v;
}

static int
find_root(int *parent, int i)
{
	while (i != parent[i])
	{
		parent[i] = parent[parent[i]];
		i = parent[i];
	}
	return i;
}

/* Kruskal reduction is composable under a common total edge order. Keep
 * at most two forests, independent of the number of cell pairs. */
static void
reduce_tree(Density *fit)
{
	int			n = fit->stats.rows;
	int			used = 0;

	for (int i = 0; i < n; ++i)
		fit->parents[i] = i;
	qsort(fit->edges, fit->edge_count, sizeof(VxcEdge), edge_order);
	for (int i = 0; i < fit->edge_count; ++i)
	{
		VxcEdge		e = fit->edges[i];
		int			a = find_root(fit->parents, e.u);
		int			b = find_root(fit->parents, e.v);

		if (a != b)
		{
			fit->parents[a] = b;
			fit->edges[used++] = e;
		}
		if ((i & 4095) == 0)
			CHECK_FOR_INTERRUPTS();
	}
	fit->edge_count = used;
	if (used == n - 1)
		fit->bottleneck = fit->edges[used - 1].weight;
}

static void
prepare_block(Density *fit, VexecHdbscanBlock *job, Pair pair, VxcTask task)
{
	Cell	   *a = &fit->cells[pair.a];
	Cell	   *b = pair.a == pair.b ? NULL : &fit->cells[pair.b];
	int			n = a->n + (b ? b->n : 0);
	int		   *ids;
	VxcOptions *opts = &fit->opts;

	job->phase = task == VXC_LOCAL ? "local" : task == VXC_TREE ? "tree" :
		task == VXC_FARTHEST ? "farthest" : "neighbors";
	job->split = b ? a->n : 0;
	job->vertices = matrix(INT4OID, n, 0);
	job->chunk_rows = Max(1, vexec_spill_limit((Size) fit->chunk_rows * fit->stats.dim * sizeof(float)) /
						  ((Size) fit->stats.dim * sizeof(float)));
	job->read_points = read_points;
	job->state = fit;
	job->core = matrix(FLOAT4OID, task == VXC_TREE ? n : 0, 0);
	ids = (int *) ARR_DATA_PTR(job->vertices);
	memcpy(ids, a->vertices, sizeof(int) * a->n);
	if (b)
		memcpy(ids + a->n, b->vertices, sizeof(int) * b->n);
	if (task == VXC_TREE)
		for (int i = 0; i < n; ++i)
			((float *) ARR_DATA_PTR(job->core))[i] = fit->core[ids[i]];
	job->options[0] = psprintf("%d", opts->min_size);
	job->options[1] = psprintf("%d", task == VXC_LOCAL ? opts->samples : fit->rank);
	job->options[2] = opts->metric;
	job->options[3] = psprintf("%.17g", opts->alpha);
	job->options[4] = psprintf("%.17g", opts->epsilon);
	job->options[5] = opts->method;
	job->options[6] = opts->allow_single ? "true" : "false";
	job->options[7] = psprintf("%d", opts->max_size);
	job->options[8] = psprintf("%.17g", opts->max_fraction);
}

static void
merge_block(Density *fit, VexecHdbscanBlock *job, VxcTask task)
{
	int			n = ARR_DIMS(job->vertices)[0];
	int		   *ids = (int *) ARR_DATA_PTR(job->vertices);
	int		   *edges = (int *) ARR_DATA_PTR(job->edges);
	float	   *weights = (float *) ARR_DATA_PTR(job->weights);
	int			width = task == VXC_TREE || task == VXC_LOCAL ? 1 : Min(fit->rank, n - 1);

	check_array(job->edges, INT4OID, task == VXC_TREE ? 2 * (n - 1) : task == VXC_LOCAL ? n : 0);
	check_array(job->weights, FLOAT4OID, task == VXC_TREE ? n - 1 : (Size) n * width);
	if (task == VXC_TREE && fit->edge_count + n - 1 > 2 * fit->stats.rows)
		reduce_tree(fit);
	fit->stats.tasks++;
	fit->stats.evaluations += job->evaluations;
	for (int i = 0; i < (task == VXC_TREE ? n - 1 : n); ++i)
	{
		int			u = ids[i];

		if ((i & 1023) == 0)
			CHECK_FOR_INTERRUPTS();
		if (task == VXC_TREE)
		{
			int			x = edges[2 * i], y = edges[2 * i + 1];

			if (x < 0 || x >= fit->stats.rows || y < 0 || y >= fit->stats.rows ||
				x == y || !isfinite(weights[i]) || weights[i] < Max(fit->core[x], fit->core[y]))
				elog(ERROR, "invalid HDBSCAN tree edge");
			fit->edges[fit->edge_count++] = (VxcEdge) {Min(x, y), Max(x, y), weights[i]};
		}
		else if (task == VXC_LOCAL)
		{
			Cell	   *cell = &fit->cells[fit->vertices[u].cell];

			if (edges[i] < -1 || edges[i] >= n || !isfinite(weights[i]) ||
				weights[i] < 0 || weights[i] > 1)
				elog(ERROR, "invalid local HDBSCAN assignment");
			fit->labels[u] = edges[i];
			fit->probabilities[u] = weights[i];
			cell->nlabels = Max(cell->nlabels, edges[i] + 1);
		}
		else
		{
			int			k = fit->rank;
			float	   *old = fit->nearest + (Size) u * k;
			float	   *add = weights + (Size) i * width;
			int			x = 0, y = 0;

			/* The block lists are disjoint. Equal distances from
			 * different vertices count separately, including zero. */
			for (int j = 0; j < k; ++j)
				fit->scratch[j] = y < width && add[y] < old[x] ? add[y++] : old[x++];
			memcpy(old, fit->scratch, k * sizeof(float));
			fit->core[u] = task == VXC_FARTHEST ? -old[k - 1] : old[k - 1];
		}
	}
}

static bool
skip_pair(Density *fit, Pair pair, VxcTask task)
{
	if (pair.a == pair.b || task == VXC_FARTHEST)
		return false;
	if (task == VXC_TREE)
	{
		/* A strictly heavier edge cannot improve a connected tree.
		 * Equality must still be checked for the global tie-break. */
		return (float) (pair.lower / fit->opts.alpha) > fit->bottleneck;
	}
	for (int side = 0; side < 2; ++side)
	{
		Cell	   *c = &fit->cells[side ? pair.a : pair.b];

		for (int j = 0; j < c->n; ++j)
			if (fit->core[c->vertices[j]] > pair.lower)
				return false;
	}
	return true;
}

static void
run_blocks(Density *fit, Pair *pairs, int total, VxcTask task)
{
	MemoryContext caller = CurrentMemoryContext;
	MemoryContext batch = AllocSetContextCreate(caller, "HDBSCAN batch", ALLOCSET_DEFAULT_SIZES);

	for (int i = 0; i < total;)
	{
		VexecHdbscanBlock *jobs;
		int			count = 0;

		MemoryContextSwitchTo(batch);
		jobs = palloc0_array(VexecHdbscanBlock, Min(fit->routing.owners, total - i));
		while (i < total && count < fit->routing.owners)
		{
			Pair		pair = pairs[i++];

			CHECK_FOR_INTERRUPTS();
			if (skip_pair(fit, pair, task))
				fit->stats.skipped++;
			else
				prepare_block(fit, &jobs[count++], pair, task);
		}
		if (count)
		{
			fit->routing.provider->blocks(fit->routing.plan, count, jobs);
			for (int j = 0; j < count; ++j)
				merge_block(fit, &jobs[j], task);
			/* Once a spanning tree exists, its bottleneck remains a safe
			 * bound until the next reduction. Amortize sorting over batches. */
			if (task == VXC_TREE && (i == total ||
				(fit->edge_count >= fit->stats.rows - 1 && isinf(fit->bottleneck)) ||
				fit->edge_count >= fit->stats.rows + fit->stats.rows / 2))
				reduce_tree(fit);
		}
		MemoryContextSwitchTo(caller);
		MemoryContextReset(batch);
	}
	MemoryContextDelete(batch);
}

static int
largest_cell_first(const void *left, const void *right)
{
	const Placement *a = left, *b = right;

	if (a->rows != b->rows)
		return b->rows - a->rows;
	return a->cell - b->cell;
}

static void
prepare_cell(void *state, int index, VexecHdbscanBlock *job)
{
	Density    *fit = state;
	int			c = fit->placements[index].cell;

	prepare_block(fit, job, (Pair) {c, c, 0}, VXC_LOCAL);
}

static void
finish_cell(void *state, int index, VexecHdbscanBlock *job, const char *worker)
{
	Density    *fit = state;
	Placement  *p = &fit->placements[index];

	if (NameStr(p->worker)[0] || !worker || !*worker)
		elog(ERROR, "invalid HDBSCAN cell completion");
	merge_block(fit, job, VXC_LOCAL);
	namestrcpy(&p->worker, worker);
	p->evaluations = job->evaluations;
}

/* Worker completion order depends on data and network speed. Apply the
 * local label offsets only after every worker has finished, in cell order. */
static void
run_cells(Density *fit)
{
	VexecHdbscanQueue *queue = &fit->queue;
	int			offset = 0;

	fit->placements = palloc0_array(Placement, fit->stats.cells);
	for (int c = 0; c < fit->k; ++c)
		if (fit->cells[c].n)
		{
			Placement  *p = &fit->placements[queue->count++];

			p->cell = c;
			p->rows = fit->cells[c].n;
		}
	qsort(fit->placements, queue->count, sizeof(Placement), largest_cell_first);
	queue->prepare = prepare_cell;
	queue->finish = finish_cell;
	queue->state = fit;
	fit->routing.provider->local(fit->routing.plan, queue);
	if (fit->stats.tasks != queue->count)
		elog(ERROR, "incomplete HDBSCAN cell execution");
	for (int c = 0; c < fit->k; ++c)
	{
		Cell	   *cell = &fit->cells[c];

		for (int j = 0; j < cell->n; ++j)
		{
			int			id = cell->vertices[j];

			if (fit->labels[id] >= 0)
				fit->labels[id] += offset;
		}
		offset += cell->nlabels;
		CHECK_FOR_INTERRUPTS();
	}
}

static void
cluster_cells(Density *fit)
{
	int			n = fit->stats.rows;
	int			cells = fit->stats.cells;
	Pair	   *pairs;
	int			total = 0;
	char		error[512];

	fit->labels = workspace(n, sizeof(int64_t));
	fit->probabilities = workspace(n, sizeof(float));
	if (fit->stats.local)
	{
		run_cells(fit);
		return;
	}
	if (n == 1)
	{
		fit->labels[0] = -1;
		return;
	}
	pairs = workspace((Size) cells * (cells + 1) / 2, sizeof(Pair));
	for (int i = 0; i < fit->k; ++i)
		if (fit->cells[i].n > 1)
			pairs[total++] = (Pair) {i, i, 0};
	for (int i = 0; i < fit->k; ++i)
	{
		CHECK_FOR_INTERRUPTS();
		if (fit->cells[i].n)
			for (int j = i + 1; j < fit->k; ++j)
				if (fit->cells[j].n)
					pairs[total++] = (Pair) {i, j, pair_bound(fit, i, j)};
	}
	qsort(pairs, total, sizeof(Pair), pair_order);
	fit->core = workspace(n, sizeof(float));
	{
		/* The m-th neighbor among n-1 other points is also the
		 * (n-m)-th farthest. Keep the shorter list. Farthest workers
		 * return negated distances so the merge order stays the same. */
		int			m = Min(n - 1, fit->opts.samples);
		int			k = Min(m, n - m);
		MemoryContext caller = CurrentMemoryContext;
		MemoryContext lists = AllocSetContextCreate(caller, "HDBSCAN neighbors", ALLOCSET_DEFAULT_SIZES);

		MemoryContextSwitchTo(lists);
		fit->rank = k;
		fit->nearest = workspace((Size) n * k, sizeof(float));
		fit->scratch = workspace(k, sizeof(float));
		for (Size i = 0; i < (Size) n * k; ++i)
			fit->nearest[i] = INFINITY;
		for (int i = 0; i < n; ++i)
			fit->core[i] = INFINITY;
		run_blocks(fit, pairs, total, m > n - m ? VXC_FARTHEST : VXC_NEIGHBORS);
		MemoryContextSwitchTo(caller);
		MemoryContextDelete(lists);
	}
	for (int i = 0; i < n; ++i)
		if (!isfinite(fit->core[i]) || fit->core[i] < 0)
			elog(ERROR, "missing global HDBSCAN core distance");
	fit->parents = workspace(n, sizeof(int));
	fit->edges = workspace(2 * (Size) n, sizeof(VxcEdge));
	fit->bottleneck = INFINITY;
	run_blocks(fit, pairs, total, VXC_TREE);
	if (fit->edge_count > n - 1)
		reduce_tree(fit);
	if (fit->edge_count != n - 1)
		elog(ERROR, "disconnected global HDBSCAN tree");
	vxc_label_tree(fit->edges, n, &fit->opts, fit->labels, fit->probabilities, error, sizeof(error));
	check_engine(error);
}

static void
worker_options(Density *fit, int limit, ArrayType *names)
{
	VexecHdbscanQueue *queue = &fit->queue;
	Datum	   *items;
	bool	   *nulls;

	if (limit < 0)
		elog(ERROR, "max_workers must be nonnegative");
	if (!fit->stats.local && (limit || ARR_NDIM(names)))
		elog(ERROR, "max_workers and workers require local HDBSCAN mode");
	if (ARR_NDIM(names) > 1 || ARR_HASNULL(names))
		elog(ERROR, "workers must be a one-dimensional array without NULLs");
	queue->max_workers = limit;
	deconstruct_array_builtin(names, TEXTOID, &items, &nulls, &queue->nnames);
	queue->names = palloc_array(const char *, queue->nnames);
	for (int i = 0; i < queue->nnames; ++i)
	{
		const char *name = TextDatumGetCString(items[i]);

		if (!*name || strlen(name) >= NAMEDATALEN)
			elog(ERROR, "invalid HDBSCAN worker name");
		for (int j = 0; j < i; ++j)
			if (!strcmp(name, queue->names[j]))
				elog(ERROR, "duplicate HDBSCAN worker %s", name);
		queue->names[i] = name;
	}
}

PG_FUNCTION_INFO_V1(vxc_hdbscan_distributed);
Datum
vxc_hdbscan_distributed(PG_FUNCTION_ARGS)
{
	Density		fit = {0};
	Source		source;
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;
	char	   *mode = text_to_cstring(PG_GETARG_TEXT_PP(6));
	int			iterations = PG_GETARG_INT32(14);
	double		tolerance = PG_GETARG_FLOAT8(15);

	InitMaterializedSRF(fcinfo, 0);
	fit.opts = density_options(fcinfo, 3, 7);
	fit.k = PG_GETARG_INT32(5);
	if (fit.k < 1 || iterations < 1 || !isfinite(tolerance) || tolerance < 0)
		elog(ERROR, "k and max_iterations must be positive and tolerance finite and nonnegative");
	if (strcmp(mode, "local") && strcmp(mode, "global"))
		elog(ERROR, "distributed HDBSCAN mode must be global or local");
	if (strcmp(fit.opts.metric, "euclidean") && strcmp(fit.opts.metric, "sqeuclidean") &&
		strcmp(fit.opts.metric, "l1"))
		elog(ERROR, "distributed HDBSCAN supports euclidean, sqeuclidean and l1");
	fit.stats.local = !strcmp(mode, "local");
	worker_options(&fit, PG_GETARG_INT32(19), PG_GETARG_ARRAYTYPE_P(20));
	source = vector_source(PG_GETARG_OID(0), NameStr(*PG_GETARG_NAME(1)), NameStr(*PG_GETARG_NAME(2)));
	kmeans_options(&fit.routing, PG_GETARG_TEXT_PP(16), PG_GETARG_TEXT_PP(17), PG_GETARG_TEXT_PP(18));
	fit.routing.point = collect_vertex;
	plan_distributed(&fit.routing, &source);
	if (fit.stats.local ? !fit.routing.provider->local : !fit.routing.provider->blocks)
		elog(ERROR, "the loaded provider does not support distributed HDBSCAN");
	fit.routing.state = &fit;
	fit.stats.owners = fit.routing.owners;
	fit.cells = workspace(fit.k, sizeof(Cell));
	fit.vertices = palloc(0);
	fit_kmeans(&fit.routing, NULL, fit.k, iterations, tolerance);
	if (fit.stats.rows)
	{
		group_cells(&fit);
		cluster_cells(&fit);
		BufFileClose(fit.spool);
	}
	for (int i = 0; i < fit.stats.rows; ++i)
	{
		Vertex	   *v = &fit.vertices[i];
		Datum		row[] = {Int32GetDatum(v->partition), Int64GetDatum(v->id),
							 Int32GetDatum(fit.labels[i]), Float4GetDatum(fit.probabilities[i]),
							 Int32GetDatum(v->cell)};
		bool		nulls[5] = {false};

		tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
		CHECK_FOR_INTERRUPTS();
	}
	/* Retain only the last successful fit. Never point into the executor. */
	{
		Placement  *saved = NULL;

		if (fit.queue.count)
		{
			Size		bytes = mul_size(fit.queue.count, sizeof(Placement));

			saved = MemoryContextAlloc(TopMemoryContext, bytes);
			memcpy(saved, fit.placements, bytes);
		}
		if (last_placements)
			pfree(last_placements);
		last_placements = saved;
		last_user = GetUserId();
		last_profile = fit.stats;
	}
	PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(vxc_density_profile);
Datum
vxc_density_profile(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;
	DensityProfile *p = &last_profile;

	InitMaterializedSRF(fcinfo, 0);
	if (p->owners && last_user == GetUserId())
	{
		Datum		row[] = {Int32GetDatum(p->rows), Int32GetDatum(p->dim),
							 CStringGetTextDatum(p->local ? "local" : "global"),
							 Int32GetDatum(p->cells), Int32GetDatum(p->owners),
							 Int64GetDatum(p->tasks), Int64GetDatum(p->skipped), Int64GetDatum(p->evaluations),
							 Int64GetDatum(p->spooled_bytes), Int64GetDatum(p->point_chunks),
							 Int64GetDatum(p->max_chunk_bytes)};
		bool		nulls[11] = {false};

		tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
	}
	PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(vxc_density_workers);
Datum
vxc_density_workers(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;

	InitMaterializedSRF(fcinfo, 0);
	if (last_placements && last_user == GetUserId())
		for (int i = 0; i < last_profile.cells; ++i)
		{
			Placement  *p = &last_placements[i];
			Datum		row[] = {Int32GetDatum(p->cell), NameGetDatum(&p->worker),
								 Int32GetDatum(p->rows), Int64GetDatum(p->evaluations)};
			bool		nulls[4] = {false};

			tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
		}
	PG_RETURN_NULL();
}
