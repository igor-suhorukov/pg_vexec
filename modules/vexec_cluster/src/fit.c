/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include <float.h>
#include <math.h>

#include "catalog/pg_type_d.h"
#include "miscadmin.h"
#include "storage/ipc.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

#include "cluster.h"
#include "hdbscan.h"
#include "vexec_resource.h"

/* The C++ fit unwinds first. CHECK_FOR_INTERRUPTS then handles the signal. */
int
vxc_cancel_pending(void)
{
	return QueryCancelPending || ProcDiePending;
}

/* The local fit and the distributed spool use identical FP32 rounding
 * and leave headroom for squared L2 accumulation in the engine. */
void
hdbscan_point(float *dst, const double *point, int dim)
{
	double		bound = sqrt(FLT_MAX / (8.0 * dim));

	for (int j = 0; j < dim; j++)
	{
		if (!isfinite(point[j]) || fabs(point[j]) > bound)
			ereport(ERROR, (errmsg("coordinate too large for HDBSCAN float32 distances")));
		dst[j] = (float) point[j];
	}
}

void
append_point(void *state, int32 partition, int64 id, int dim, const double *point)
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
		if (data->matrix)
		{
			/* Budget the copy peak. Only release the old matrix once
			 * both new buffers have been allocated successfully. */
			MemoryContext next = AllocSetContextCreate(MemoryContextGetParent(data->matrix),
													   "vexec_cluster matrix", ALLOCSET_SMALL_SIZES);
			int64	   *ids = vexec_buffer_alloc(next, capacity * sizeof(int64),
												0, 0, VEXEC_BUFFER_ML);
			void	   *points = vexec_buffer_alloc(next, capacity * width,
												   0, 0, VEXEC_BUFFER_ML);

			memcpy(ids, data->ids, data->rows * sizeof(int64));
			memcpy(points, single ? (void *) data->points32 : (void *) data->points64,
				   data->rows * width);
			MemoryContextDelete(data->matrix);
			data->matrix = next;
			data->ids = ids;
			if (single)
				data->points32 = points;
			else
				data->points64 = points;
		}
		else
		{
			data->ids = repalloc(data->ids, capacity * sizeof(int64));
			if (single)
				data->points32 = repalloc(data->points32, capacity * width);
			else
				data->points64 = repalloc(data->points64, capacity * width);
		}
		data->capacity = capacity;
		data->dim = dim;
	}
	data->ids[data->rows] = id;
	if (single)
		hdbscan_point(data->points32 + (Size) data->rows * dim, point, dim);
	else
		memcpy(data->points64 + (Size) data->rows * dim, point, sizeof(double) * dim);
	data->rows++;
}

Dataset
load_vectors(const Source *source, bool single_precision)
{
	Dataset		data = {0};
	MemoryContext context = CurrentMemoryContext;

	if (vexec_local_resources())
		data.matrix = context = AllocSetContextCreate(context, "vexec_cluster matrix",
													 ALLOCSET_SMALL_SIZES);
	data.ids = MemoryContextAlloc(context, 0);
	if (single_precision)
		data.points32 = MemoryContextAlloc(context, 0);
	else
		data.points64 = MemoryContextAlloc(context, 0);
	/* HDBSCAN resolves tied edges by input position. */
	scan_vectors(source, single_precision, append_point, &data);
	return data;
}

VxcGpuSettings vxc_gpu;
static char *vulkan_device;

static void
release_gpu_on_exit(int code, Datum arg)
{
	vxc_release_vulkan(true);
}

/* Register in the calling backend even if the module was preloaded. */
static void
register_gpu_cleanup(void)
{
	static bool registered = false;

	if (!registered)
	{
		before_shmem_exit(release_gpu_on_exit, (Datum) 0);
		registered = true;
	}
}

