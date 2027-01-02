/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include <math.h>

#include "common/int.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/float.h"
#include "utils/builtins.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

#include "kmeans.h"
#include "vexec_resource.h"

void
kmeans_options(Step *step, text *backend, text *device, text *precision)
{
	const char *name = text_to_cstring(precision);

	step->backend = parse_backend(backend);
	step->device = device_selector(device);
	step->coopmat = vxc_gpu.coopmat;
	step->fp64 = pg_strcasecmp(name, "fp64") == 0;
	if (!step->fp64 && pg_strcasecmp(name, "fp32") != 0)
		ereport(ERROR, (errmsg("compute_precision must be fp32 or fp64")));
}

static double
squared_distance(const double *a, const double *b, int dim, bool fp64)
{
	double		sum = 0;

	if (fp64)
	{
		for (int i = 0; i < dim; i++)
		{
			double		diff = a[i] - b[i];

			sum += diff * diff;
		}
	}
	else
	{
		float		value = 0;

		for (int i = 0; i < dim; i++)
		{
			float		diff = (float) a[i] - (float) b[i];

			value += diff * diff;
		}
		sum = value;
	}
	if (!isfinite(sum))
		ereport(ERROR, (errmsg("K-means squared distance overflow")));
	return sum;
}

/* Farthest-first initialization. Choosing the best of the worker winners
 * by the same ordering gives the global winner, independent of arrival order. */
void
consider_seed(Step *step, int32 partition, int64 id, int dim, const double *point, double distance)
{
	if (step->dim && step->dim != dim)
		ereport(ERROR, (errmsg("inconsistent vector dimensions")));
	step->dim = dim;
	if (!step->seed || distance > step->seed_distance ||
		(distance == step->seed_distance &&
		 (id < step->seed_id || (id == step->seed_id && partition < step->seed_partition))))
	{
		if (!step->seed)
			step->seed = palloc_array(double, dim);
		for (int j = 0; j < dim; j++)
		{
			step->seed[j] = step->fp64 ? point[j] : (float) point[j];
			if (!isfinite(step->seed[j]))
				ereport(ERROR, (errmsg("K-means coordinate exceeds FP32 range")));
		}
		step->seed_id = id;
		step->seed_partition = partition;
		step->seed_distance = distance;
	}
}

void
add_partial(Step *step, int cluster, int64 count, const double *point)
{
	double	   *sum = step->sums + (Size) cluster * step->dim;

	if (pg_add_s64_overflow(step->counts[cluster], count, &step->counts[cluster]))
		ereport(ERROR, (errmsg("K-means cluster size overflow")));
	for (int j = 0; j < step->dim; j++)
	{
		/* Round individual coordinates, but keep partial sums in float8. */
		sum[j] += step->fp64 || count != 1 ? point[j] : (float) point[j];
		if (!isfinite(sum[j]))
			ereport(ERROR, (errmsg("K-means coordinate sum overflow")));
	}
}

void
emit_assignment(Step *step, int32 partition, int64 id, int cluster, double distance)
{
	ReturnSetInfo *rs = step->rs;
	Datum		row[] = {Int32GetDatum(partition), Int64GetDatum(id), Int32GetDatum(cluster),
						 Float8GetDatum(distance)};
	bool		nulls[4] = {false};

	tuplestore_putvalues(rs->setResult, rs->setDesc, step->keyed ? row : row + 1, nulls);
}

static void finish_point(Step *step, int32 partition, int64 id, int dim, const double *point, int cluster, double best);

/* Same kernel for a local matrix and a worker's streaming scan. */
static void
visit_point(void *state, int32 partition, int64 id, int dim, const double *point)
{
	Step	   *step = state;
	double		best = get_float8_infinity();
	int			cluster = 0;

	if (step->dim && step->dim != dim)
		ereport(ERROR, (errmsg("inconsistent vector dimensions")));
	for (int c = 0; c < step->k; c++)
	{
		double		d = squared_distance(point, step->centers + (Size) c * dim, dim, step->fp64);

		if (d < best)
		{
			best = d;
			cluster = c;
		}
	}
	finish_point(step, partition, id, dim, point, cluster, best);
}

