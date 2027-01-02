/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include <math.h>

#include "catalog/pg_type_d.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/tuplestore.h"

#include "cluster.h"

PG_FUNCTION_INFO_V1(vxc_capabilities);
Datum
vxc_capabilities(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;
	VxcCapabilities caps = {0};
	char		error[512];

	InitMaterializedSRF(fcinfo, 0);
	if (!vxc_get_caps(device_selector(PG_GETARG_TEXT_PP(0)), &caps, error, sizeof(error)))
	{
		if (*error)
			ereport(ERROR, (errmsg("%s", error)));
		PG_RETURN_NULL();
	}
	PG_TRY();
	{
		ArrayBuildState *shapes = initArrayResult(TEXTOID, CurrentMemoryContext, false);
		char	   *line = caps.shapes;
		char	   *end;
		Datum		row[9];
		bool		nulls[9] = {false};

		while ((end = strchr(line, '\n')) != NULL)
		{
			*end = '\0';
			accumArrayResult(shapes, CStringGetTextDatum(line), false, TEXTOID, CurrentMemoryContext);
			line = end + 1;
		}
		row[0] = CStringGetTextDatum(caps.name);
		row[1] = Int32GetDatum(caps.subgroup);
		row[2] = Int32GetDatum(caps.invocations);
		row[3] = Int64GetDatum(caps.groups);
		row[4] = Int64GetDatum(caps.local_bytes);
		row[5] = Int64GetDatum(caps.visible_bytes);
		row[6] = BoolGetDatum(caps.fp64);
		row[7] = BoolGetDatum(caps.coopmat);
		row[8] = makeArrayResult(shapes, CurrentMemoryContext);
		tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
	}
	PG_FINALLY();
	{
		free(caps.shapes);
	}
	PG_END_TRY();
	PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(vxc_support);
Datum
vxc_support(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;
	int			rows = PG_GETARG_INT32(0);
	int			dim = PG_GETARG_INT32(1);
	int			samples = PG_GETARG_INT32(2);
	double		alpha = PG_GETARG_FLOAT8(4);
	int			p = PG_GETARG_INT32(6);
	int64		pairs = PG_GETARG_INT64(7);
	bool		supported[4] = {false};
	char		error[512];
	Datum		row[4];
	bool		nulls[4] = {false};

	InitMaterializedSRF(fcinfo, 0);
	if (p == -1)
		p = rows;
	if (pairs == -1)
		pairs = (int64) p * p;
	if (rows < 1 || dim < 1 || samples < 1 || p < 0 || p > rows ||
		pairs < p || pairs > (int64) p * p || !isfinite(alpha) || alpha <= 0)
		ereport(ERROR, (errmsg("invalid HDBSCAN input or medoid dimensions")));
	vxc_support_check(rows, dim, samples, text_to_cstring(PG_GETARG_TEXT_PP(3)), alpha,
					  device_selector(PG_GETARG_TEXT_PP(5)), p, pairs, supported, error, sizeof(error));
	CHECK_FOR_INTERRUPTS();
	if (*error)
		ereport(ERROR, (errmsg("%s", error)));
	for (int i = 0; i < 4; ++i)
		row[i] = BoolGetDatum(supported[i]);
	tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
	PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(vxc_last_profile);
Datum
vxc_last_profile(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;
	const VxcProfile *p = &vxc_profile;
	Datum		row[11];
	bool		nulls[11] = {false};
	double		total = 0;

	InitMaterializedSRF(fcinfo, 0);
	if (p->rows)
	{
		row[0] = Int32GetDatum(p->rows);
		row[1] = Int32GetDatum(p->dim);
		row[2] = CStringGetTextDatum(p->device);
		row[3] = CStringGetTextDatum(p->gpu_step ? "vulkan" : "cpu");
		row[4] = CStringGetTextDatum(p->gpu_step == 2 ? "vulkan" : "cpu");
		row[5] = CStringGetTextDatum(!p->medoids ? "off" : p->gpu_medoid ? "vulkan" : "cpu");
		for (int i = 0; i < 4; ++i)
		{
			row[6 + i] = Float8GetDatum(p->ms[i]);
			total += p->ms[i];
		}
		row[10] = Float8GetDatum(total);
		tuplestore_putvalues(rs->setResult, rs->setDesc, row, nulls);
	}
	PG_RETURN_NULL();
}
