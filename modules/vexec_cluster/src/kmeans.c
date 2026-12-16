/* SPDX-License-Identifier: Apache-2.0 */
#include "postgres.h"

#include <math.h>

#include "common/int.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/float.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

#include "kmeans.h"

static double
squared_distance(const double *a, const double *b, int dim)
{
	double		sum = 0;

	for (int i = 0; i < dim; i++)
	{
		double		diff = a[i] - b[i];

		sum += diff * diff;
	}
	if (!isfinite(sum))
		ereport(ERROR, (errmsg("K-means squared distance overflow")));
	return sum;
}

/* Farthest-first initialization. Choosing the best of the segment winners
 * by the same ordering gives the global winner, independent of arrival order. */
void
consider_seed(Step *step, int64 id, int dim, const double *point, double distance)
{
	if (step->dim && step->dim != dim)
		ereport(ERROR, (errmsg("inconsistent vector dimensions")));
	step->dim = dim;
	if (!step->seed || distance > step->seed_distance ||
		(distance == step->seed_distance && id < step->seed_id))
	{
		if (!step->seed)
			step->seed = palloc_array(double, dim);
		memcpy(step->seed, point, sizeof(double) * dim);
		step->seed_id = id;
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
		sum[j] += point[j];
		if (!isfinite(sum[j]))
			ereport(ERROR, (errmsg("K-means coordinate sum overflow")));
	}
}

void
emit_assignment(Step *step, int64 id, int cluster, double distance)
{
	ReturnSetInfo *rs = step->rs;
	Datum		row[] = {Int64GetDatum(id), Int32GetDatum(cluster), Float8GetDatum(distance)};
	bool		nulls[3] = {false};

	tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
}

/* Same kernel for a local matrix and a segment's streaming scan. */
void
visit_point(void *state, int64 id, int dim, const double *point)
{
	Step	   *step = state;
	double		best = get_float8_infinity();
	int			cluster = 0;

	if (step->dim && step->dim != dim)
		ereport(ERROR, (errmsg("inconsistent vector dimensions")));
	for (int c = 0; c < step->k; c++)
	{
		double		d = squared_distance(point, step->centers + (Size) c * dim, dim);

		if (d < best)
		{
			best = d;
			cluster = c;
		}
	}
	if (step->phase == SEED)
		consider_seed(step, id, dim, point, step->k ? best : 0);
	else if (step->phase == UPDATE)
		add_partial(step, cluster, 1, point);
	else if (step->segment < 0)
		emit_assignment(step, id, cluster, sqrt(best));
	else
	{
		Datum		row[] = {Int32GetDatum(step->segment), Int32GetDatum(cluster),
							 Int64GetDatum(id), 0, 0, Float8GetDatum(sqrt(best))};
		bool		nulls[] = {false, false, false, true, true, false};

		tuplestore_putvalues(step->rs->setResult, step->rs->setDesc, row, nulls);
	}
}

static void
run_step(const Source *source, const Dataset *local, Step *step)
{
	if (local)
	{
		for (int i = 0; i < local->rows; i++)
		{
			if ((i & 255) == 0)
				CHECK_FOR_INTERRUPTS();
			visit_point(step, local->ids[i], local->dim,
						local->points64 + (Size) i * local->dim);
		}
	}
	else
		dispatch_step(source, step);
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
			double		d = squared_distance(point, last, data->dim);

			if (step->k == 1 || d < nearest[i])
				nearest[i] = d;
		}
		consider_seed(step, data->ids[i], data->dim, point, step->k ? nearest[i] : 0);
	}
}

PG_FUNCTION_INFO_V1(vxc_kmeans);
Datum
vxc_kmeans(PG_FUNCTION_ARGS)
{
	int			k = PG_GETARG_INT32(3);
	int			iterations = PG_GETARG_INT32(4);
	double		tolerance = PG_GETARG_FLOAT8(5);
	bool		distributed = PG_GETARG_BOOL(6);
	Source		source;
	Dataset		data;
	Dataset    *local = NULL;
	double	   *nearest = NULL;
	Step		step = {.phase = SEED, .segment = -1};

	InitMaterializedSRF(fcinfo, 0);
	step.rs = (ReturnSetInfo *) fcinfo->resultinfo;
	if (k < 1 || iterations < 1 || !isfinite(tolerance) || tolerance < 0)
		ereport(ERROR, (errmsg("k and max_iterations must be positive and tolerance finite and nonnegative")));
	source = vector_source(PG_GETARG_OID(0), NameStr(*PG_GETARG_NAME(1)), NameStr(*PG_GETARG_NAME(2)));
	if (distributed)
		check_distribution(source.relid);
	else
	{
		data = load_vectors(&source, false);
		local = &data;
		if (k > data.rows)
			ereport(ERROR, (errmsg("k exceeds the number of distinct input vectors")));
		if (k > 1)
			nearest = palloc_array(double, data.rows);
	}

	for (step.k = 0; step.k < k; step.k++)
	{
		step.seed = NULL;
		if (local)
			seed_local(local, &step, nearest);
		else
			dispatch_step(&source, &step);
		if (!step.seed || (step.k && step.seed_distance == 0))
			ereport(ERROR, (errmsg("k exceeds the number of distinct input vectors")));
		if (step.k == 0)
		{
			if ((Size) k > (MaxAllocSize - ARR_OVERHEAD_NONULLS(2)) / sizeof(double) / step.dim)
				ereport(ERROR, (errmsg("K-means centers exceed PostgreSQL allocation limit")));
			step.centers = palloc_array(double, (Size) k * step.dim);
		}
		memcpy(step.centers + (Size) step.k * step.dim, step.seed, sizeof(double) * step.dim);
		pfree(step.seed);
	}
	if (nearest)
		pfree(nearest);

	step.phase = UPDATE;
	step.sums = palloc_array(double, (Size) k * step.dim);
	step.counts = palloc_array(int64, k);
	for (int iter = 0; iter < iterations; iter++)
	{
		double		movement = 0;

		memset(step.sums, 0, sizeof(double) * k * step.dim);
		memset(step.counts, 0, sizeof(int64) * k);
		run_step(&source, local, &step);
		for (int c = 0; c < k; c++)
		{
			double	   *center = step.centers + (Size) c * step.dim;
			double	   *mean = step.sums + (Size) c * step.dim;
			double		delta;

			if (!step.counts[c])
				continue;		/* retain the previous center */
			for (int j = 0; j < step.dim; j++)
				mean[j] /= step.counts[c];
			delta = squared_distance(center, mean, step.dim);
			movement = Max(movement, delta);
			memcpy(center, mean, sizeof(double) * step.dim);
		}
		if (sqrt(movement) <= tolerance)
			break;
	}

	/* Assign against the last update, even at the iteration limit. */
	step.phase = ASSIGN;
	run_step(&source, local, &step);
	PG_RETURN_NULL();
}