static void
finish_point(Step *step, int32 partition, int64 id, int dim, const double *point, int cluster, double best)
{
	if (step->phase == SEED)
		consider_seed(step, partition, id, dim, point, step->k ? best : 0);
	else if (step->phase == UPDATE)
		add_partial(step, cluster, 1, point);
	else if (!step->worker)
		emit_assignment(step, partition, id, cluster, sqrt(best));
	else
	{
		Datum		row[] = {Int32GetDatum(partition), Int32GetDatum(cluster),
							 Int64GetDatum(id), 0, 0, Float8GetDatum(sqrt(best))};
		bool		nulls[] = {false, false, false, true, true, false};
		ArrayType  *coords = NULL;

		if (step->phase == POINTS)
		{
			coords = pack_points(point, 1, dim, 1);
			row[4] = PointerGetDatum(coords);
			nulls[4] = false;
		}
		tuplestore_putvalues(step->rs->setResult, step->rs->setDesc, row, nulls);
		if (coords)
			pfree(coords);
	}
}

/* Cap host workspace and the duration of individual GPU submissions. */
static int
batch_size(int dim)
{
	return Max(1, Min(65536, (16 * 1024 * 1024) / sizeof(double) / dim));
}

static void
run_batch(Step *step, int rows, const int32 *partitions, const int64 *ids, const double *points)
{
	VxcNearest *nearest = NULL;
	bool		auto_mode = step->backend == VXC_AUTO;
	bool		use_gpu = false;
	char		detail[512] = "";

	/* Keep small batches on the CPU unless a device was explicitly named.
	 * One unit of work is one coordinate compared with one center. */
	if (step->backend == VXC_VULKAN ||
		(auto_mode && (*step->device || (double) rows * step->dim * step->k >= 4.0e6)))
	{
		nearest = palloc_array(VxcNearest, rows);
		use_gpu = vxc_kmeans_gpu(step->fp64, auto_mode, step->coopmat, step->reuse_input,
								 step->device, points, rows,
								 step->dim, step->centers, step->k, nearest, detail, sizeof(detail));
		CHECK_FOR_INTERRUPTS();
		if (!use_gpu && !auto_mode)
			ereport(ERROR, (errmsg("K-means Vulkan failed: %s", detail)));
	}
	if (vxc_gpu.trace && !step->traced)
	{
		if (use_gpu)
			ereport(NOTICE, (errmsg("K-means assignments: vulkan %s", detail)));
		else
			ereport(NOTICE, (errmsg("K-means assignments: cpu (%s)%s%s",
								   step->fp64 ? "fp64" : "fp32", *detail ? ", " : "", detail)));
		step->traced = true;
	}
	for (int i = 0; i < rows; i++)
	{
		const double *point = points + (Size) i * step->dim;
		int32		partition = partitions ? partitions[i] : 0;

		if ((i & 255) == 0)
			CHECK_FOR_INTERRUPTS();
		if (!use_gpu)
			visit_point(step, partition, ids[i], step->dim, point);
		else
		{
			if (nearest[i].cluster >= (uint32) step->k || !isfinite(nearest[i].squared) ||
				nearest[i].squared < 0)
				ereport(ERROR, (errmsg("invalid K-means GPU assignment or squared distance overflow")));
			finish_point(step, partition, ids[i], step->dim, point, nearest[i].cluster, nearest[i].squared);
		}
	}
	if (nearest)
		pfree(nearest);
}

typedef struct WorkerBatch
{
	Step	   *step;
	int			rows;
	int			capacity;
	int32	   *partitions;
	int64	   *ids;
	double	   *points;
} WorkerBatch;

