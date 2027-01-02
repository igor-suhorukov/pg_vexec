/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include <math.h>

#include "catalog/pg_type_d.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

#include "kmeans.h"
#include "vexec_resource.h"

/* Dense float8 arrays are already laid out as row-major doubles. */
ArrayType *
pack_points(const double *points, int rows, int dim, int ndims)
{
	Size		bytes = sizeof(double) * rows * dim;
	Size		size = ARR_OVERHEAD_NONULLS(ndims) + bytes;
	ArrayType  *array;

	if (!rows)
		return construct_empty_array(FLOAT8OID);
	array = palloc0(size);
	SET_VARSIZE(array, size);
	ARR_ELEMTYPE(array) = FLOAT8OID;
	ARR_NDIM(array) = ndims;
	ARR_DIMS(array)[0] = dim;
	ARR_LBOUND(array)[0] = 1;
	if (ndims == 2)
	{
		ARR_DIMS(array)[0] = rows;
		ARR_DIMS(array)[1] = dim;
		ARR_LBOUND(array)[1] = 1;
	}
	memcpy(ARR_DATA_PTR(array), points, bytes);
	return array;
}

/* A worker accepts a local table or view and an optional modulo partition. */
PG_FUNCTION_INFO_V1(vxc_kmeans_worker);
Datum
vxc_kmeans_worker(PG_FUNCTION_ARGS)
{
	bool		cursor = PG_NARGS() == 7;
	int			pos = cursor ? 1 : 3;
	const char *phase = text_to_cstring(PG_GETARG_TEXT_PP(pos));
	ArrayType  *centers = PG_GETARG_ARRAYTYPE_P(pos + 1);
	Step		step = {.worker = true};
	Source		source = {0};

	kmeans_options(&step, PG_GETARG_TEXT_PP(pos + 2), PG_GETARG_TEXT_PP(pos + 3),
				   PG_GETARG_TEXT_PP(pos + 4));
	step.coopmat = PG_GETARG_BOOL(pos + 5);
	InitMaterializedSRF(fcinfo, 0);
	step.rs = (ReturnSetInfo *) fcinfo->resultinfo;
	if (strcmp(phase, "seed") == 0)
		step.phase = SEED;
	else if (strcmp(phase, "update") == 0)
		step.phase = UPDATE;
	else if (cursor && strcmp(phase, "points") == 0)
		step.phase = POINTS;
	else if (strcmp(phase, "assign") == 0)
		step.phase = ASSIGN;
	else
		ereport(ERROR, (errmsg("unknown K-means phase")));

	if (ARR_NDIM(centers) == 2 && !array_contains_nulls(centers))
	{
		step.k = ARR_DIMS(centers)[0];
		step.dim = ARR_DIMS(centers)[1];
		step.centers = (double *) ARR_DATA_PTR(centers);
		for (Size i = 0; i < (Size) step.k * step.dim; i++)
			if (!isfinite(step.centers[i]))
				ereport(ERROR, (errmsg("K-means centers must be finite")));
	}
	else if (step.phase != SEED || ARR_NDIM(centers) != 0)
		ereport(ERROR, (errmsg("expected a matrix of K-means centers without NULLs")));

	if (cursor)
		source.cursor = text_to_cstring(PG_GETARG_TEXT_PP(0));
	else
	{
		const char *key = NameStr(*PG_GETARG_NAME(9));
		int			bucket = PG_GETARG_INT32(10);
		int			buckets = PG_GETARG_INT32(11);

		if (buckets < 1 || bucket < 0 || bucket >= buckets || (!*key && buckets != 1))
			ereport(ERROR, (errmsg("invalid K-means bucket or missing partition column")));
		source = vector_source(PG_GETARG_OID(0), NameStr(*PG_GETARG_NAME(1)), NameStr(*PG_GETARG_NAME(2)));
		if (*key)
		{
			const char *column = quote_identifier(key);

			if (get_atttype(source.relid, get_attnum(source.relid, key)) != INT4OID)
				ereport(ERROR, (errmsg("expected an integer partition column")));
			source.sql = psprintf("SELECT %s::pg_catalog.int8, %s%s, %s FROM %s "
								  "WHERE ((%s::pg_catalog.int8 %% %d) + %d) %% %d = %d",
								  quote_identifier(source.id), quote_identifier(source.embedding),
								  source.cast, column, source.qualified, column,
								  buckets, buckets, buckets, bucket);
		}
	}
	if (step.phase == UPDATE)
	{
		step.sums = vexec_buffer_alloc(CurrentMemoryContext, (Size) step.k * step.dim * sizeof(double),
									   0, MCXT_ALLOC_ZERO, VEXEC_BUFFER_ML);
		step.counts = vexec_buffer_alloc(CurrentMemoryContext, (Size) step.k * sizeof(int64),
										 0, MCXT_ALLOC_ZERO, VEXEC_BUFFER_ML);
	}
	scan_step(&source, &step);
	if (step.phase == SEED && step.seed)
	{
		ArrayType  *point = pack_points(step.seed, 1, step.dim, 1);
		Datum		row[] = {Int32GetDatum(step.seed_partition), 0, Int64GetDatum(step.seed_id),
							 0, PointerGetDatum(point), Float8GetDatum(step.seed_distance)};
		bool		nulls[] = {false, true, false, true, false, false};

		tuplestore_putvalues(step.rs->setResult, step.rs->setDesc, row, nulls);
	}
	if (step.phase == UPDATE)
	{
		for (int c = 0; c < step.k; c++)
		{
			ArrayType  *sum = pack_points(step.sums + (Size) c * step.dim, 1, step.dim, 1);
			Datum		row[] = {0, Int32GetDatum(c), 0,
								 Int64GetDatum(step.counts[c]), PointerGetDatum(sum), 0};
			bool		nulls[] = {true, false, true, false, false, true};

			tuplestore_putvalues(step.rs->setResult, step.rs->setDesc, row, nulls);
			pfree(sum);
		}
	}
	PG_RETURN_NULL();
}