void
_PG_init(void)
{
	DefineCustomStringVariable("vexec_cluster.vulkan_device",
							   "Vulkan device index or case-sensitive name substring.",
							   NULL, &vulkan_device, "", PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomBoolVariable("vexec_cluster.vulkan_trace",
							 "Report HDBSCAN execution stages and Vulkan progress.",
							 NULL, &vxc_gpu.trace, false, PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomBoolVariable("vexec_cluster.vulkan_expanded",
							 "Use experimental expanded-form distances.",
							 NULL, &vxc_gpu.expanded, false, PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomBoolVariable("vexec_cluster.vulkan_coopmat",
							 "Try experimental FP16 cooperative matrix kernels.",
							 NULL, &vxc_gpu.coopmat, false, PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomBoolVariable("vexec_cluster.vulkan_force_medoids",
							 "Skip the Vulkan medoid kernel's cost threshold.",
							 NULL, &vxc_gpu.force_medoids, false, PGC_USERSET, 0, NULL, NULL, NULL);
	MarkGUCPrefixReserved("vexec_cluster");
}

const char *
device_selector(text *value)
{
	register_gpu_cleanup();
	return VARSIZE_ANY_EXHDR(value) ? text_to_cstring(value) : vulkan_device;
}

typedef enum HdbscanResult
{
	ASSIGNMENTS,
	WITH_MEDOIDS,
	MEDOIDS_ONLY,
	VALIDITY
} HdbscanResult;

VxcBackend
parse_backend(text *value)
{
	const char *backend = text_to_cstring(value);

	if (pg_strcasecmp(backend, "auto") == 0)
		return VXC_AUTO;
	if (pg_strcasecmp(backend, "cpu") == 0)
		return VXC_CPU;
	if (pg_strcasecmp(backend, "vulkan") == 0 || pg_strcasecmp(backend, "gpu") == 0)
		return VXC_VULKAN;
	ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					errmsg("backend must be auto, cpu, vulkan or gpu")));
}

/* The hdbscan_config attributes follow the table function options in order. */
VxcOptions
vxc_options(Datum *args)
{
	VxcOptions	opts = {0};

	opts.min_size = args ? DatumGetInt32(args[0]) : 5;
	opts.samples = args ? DatumGetInt32(args[1]) : -1;
	if (opts.min_size < 2 || (opts.samples != -1 && opts.samples < 1))
		ereport(ERROR, (errmsg("min_cluster_size must be at least 2 and min_samples positive or -1")));
	if (opts.samples == -1)
		opts.samples = opts.min_size;
	opts.backend = args ? parse_backend(DatumGetTextPP(args[2])) : VXC_AUTO;
	opts.device = device_selector(args ? DatumGetTextPP(args[3]) : cstring_to_text(""));
	opts.metric = args ? TextDatumGetCString(args[4]) : "euclidean";
	opts.alpha = args ? DatumGetFloat8(args[5]) : 1;
	opts.epsilon = args ? DatumGetFloat8(args[6]) : 0;
	opts.method = args ? TextDatumGetCString(args[7]) : "eom";
	opts.allow_single = args && DatumGetBool(args[8]);
	opts.max_size = args ? DatumGetInt32(args[9]) : 0;
	opts.max_fraction = args ? DatumGetFloat8(args[10]) : 0;
	if (!isfinite(opts.alpha) || opts.alpha <= 0 || !isfinite((float) opts.alpha) ||
		(float) opts.alpha == 0)
		ereport(ERROR, (errmsg("alpha must be positive and finite in float32")));
	if (!isfinite(opts.epsilon) || opts.epsilon < 0)
		ereport(ERROR, (errmsg("cluster_selection_epsilon must be finite and nonnegative")));
	if (strcmp(opts.method, "eom") && strcmp(opts.method, "leaf"))
		ereport(ERROR, (errmsg("cluster_selection_method must be eom or leaf")));
	if (opts.max_size < 0 || !isfinite(opts.max_fraction) ||
		opts.max_fraction < 0 || opts.max_fraction >= 1)
		ereport(ERROR, (errmsg("max_cluster_size must be nonnegative and max_cluster_size_fraction in [0, 1)")));
	return opts;
}

static VxcOptions
fit_options(FunctionCallInfo fcinfo, bool score)
{
	Datum		args[11];

	if (!score && PG_NARGS() == 14)
	{
		for (int i = 0; i < 11; i++)
			args[i] = PG_GETARG_DATUM(i + 3);
	}
	else
	{
		/* Relative validity takes only the MST options. Old views still
		 * invoke the five-argument CPU function from version 1.0. */
		args[0] = Int32GetDatum(5);
		args[1] = Int32GetDatum(-1);
		args[2] = CStringGetTextDatum("cpu");
		args[3] = CStringGetTextDatum("");
		args[4] = CStringGetTextDatum("euclidean");
		args[5] = Float8GetDatum(1);
		args[6] = Float8GetDatum(0);
		args[7] = CStringGetTextDatum("eom");
		args[8] = BoolGetDatum(false);
		args[9] = Int32GetDatum(0);
		args[10] = Float8GetDatum(0);
		for (int i = 3; i < PG_NARGS(); i++)
			args[i - 3 + (score ? 1 : 0)] = PG_GETARG_DATUM(i);
	}
	return vxc_options(args);
}

void
fit_vectors(const Dataset *data, const VxcOptions *opts, int64_t *labels,
			float *probabilities, char *medoids, double *validity)
{
	char		detail[768];
	char		error[768];

	vxc_run_hdbscan(data->points32, data->rows, data->dim, opts, labels, probabilities,
					medoids, validity, detail, error, sizeof(error));
	CHECK_FOR_INTERRUPTS();
	if (error[0])
		ereport(ERROR, (errmsg("HDBSCAN failed: %s", error)));
	ereport(vxc_gpu.trace ? NOTICE : DEBUG1, (errmsg("HDBSCAN: %s", detail)));
}

static Datum
run_fit(FunctionCallInfo fcinfo, HdbscanResult result)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;
	bool		score = result == VALIDITY;
	VxcOptions	opts = fit_options(fcinfo, score);
	Source		source;
	Dataset		data;
	int64_t    *labels;
	float	   *probabilities;
	char	   *medoids = NULL;
	double		validity = 0;

	if (!score)
		InitMaterializedSRF(fcinfo, 0);
	source = vector_source(PG_GETARG_OID(0), NameStr(*PG_GETARG_NAME(1)), NameStr(*PG_GETARG_NAME(2)));
	source.null_id_is_noise = score;
	data = load_vectors(&source, true);
	if (!data.rows || (score && data.rows < 2))
		PG_RETURN_NULL();
	labels = score ? data.ids : palloc_array(int64_t, data.rows);
	probabilities = score ? NULL : palloc_array(float, data.rows);
	if (result == WITH_MEDOIDS || result == MEDOIDS_ONLY)
		medoids = palloc_array(char, data.rows);

	fit_vectors(&data, &opts, labels, probabilities, medoids, score ? &validity : NULL);
	if (score)
	{
		if (isnan(validity))
			PG_RETURN_NULL();
		PG_RETURN_FLOAT8(validity);
	}
	for (int i = 0; i < data.rows; i++)
	{
		Datum		row[4];
		bool		nulls[4] = {false};

		if (result == MEDOIDS_ONLY)
		{
			Datum	   *values;
			ArrayType  *vector;

			if (!medoids[i])
				continue;
			values = palloc_array(Datum, data.dim);
			for (int j = 0; j < data.dim; j++)
				values[j] = Float4GetDatum(data.points32[(Size) i * data.dim + j]);
			vector = construct_array(values, data.dim, FLOAT4OID, sizeof(float), true, TYPALIGN_INT);
			row[0] = Int32GetDatum(labels[i]);
			row[1] = Int64GetDatum(data.ids[i]);
			row[2] = PointerGetDatum(vector);
			tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
			pfree(vector);
			pfree(values);
		}
		else
		{
			row[0] = Int64GetDatum(data.ids[i]);
			row[1] = Int32GetDatum(labels[i]);
			row[2] = Float4GetDatum(probabilities[i]);
			row[3] = BoolGetDatum(medoids && medoids[i]);
			tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
		}
	}
	PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(vxc_hdbscan);
Datum
vxc_hdbscan(PG_FUNCTION_ARGS)
{
	return run_fit(fcinfo, ASSIGNMENTS);
}

PG_FUNCTION_INFO_V1(vxc_hdbscan_with_medoids);
Datum
vxc_hdbscan_with_medoids(PG_FUNCTION_ARGS)
{
	return run_fit(fcinfo, WITH_MEDOIDS);
}

PG_FUNCTION_INFO_V1(vxc_hdbscan_medoids);
Datum
vxc_hdbscan_medoids(PG_FUNCTION_ARGS)
{
	return run_fit(fcinfo, MEDOIDS_ONLY);
}

PG_FUNCTION_INFO_V1(vxc_hdbscan_relative_validity);
Datum
vxc_hdbscan_relative_validity(PG_FUNCTION_ARGS)
{
	return run_fit(fcinfo, VALIDITY);
}

PG_FUNCTION_INFO_V1(vxc_hdbscan_vulkan_devices);
Datum
vxc_hdbscan_vulkan_devices(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;
	VxcDevice  *devices;
	int			count;
	char		error[512];

	InitMaterializedSRF(fcinfo, 0);
	count = vxc_list_devices(device_selector(PG_GETARG_TEXT_PP(0)), &devices, error, sizeof(error));
	PG_TRY();
	{
		if (error[0])
			ereport(ERROR, (errmsg("%s", error)));
		for (int i = 0; i < count; i++)
		{
			VxcDevice  *d = &devices[i];
			Datum		row[] = {
				Int32GetDatum(d->index), CStringGetTextDatum(d->name),
				CStringGetTextDatum(d->driver), CStringGetTextDatum(d->type),
				Int32GetDatum(d->subgroup), Int64GetDatum(d->shared_memory),
				Int64GetDatum(d->storage_buffer), BoolGetDatum(d->atomics),
				BoolGetDatum(d->coopmat), BoolGetDatum(d->selected)
			};
			bool		nulls[10] = {false};

			tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
		}
	}
	PG_FINALLY();
	{
		free(devices);
	}
	PG_END_TRY();
	PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(vxc_hdbscan_gpu_info);
Datum
vxc_hdbscan_gpu_info(PG_FUNCTION_ARGS)
{
	char		info[1024];

	vxc_device_info(device_selector(PG_GETARG_TEXT_PP(0)), false, info, sizeof(info));
	PG_RETURN_TEXT_P(cstring_to_text(info));
}

PG_FUNCTION_INFO_V1(vxc_hdbscan_backend);
Datum
vxc_hdbscan_backend(PG_FUNCTION_ARGS)
{
	char		info[32];

	vxc_device_info(device_selector(PG_GETARG_TEXT_PP(0)), true, info, sizeof(info));
	PG_RETURN_TEXT_P(cstring_to_text(info));
}

PG_FUNCTION_INFO_V1(vxc_hdbscan_vulkan_release);
Datum
vxc_hdbscan_vulkan_release(PG_FUNCTION_ARGS)
{
	vxc_release_vulkan(false);
	PG_RETURN_VOID();
}