static void
collect_point(void *state, int32 partition, int64 id, int dim, const double *point)
{
	WorkerBatch *batch = state;

	if (dim != batch->step->dim)
		ereport(ERROR, (errmsg("inconsistent vector dimensions")));
	batch->partitions[batch->rows] = partition;
	batch->ids[batch->rows] = id;
	memcpy(batch->points + (Size) batch->rows * dim, point, dim * sizeof(double));
	if (++batch->rows == batch->capacity)
	{
		run_batch(batch->step, batch->rows, batch->partitions, batch->ids, batch->points);
		batch->rows = 0;
	}
}

void
scan_step(const Source *source, Step *step)
{
	if (step->phase == SEED || step->backend == VXC_CPU)
		scan_vectors(source, false, visit_point, step);
	else
	{
		WorkerBatch batch = {.step = step, .capacity = batch_size(step->dim)};

		batch.partitions = palloc_array(int32, batch.capacity);
		batch.ids = palloc_array(int64, batch.capacity);
		batch.points = palloc_array(double, (Size) batch.capacity * step->dim);
		scan_vectors(source, false, collect_point, &batch);
		if (batch.rows)
			run_batch(step, batch.rows, batch.partitions, batch.ids, batch.points);
	}
}

static void
run_step(const Dataset *local, Step *step)
{
	if (local)
	{
		int			limit = batch_size(local->dim);

		step->reuse_input = local->rows <= limit;
		for (int i = 0; i < local->rows; i += limit)
			run_batch(step, Min(limit, local->rows - i), NULL, local->ids + i,
					  local->points64 + (Size) i * local->dim);
	}
	else
		dispatch_step(step);
}

/* Local rows keep their distance to the nearest seed. Adding another
 * center then costs one distance per row, independent of k. */
static void
seed_local(const Dataset *data, Step *step, double *nearest)
{
	for (int i = 0; i < data->rows; i++)
	{
		const double *point = data->points64 + (Size) i * data->dim;

		if ((i & 255) == 0)
			CHECK_FOR_INTERRUPTS();
		if (step->k)
		{
			const double *last = step->centers + (Size) (step->k - 1) * data->dim;
			double		d = squared_distance(point, last, data->dim, step->fp64);

			if (step->k == 1 || d < nearest[i])
				nearest[i] = d;
		}
		consider_seed(step, 0, data->ids[i], data->dim, point, step->k ? nearest[i] : 0);
	}
}

void
plan_distributed(Step *step, const Source *source)
{
	step->provider = *vexec_kmeans_slot();
	if (!step->provider)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("no distributed %s provider is loaded", step->point ? "HDBSCAN" : "K-means"),
						errhint("Load a provider such as vexec_dist on the gateway.")));
	step->plan = step->provider->plan(source->relid, source->id, source->embedding,
									  source->cast, &step->owners);
	if (step->owners < 1)
		elog(ERROR, "empty distributed clustering plan");
}

