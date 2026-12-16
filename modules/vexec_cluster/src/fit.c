/* SPDX-License-Identifier: Apache-2.0 */
#include "postgres.h"

#include <float.h>
#include <math.h>

#include "miscadmin.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

#include "cluster.h"
#include "hdbscan.h"

/* The C++ fit unwinds first. CHECK_FOR_INTERRUPTS then handles the signal. */
int
vxc_cancel_pending(void)
{
	return QueryCancelPending || ProcDiePending;
}

static void
append_point(void *state, int64 id, int dim, const double *point)
{
	Dataset    *data = state;
	bool		single = data->points32 != NULL;

	if (data->rows == data->capacity)
	{
		Size		width = (Size) dim * (single ? sizeof(float) : sizeof(double));
		Size		limit = MaxAllocSize / Max(width, sizeof(int64));
		Size		capacity = Min(limit, data->capacity ? 2 * (Size) data->capacity : 256);

		if (capacity <= data->rows)
			ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
							errmsg("local clustering matrix exceeds PostgreSQL allocation limit")));
		data->ids = repalloc(data->ids, capacity * sizeof(int64));
		if (single)
			data->points32 = repalloc(data->points32, capacity * width);
		else
			data->points64 = repalloc(data->points64, capacity * width);
		data->capacity = capacity;
		data->dim = dim;
	}
	data->ids[data->rows] = id;
	if (single)
	{
		/* Upstream computes squared L2 distances in float32. Keep finite
		 * inputs from overflowing its distance comparisons. */
		double		bound = sqrt(FLT_MAX / (8.0 * dim));

		for (int j = 0; j < dim; j++)
		{
			if (fabs(point[j]) > bound)
				ereport(ERROR, (errmsg("coordinate too large for HDBSCAN float32 distances")));
			data->points32[(Size) data->rows * dim + j] = (float) point[j];
		}
	}
	else
		memcpy(data->points64 + (Size) data->rows * dim, point, sizeof(double) * dim);
	data->rows++;
}

Dataset
load_vectors(const Source *source, bool single_precision)
{
	Dataset		data = {0};

	data.ids = palloc(0);
	if (single_precision)
		data.points32 = palloc(0);
	else
		data.points64 = palloc(0);
	/* HDBSCAN resolves tied edges by input position. */
	scan_vectors(source, single_precision, append_point, &data);
	return data;
}

PG_FUNCTION_INFO_V1(vxc_hdbscan);
Datum
vxc_hdbscan(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;
	int			min_size = PG_GETARG_INT32(3);
	int			samples = PG_GETARG_INT32(4);
	Source		source;
	Dataset		data;
	int64_t    *labels;
	float	   *probabilities;
	char		error[512];

	InitMaterializedSRF(fcinfo, 0);
	if (min_size < 2 || (samples != -1 && samples < 1))
		ereport(ERROR, (errmsg("min_cluster_size must be at least 2 and min_samples positive or -1")));
	source = vector_source(PG_GETARG_OID(0), NameStr(*PG_GETARG_NAME(1)), NameStr(*PG_GETARG_NAME(2)));
	data = load_vectors(&source, true);
	if (data.rows == 0)
		PG_RETURN_NULL();
	labels = palloc_array(int64_t, data.rows);
	probabilities = palloc_array(float, data.rows);
	vxc_run_hdbscan(data.points32, data.rows, data.dim, min_size,
					samples == -1 ? min_size : samples,
					labels, probabilities, error, sizeof(error));
	CHECK_FOR_INTERRUPTS();
	if (error[0])
		ereport(ERROR, (errmsg("HDBSCAN failed: %s", error)));
	for (int i = 0; i < data.rows; i++)
	{
		Datum		row[] = {Int64GetDatum(data.ids[i]), Int32GetDatum(labels[i]),
							 Float4GetDatum(probabilities[i])};
		bool		nulls[3] = {false};

		tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
	}
	PG_RETURN_NULL();
}
