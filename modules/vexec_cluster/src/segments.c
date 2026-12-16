/* SPDX-License-Identifier: Apache-2.0 */
#include "postgres.h"

#include <math.h>

#include "catalog/pg_type_d.h"
#include "commands/extension.h"
#include "executor/spi.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/guc.h"
#include "utils/tuplestore.h"

#include "kmeans.h"

void
check_distribution(Oid relid)
{
	const char *role = GetConfigOptionByName("gp.role", NULL, true);
	Oid			type = OIDOID;
	Datum		value = ObjectIdGetDatum(relid);

	if (!role || strcmp(role, "dispatch") != 0 ||
		!OidIsValid(get_extension_oid("gp_core", true)))
		ereport(ERROR, (errmsg("distributed K-means requires a Cloudberry coordinator")));
	SPI_connect();
	if (SPI_execute_with_args("SELECT 1 FROM pg_catalog.gp_distribution_policy "
							  "WHERE localoid = $1 AND policytype = 'p'",
							  1, &type, &value, NULL, true, 1) != SPI_OK_SELECT ||
		SPI_processed != 1)
		ereport(ERROR, (errmsg("distributed K-means requires a non-replicated distributed table")));
	SPI_finish();
}

/* Dense float8 arrays are already laid out as row-major doubles. */
static ArrayType *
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

/* Run by gp_core on each segment. Resolve the qualified relation name here,
 * since a coordinator's relation OID need not match a segment's. */
PG_FUNCTION_INFO_V1(vxc_kmeans_step);
Datum
vxc_kmeans_step(PG_FUNCTION_ARGS)
{
	const char *phase = text_to_cstring(PG_GETARG_TEXT_PP(3));
	ArrayType  *centers = PG_GETARG_ARRAYTYPE_P(4);
	Step		step = {0};
	Oid			relid;
	Source		source;

	if (PG_NARGS() == 5)
	{
		step.backend = VXC_CPU;
		step.fp64 = true;
	}
	else
	{
		kmeans_options(&step, PG_GETARG_TEXT_PP(5), PG_GETARG_TEXT_PP(6), PG_GETARG_TEXT_PP(7));
		step.coopmat = PG_GETARG_BOOL(8);
	}
	InitMaterializedSRF(fcinfo, 0);
	step.rs = (ReturnSetInfo *) fcinfo->resultinfo;
	step.segment = pg_strtoint32(GetConfigOptionByName("gp.contentid", NULL, false));
	if (step.segment < 0)
		ereport(ERROR, (errmsg("K-means worker must run on a Cloudberry segment")));
	if (strcmp(phase, "seed") == 0)
		step.phase = SEED;
	else if (strcmp(phase, "update") == 0)
		step.phase = UPDATE;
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

	if (step.phase == UPDATE)
	{
		step.sums = palloc0_array(double, (Size) step.k * step.dim);
		step.counts = palloc0_array(int64, step.k);
	}
	relid = DatumGetObjectId(DirectFunctionCall1(regclassin,
												CStringGetDatum(text_to_cstring(PG_GETARG_TEXT_PP(0)))));
	source = vector_source(relid, NameStr(*PG_GETARG_NAME(1)), NameStr(*PG_GETARG_NAME(2)));
	scan_step(&source, &step);
	if (step.phase == SEED && step.seed)
	{
		ArrayType  *point = pack_points(step.seed, 1, step.dim, 1);
		Datum		row[] = {Int32GetDatum(step.segment), 0, Int64GetDatum(step.seed_id),
							 0, PointerGetDatum(point), Float8GetDatum(step.seed_distance)};
		bool		nulls[] = {false, true, false, true, false, false};

		tuplestore_putvalues(step.rs->setResult, step.rs->setDesc, row, nulls);
	}
	if (step.phase == UPDATE)
	{
		for (int c = 0; c < step.k; c++)
		{
			ArrayType  *sum = pack_points(step.sums + (Size) c * step.dim, 1, step.dim, 1);
			Datum		row[] = {Int32GetDatum(step.segment), Int32GetDatum(c), 0,
								 Int64GetDatum(step.counts[c]), PointerGetDatum(sum), 0};
			bool		nulls[] = {false, false, true, false, false, true};

			tuplestore_putvalues(step.rs->setResult, step.rs->setDesc, row, nulls);
			pfree(sum);
		}
	}
	PG_RETURN_NULL();
}

