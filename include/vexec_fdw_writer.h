/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_FDW_WRITER_H
#define VEXEC_FDW_WRITER_H

#include "access/tupmacs.h"
#include "catalog/pg_type_d.h"
#include "utils/datum.h"
#include "vexec_fdw.h"

/* Producer helpers for scalar decoders. Allocate one native buffer per
 * attribute. Pass copy=true for transient pointers (e.g. COPY scratch). */
static inline void
vexec_fdw_allocate(VexecColumn *c, Form_pg_attribute a, int room, uint32 layouts)
{
	c->validity = palloc0_array(uint64, (room + 63) / 64);
	if (layouts & (1U << VEXEC_BYTE_BOOL))
	{
		c->layout = VEXEC_BYTE_BOOL;
		c->values = palloc0(room);
	}
	else if (layouts & (1U << VEXEC_FIXED))
	{
		c->layout = VEXEC_FIXED;
		c->width = c->stride = a->attlen;
		c->values = palloc0((Size) room * c->stride);
	}
	else if (layouts & (1U << VEXEC_DATUM))
	{
		c->layout = VEXEC_DATUM;
		c->values = palloc0_array(Datum, room);
	}
	else
		elog(ERROR, "unsupported foreign output layout");
}

static inline void
vexec_fdw_write(VexecColumn *c, Form_pg_attribute a, int row, Datum d, bool copy)
{
	((uint64 *) c->validity)[row / 64] |= UINT64CONST(1) << (row % 64);
	if (c->layout == VEXEC_DATUM)
		((Datum *) c->values)[row] = copy ? datumCopy(d, false, a->attlen) : d;
	else if (c->layout == VEXEC_BYTE_BOOL)
		((bool *) c->values)[row] = DatumGetBool(d);
	else
	{
		char	   *dest = (char *) c->values + row * c->stride;

		if (a->attbyval)
			store_att_byval(dest, d, a->attlen);
		else
			memcpy(dest, DatumGetPointer(d), a->attlen);
	}
}
#endif