void
fit_kmeans(Step *fit, const Dataset *local, int k, int iterations, double tolerance)
{
	Step		step = *fit;
	double	   *nearest = local && k > 1 ? palloc_array(double, local->rows) : NULL;

	for (step.k = 0; step.k < k; step.k++)
	{
		step.seed = NULL;
		if (local)
			seed_local(local, &step, nearest);
		else
			dispatch_step(&step);
		if (!step.seed || (step.k && step.seed_distance == 0))
		{
			/* Routing can use fewer cells on small or repeated inputs. */
			if (!step.point)
				ereport(ERROR, (errmsg("k exceeds the number of distinct input vectors")));
			k = step.k;
			if (!k)
				return;
			break;
		}
		if (step.k == 0)
		{
			if ((Size) k > (MaxAllocSize - ARR_OVERHEAD_NONULLS(2)) / sizeof(double) / step.dim)
				ereport(ERROR, (errmsg("K-means centers exceed PostgreSQL allocation limit")));
			step.centers = vexec_buffer_alloc(CurrentMemoryContext,
											 sizeof(double) * k * step.dim, 0, 0, VEXEC_BUFFER_ML);
		}
		memcpy(step.centers + (Size) step.k * step.dim, step.seed, sizeof(double) * step.dim);
		pfree(step.seed);
	}
	if (nearest)
		pfree(nearest);

	step.phase = UPDATE;
	step.sums = vexec_buffer_alloc(CurrentMemoryContext, sizeof(double) * k * step.dim,
								  0, 0, VEXEC_BUFFER_ML);
	step.counts = vexec_buffer_alloc(CurrentMemoryContext, sizeof(int64) * k,
									0, 0, VEXEC_BUFFER_ML);
	for (int iter = 0; iter < iterations; iter++)
	{
		double		movement = 0;

		memset(step.sums, 0, sizeof(double) * k * step.dim);
		memset(step.counts, 0, sizeof(int64) * k);
		run_step(local, &step);
		for (int c = 0; c < k; c++)
		{
			double	   *center = step.centers + (Size) c * step.dim;
			double	   *mean = step.sums + (Size) c * step.dim;
			double		delta;

			if (!step.counts[c])
				continue;		/* retain the previous center */
			for (int j = 0; j < step.dim; j++)
			{
				mean[j] /= step.counts[c];
				if (!step.fp64)
					mean[j] = (float) mean[j];
			}
			delta = squared_distance(center, mean, step.dim, step.fp64);
			movement = Max(movement, delta);
			memcpy(center, mean, sizeof(double) * step.dim);
		}
		if (sqrt(movement) <= tolerance)
			break;
	}

	/* Assign against the last update, even at the iteration limit. */
	step.phase = step.point ? POINTS : ASSIGN;
	run_step(local, &step);
}

static void
run_kmeans(FunctionCallInfo fcinfo)
{
	int			k = PG_GETARG_INT32(3);
	int			iterations = PG_GETARG_INT32(4);
	double		tolerance = PG_GETARG_FLOAT8(5);
	bool		keyed = PG_NARGS() == 9;
	bool		distributed = keyed || PG_GETARG_BOOL(6);
	Source		source;
	Dataset		data;
	Dataset    *local = NULL;
	Step		step = {.phase = SEED, .keyed = keyed};

	/* Existing views retain version 1.1 double precision and CPU execution. */
	if (PG_NARGS() == 7)
	{
		step.backend = VXC_CPU;
		step.fp64 = true;
		step.device = "";
	}
	else
	{
		int			first = keyed ? 6 : 7;

		kmeans_options(&step, PG_GETARG_TEXT_PP(first), PG_GETARG_TEXT_PP(first + 1),
					   PG_GETARG_TEXT_PP(first + 2));
	}
	InitMaterializedSRF(fcinfo, 0);
	step.rs = (ReturnSetInfo *) fcinfo->resultinfo;
	if (k < 1 || iterations < 1 || !isfinite(tolerance) || tolerance < 0)
		ereport(ERROR, (errmsg("k and max_iterations must be positive and tolerance finite and nonnegative")));
	source = vector_source(PG_GETARG_OID(0), NameStr(*PG_GETARG_NAME(1)), NameStr(*PG_GETARG_NAME(2)));
	if (distributed)
		plan_distributed(&step, &source);
	else
	{
		data = load_vectors(&source, false);
		local = &data;
		if (k > data.rows)
			ereport(ERROR, (errmsg("k exceeds the number of distinct input vectors")));
	}
	fit_kmeans(&step, local, k, iterations, tolerance);
}

PG_FUNCTION_INFO_V1(vxc_kmeans);
Datum
vxc_kmeans(PG_FUNCTION_ARGS)
{
	/* Errors and statement cancellation must not keep input buffers alive
	 * beyond this call. Only shader pipelines persist in the session. */
	PG_TRY();
	{
		run_kmeans(fcinfo);
	}
	PG_FINALLY();
	{
		vxc_kmeans_finish();
	}
	PG_END_TRY();
	PG_RETURN_NULL();
}