static Datum
field(HeapTuple tuple, int column)
{
	bool		isnull;
	Datum		value = SPI_getbinval(tuple, SPI_tuptable->tupdesc, column, &isnull);

	if (isnull)
		ereport(ERROR, (errmsg("missing K-means segment result")));
	return value;
}

void
dispatch_step(const Source *source, Step *step)
{
	const char *phase = step->phase == SEED ? "seed" : step->phase == UPDATE ? "update" : "assign";
	Oid			types[] = {TEXTOID, TEXTOID, TEXTOID, TEXTOID, FLOAT8ARRAYOID, TEXTOID, TEXTOID, TEXTOID, BOOLOID};
	MemoryContext caller = CurrentMemoryContext;
	Datum		args[9];
	Portal		portal;

	SPI_connect();
	args[0] = CStringGetTextDatum(source->qualified);
	args[1] = CStringGetTextDatum(source->id);
	args[2] = CStringGetTextDatum(source->embedding);
	args[3] = CStringGetTextDatum(phase);
	args[4] = PointerGetDatum(pack_points(step->centers, step->k, step->dim, 2));
	args[5] = CStringGetTextDatum(step->backend == VXC_CPU ? "cpu" :
								 step->backend == VXC_AUTO ? "auto" : "vulkan");
	args[6] = CStringGetTextDatum(step->device);
	args[7] = CStringGetTextDatum(step->fp64 ? "fp64" : "fp32");
	args[8] = BoolGetDatum(step->coopmat);
	portal = SPI_cursor_open_with_args(NULL, step->legacy ?
		"SELECT * FROM vexec_cluster._kmeans_step($1, $2::pg_catalog.name, "
		"$3::pg_catalog.name, $4, $5)" :
		"SELECT * FROM vexec_cluster._kmeans_step($1, $2::pg_catalog.name, "
		"$3::pg_catalog.name, $4, $5, $6, $7, $8, $9)", step->legacy ? 5 : 9, types, args, NULL, true, 0);
	for (;;)
	{
		SPI_cursor_fetch(portal, true, 256);
		if (!SPI_processed)
			break;
		for (uint64 i = 0; i < SPI_processed; i++)
		{
			HeapTuple	tuple = SPI_tuptable->vals[i];
			int			c = 0;

			if (step->phase != SEED)
			{
				c = DatumGetInt32(field(tuple, 2));
				if (c < 0 || c >= step->k)
					ereport(ERROR, (errmsg("invalid K-means cluster from segment")));
			}
			if (step->phase == ASSIGN)
				emit_assignment(step, DatumGetInt64(field(tuple, 3)), c,
								DatumGetFloat8(field(tuple, 6)));
			else
			{
				Datum		vec = field(tuple, 5);
				ArrayType  *array = DatumGetArrayTypeP(vec);
				double	   *point = (double *) ARR_DATA_PTR(array);

				if (ARR_NDIM(array) != 1 || array_contains_nulls(array) ||
					(step->dim && ARR_DIMS(array)[0] != step->dim))
					ereport(ERROR, (errmsg("inconsistent vector dimensions")));
				if (step->phase == SEED)
				{
					MemoryContext old = MemoryContextSwitchTo(caller);

					consider_seed(step, DatumGetInt64(field(tuple, 3)), ARR_DIMS(array)[0],
								  point, DatumGetFloat8(field(tuple, 6)));
					MemoryContextSwitchTo(old);
				}
				else
					add_partial(step, c, DatumGetInt64(field(tuple, 4)), point);
				if (array != (ArrayType *) DatumGetPointer(vec))
					pfree(array);
			}
		}
		SPI_freetuptable(SPI_tuptable);
		CHECK_FOR_INTERRUPTS();
	}
	SPI_cursor_close(portal);
	SPI_finish();
}