typedef struct Reduction
{
	Step	   *step;
	MemoryContext fit;
} Reduction;

/* The transport checks the six wire types before passing a row to us. */
static void
receive_result(void *state, const Datum *row, const bool *nulls)
{
	Reduction  *reduction = state;
	Step	   *step = reduction->step;
	int			cluster = 0;
	double		distance = 0;

	if (step->phase != SEED)
	{
		cluster = DatumGetInt32(row[1]);
		if (nulls[1] || cluster < 0 || cluster >= step->k)
			elog(ERROR, "invalid cluster from K-means worker");
	}
	if (step->phase != UPDATE)
	{
		distance = DatumGetFloat8(row[5]);
		if (nulls[0] || nulls[2] || nulls[5] || !isfinite(distance) || distance < 0)
			elog(ERROR, "invalid point from K-means worker");
	}
	if (step->phase == POINTS)
	{
		ArrayType  *array;
		MemoryContext old;

		if (nulls[4])
			elog(ERROR, "missing HDBSCAN input vector");
		array = DatumGetArrayTypeP(row[4]);
		if (ARR_NDIM(array) != 1 || ARR_ELEMTYPE(array) != FLOAT8OID ||
			array_contains_nulls(array) || ARR_DIMS(array)[0] != step->dim)
			elog(ERROR, "invalid HDBSCAN input vector");
		old = MemoryContextSwitchTo(reduction->fit);
		step->point(step->state, DatumGetInt32(row[0]), DatumGetInt64(row[2]),
					cluster, step->dim, (double *) ARR_DATA_PTR(array));
		MemoryContextSwitchTo(old);
	}
	else if (step->phase == ASSIGN)
		emit_assignment(step, DatumGetInt32(row[0]), DatumGetInt64(row[2]), cluster, distance);
	else
	{
		ArrayType  *coords;
		double	   *point;

		if (nulls[4])
			elog(ERROR, "missing K-means worker coordinates");
		coords = DatumGetArrayTypeP(row[4]);
		if (ARR_NDIM(coords) != 1 || ARR_ELEMTYPE(coords) != FLOAT8OID ||
			array_contains_nulls(coords) || (step->dim && ARR_DIMS(coords)[0] != step->dim))
			elog(ERROR, "inconsistent vector dimensions");
		point = (double *) ARR_DATA_PTR(coords);
		if (step->phase == SEED)
		{
			MemoryContext old = MemoryContextSwitchTo(reduction->fit);

			consider_seed(step, DatumGetInt32(row[0]), DatumGetInt64(row[2]),
						  ARR_DIMS(coords)[0], point, distance);
			MemoryContextSwitchTo(old);
		}
		else
		{
			if (nulls[3] || DatumGetInt64(row[3]) < 0)
				elog(ERROR, "invalid count from K-means worker");
			add_partial(step, cluster, DatumGetInt64(row[3]), point);
		}
	}
}

void
dispatch_step(Step *step)
{
	Reduction	reduction = {step, CurrentMemoryContext};
	MemoryContext scratch = AllocSetContextCreate(CurrentMemoryContext, "K-means pass",
												 ALLOCSET_DEFAULT_SIZES);
	VexecKmeansPass pass;

	MemoryContextSwitchTo(scratch);
	pass.phase = step->phase == SEED ? "seed" : step->phase == UPDATE ? "update" :
		step->phase == POINTS ? "points" : "assign";
	pass.centers = pack_points(step->centers, step->k, step->dim, 2);
	pass.backend = step->backend == VXC_CPU ? "cpu" : step->backend == VXC_AUTO ? "auto" : "vulkan";
	pass.device = step->device;
	pass.precision = step->fp64 ? "fp64" : "fp32";
	pass.coopmat = step->coopmat;
	pass.receive = receive_result;
	pass.state = &reduction;
	CHECK_FOR_INTERRUPTS();
	step->provider->dispatch(step->plan, &pass);
	MemoryContextSwitchTo(reduction.fit);
	MemoryContextDelete(scratch);
}
