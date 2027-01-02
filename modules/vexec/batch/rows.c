/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * rows.c
 *	  Rows into a batch, a batch's values as Datums, and rows out of a batch
 *	  through a slot (pg_vector_executor.md §3.6, §3.7).
 *
 * Rows in.  A batch filled from rows -- a row child's slots, the slot path
 * of every access method without a source -- is written in its columns'
 * build shapes, the PostgreSQL format's with numerics as Datums, and then
 * converted to the shapes the format in effect gives them
 * (vexec_batch_apply_config). Readers that append rows in order may
 * write bounded numerics directly as scaled integers instead.
 * Varlena values are copied into the batch's
 * arena with their headers, since a child's slot is valid only until its
 * next call: short headers kept for the types whose functions take them,
 * 4-byte headers at the type's alignment for the others; compressed and
 * external values kept as they are, detoasted when something needs their
 * bytes; expanded objects flattened, as datumCopy does
 * (PG19:src/backend/utils/adt/datum.c:143-154).
 *
 * Datums.  vexec_vec_datum() gives a row's value as PostgreSQL holds it,
 * whatever the column's shape: the fallback evaluator, a row parent and
 * tuplesort read values this way.  Under the PostgreSQL format it costs a
 * load, and varlena Datums point into the batch; under the Arrow format
 * bools are unpacked, temporal values shifted back, intervals rebuilt and
 * varlena values copied, unless their Datums were kept beside their views
 * (§3.4.2).  What it writes goes into the batch's arena, and lives as long
 * as the batch.
 *
 * Rows out.  vexec_batch_store_row() fills a virtual slot with a row's
 * values; the row is valid until the batch is reset, the usual rule for a
 * node's result slot.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/detoast.h"
#include "access/tupmacs.h"
#include "datatype/timestamp.h"
#include "executor/tuptable.h"
#include "utils/date.h"
#include "utils/expandeddatum.h"
#include "varatt.h"

#include "vexec.h"
#include "batch/batch.h"
#include "exec/profile.h"

/* Only count real detoast requests. Copying an external pointer is cheap. */
struct varlena *
vexec_detoast_profiled(struct varlena *vl)
{
	if (likely(vexec_active_profile == NULL))
		return detoast_attr(vl);
	if (VARATT_IS_EXTERNAL_ONDISK(vl))
	{
		varatt_external ext;

		VARATT_EXTERNAL_GET_POINTER(ext, vl);
		vexec_active_profile->toast_fetches++;
		if (VARATT_EXTERNAL_IS_COMPRESSED(ext))
			vexec_active_profile->toast_decompressions++;
	}
	else if (VARATT_IS_COMPRESSED(vl))
		vexec_active_profile->toast_decompressions++;
	return detoast_attr(vl);
}

/* Every column empty, in its build shape, room for a batch's rows. */
void
vexec_batch_begin_rows(VexecBatch *batch)
{
	vexec_batch_begin_rows_limit(batch, vexec_batch_rows);
}

void
vexec_batch_begin_rows_limit(VexecBatch *batch, int room)
{
	int			i;

	if (batch->nrows != 0)
		elog(ERROR, "vexec batch begins its rows with %d rows in it", batch->nrows);
	Assert(room > 0 && room <= VEXEC_BATCH_ROWS);
	batch->room = room;
	for (i = 0; i < batch->ncols; i++)
	{
		VexecVec   *v = &batch->cols[i];
		VexecShape	shape;

		vexec_type_build_shape(v->type, &shape);
		vexec_vec_init(batch, v, &shape, 0);
		/* room for the batch's rows: vec_init allocated for none */
		switch (shape.layout)
		{
			case VEXEC_FIXED:
				v->values = vexec_batch_alloc0(batch, (Size) shape.stride * batch->room);
				break;
			case VEXEC_BYTE_BOOL:
				v->values = vexec_batch_alloc0(batch, batch->room);
				break;
			case VEXEC_DATUM:
				v->values = vexec_batch_alloc0(batch, sizeof(Datum) * batch->room);
				break;
			default:
				elog(ERROR, "unexpected build layout %d", shape.layout);
		}
	}
	batch->filling = true;
}

/* For readers that append in order and apply this layout after filling. */
void
vexec_batch_begin_scaled_rows(VexecBatch *in, int room, const VexecLayoutConfig *layout)
{
	vexec_batch_begin_rows_limit(in, room);
	if (sizeof(Datum) != sizeof(int64) || layout->numeric == VEXEC_NUMERIC_VARLENA)
		return;
	for (int i = 0; i < in->ncols; i++)
		if (in->types[i]->scaled_width == 8)
			vexec_type_shape(in->types[i], layout, &in->cols[i].shape);
}

/*
 * A scaled int64 fits the slot allocated for a Datum. Decode directly
 * from the tuple, including unaligned short headers. On the first value
 * that needs the ordinary representation (e.g. NaN), restore just this
 * column's prefix and let the normal layout conversion handle the batch.
 */
void
vexec_vec_write_scaled(VexecBatch *in, VexecVec *v, int row, Datum d)
{
	const VexecType *type = v->type;
	const varlena *vl = (const varlena *) DatumGetPointer(d);
	int128		value;

	if (likely(!VARATT_IS_EXTERNAL(vl) && !VARATT_IS_COMPRESSED(vl) &&
			   vexec_numeric_to_scaled(d, type->scale, type->digits, 8, &value)))
	{
		((int64 *) v->values)[row] = (int64) value;
		return;
	}
	for (int i = 0; i < row; i++)
	{
		if (!v->validity || vexec_bit(v->validity, i))
			((Datum *) v->values)[i] =
				vexec_scaled_to_numeric(in, ((int64 *) v->values)[i], type->scale);
	}
	vexec_type_build_shape(type, &v->shape);
	((Datum *) v->values)[row] = vexec_varlena_copy(in, type, d);
}

/* Keep accounting out of each hot copy path. Flattening an expanded
 * object is not a memcpy. An indirect value is counted at its target. */
static pg_noinline void
profile_copy(const VexecType *type, const varlena *vl)
{
	if (type->typlen == -2)
		vexec_active_profile->copy_bytes += strlen((const char *) vl) + 1;
	else if (VARATT_IS_SHORT(vl) && !VARATT_IS_EXTERNAL(vl) && !type->short_ok)
	{
		vexec_active_profile->short_expanded++;
		vexec_active_profile->copy_bytes += VARSIZE_SHORT(vl) - VARHDRSZ_SHORT;
	}
	else if (!VARATT_IS_EXTERNAL_EXPANDED(vl) && !VARATT_IS_EXTERNAL_INDIRECT(vl))
		vexec_active_profile->copy_bytes += VARSIZE_ANY(vl);
}

/*
 * A varlena or cstring Datum copied into the batch's arena, in the form the
 * batch holds it (above).
 */
Datum
vexec_varlena_copy(VexecBatch *batch, const VexecType *type, Datum value)
{
	varlena    *vl = (varlena *) DatumGetPointer(value);
	Size		align = Max(type->alignby, sizeof(int32));
	char	   *p;

	if (unlikely(vexec_active_profile != NULL))
		profile_copy(type, vl);
	if (type->typlen == -2)
	{
		Size		len = strlen(DatumGetCString(value)) + 1;

		p = vexec_arena_alloc(&batch->arena, len, 1, NULL, NULL);
		memcpy(p, DatumGetCString(value), len);
		return PointerGetDatum(p);
	}

	if (VARATT_IS_SHORT(vl) && !VARATT_IS_EXTERNAL(vl))
	{
		Size		len = VARSIZE_SHORT(vl);

		if (type->short_ok)
		{
			p = vexec_arena_alloc(&batch->arena, len, 1, NULL, NULL);
			memcpy(p, vl, len);
		}
		else
		{
			Size		datalen = len - VARHDRSZ_SHORT;

			p = vexec_arena_alloc(&batch->arena, datalen + VARHDRSZ, align, NULL, NULL);
			SET_VARSIZE(p, datalen + VARHDRSZ);
			/* Inline the common payload sizes of packed numerics. */
			switch (datalen)
			{
				case 2:
					memcpy(VARDATA(p), VARDATA_SHORT(vl), 2);
					break;
				case 4:
					memcpy(VARDATA(p), VARDATA_SHORT(vl), 4);
					break;
				case 6:
					memcpy(VARDATA(p), VARDATA_SHORT(vl), 6);
					break;
				case 8:
					memcpy(VARDATA(p), VARDATA_SHORT(vl), 8);
					break;
				default:
					memcpy(VARDATA(p), VARDATA_SHORT(vl), datalen);
			}
		}
		return PointerGetDatum(p);
	}
	if (VARATT_IS_EXTERNAL_EXPANDED(vl))
	{
		ExpandedObjectHeader *eoh = DatumGetEOHP(value);
		Size		len = EOH_get_flat_size(eoh);

		p = vexec_arena_alloc(&batch->arena, len, MAXIMUM_ALIGNOF, NULL, NULL);
		EOH_flatten_into(eoh, p, len);
		return PointerGetDatum(p);
	}
	if (VARATT_IS_EXTERNAL_INDIRECT(vl))
	{
		varatt_indirect redirect;

		VARATT_EXTERNAL_GET_POINTER(redirect, vl);
		return vexec_varlena_copy(batch, type, PointerGetDatum(redirect.pointer));
	}
	if (VARATT_IS_EXTERNAL(vl))
	{
		/* a TOAST pointer is copied as a pointer, not fetched (§3.5.2) */
		Size		len = VARSIZE_ANY(vl);

		p = vexec_arena_alloc(&batch->arena, len, 1, NULL, NULL);
		memcpy(p, vl, len);
		return PointerGetDatum(p);
	}

	/* a 4-byte header, compressed or not */
	{
		Size		len = VARSIZE(vl);

		p = vexec_arena_alloc(&batch->arena, len, align, NULL, NULL);
		memcpy(p, vl, len);
		return PointerGetDatum(p);
	}
}

/*
 * Mark row `row` of a column being filled NULL, making its validity bitmap
 * on the first: the rows before it valid, and each row after it valid as
 * it is written (vexec_bit_set).
 */
void
vexec_vec_set_null(VexecBatch *batch, VexecVec *v, int row)
{
	if (v->validity == NULL)
	{
		int			i;

		v->validity = vexec_bitmap_alloc(batch, batch->filling ? batch->room : VEXEC_BATCH_ROWS, false);
		for (i = 0; i < row / 64; i++)
			v->validity[i] = ~UINT64CONST(0);
		if (row % 64)
			v->validity[row / 64] = (UINT64CONST(1) << (row % 64)) - 1;
	}
	vexec_bit_clear(v->validity, row);
}

/* Store one PostgreSQL value in a preallocated build-shape column. */
void
vexec_vec_write_build(VexecBatch *batch, VexecVec *v, int row, const Datum *value, bool isnull)
{
	const VexecType *type = v->type;

	if (isnull)
	{
		vexec_vec_set_null(batch, v, row);
		if (v->shape.layout == VEXEC_DATUM)
			((Datum *) v->values)[row] = (Datum) 0;
	}
	else
	{
		Datum d = *value;

		if (v->validity)
			vexec_bit_set(v->validity, row);
		switch (v->shape.layout)
		{
			case VEXEC_BYTE_BOOL:
				((uint8 *) v->values)[row] = DatumGetBool(d) ? 1 : 0;
				break;
			case VEXEC_FIXED:
				{
					char	   *p = (char *) v->values + (Size) row * v->shape.stride;

					if (type->typbyval)
						store_att_byval(p, d, type->typlen);
					else
						memcpy(p, DatumGetPointer(d), type->typlen);
					break;
				}
			case VEXEC_SCALED:
				vexec_vec_write_scaled(batch, v, row, d);
				break;
			case VEXEC_DATUM:
				((Datum *) v->values)[row] = vexec_varlena_copy(batch, type, d);
				break;
			default:
				elog(ERROR, "unexpected build layout %d", v->shape.layout);
		}
	}
}

/* Append a row of values, one per column, as a slot holds them. */
void
vexec_batch_add_values(VexecBatch *batch, const Datum *values, const bool *isnull)
{
	int			row = batch->nrows;
	int			i;

	if (!batch->filling)
		elog(ERROR, "vexec batch takes no rows once its columns are converted, encoded or compacted");
	if (row >= batch->room)
		elog(ERROR, "vexec batch is full");

	for (i = 0; i < batch->ncols; i++)
	{
		VexecVec   *v = &batch->cols[i];

		vexec_vec_write_build(batch, v, row, &values[i], isnull[i]);
		v->nvalues = row + 1;
	}
	batch->nrows = row + 1;
}

/*
 * Append a slot's row.  attnums names, for each column, the slot's
 * attribute it reads (1-based); NULL reads them in order.
 */
void
vexec_batch_add_slot(VexecBatch *batch, TupleTableSlot *slot, const AttrNumber *attnums)
{
	Datum		values[MaxTupleAttributeNumber];
	bool		isnull[MaxTupleAttributeNumber];
	int			maxatt = 0;
	int			i;

	for (i = 0; i < batch->ncols; i++)
		maxatt = Max(maxatt, attnums ? attnums[i] : i + 1);
	slot_getsomeattrs(slot, maxatt);
	for (i = 0; i < batch->ncols; i++)
	{
		int			a = (attnums ? attnums[i] : i + 1) - 1;

		values[i] = slot->tts_values[a];
		isnull[i] = slot->tts_isnull[a];
	}
	vexec_batch_add_values(batch, values, isnull);
}

/*
 * Bytes as a varlena Datum of a type, in the arena: a short header where
 * the type's functions take one and the value fits, else a 4-byte header
 * at the type's alignment.  A cstring type gets its terminating zero.
 */
static Datum
bytes_as_datum(VexecBatch *batch, const VexecType *type, const char *data, Size len)
{
	char	   *p;

	if (type->typlen == -2)
	{
		p = vexec_arena_alloc(&batch->arena, len + 1, 1, NULL, NULL);
		memcpy(p, data, len);
		p[len] = '\0';
	}
	else if (type->short_ok && len + VARHDRSZ_SHORT <= VARATT_SHORT_MAX)
	{
		p = vexec_arena_alloc(&batch->arena, len + VARHDRSZ_SHORT, 1, NULL, NULL);
		SET_VARSIZE_SHORT(p, len + VARHDRSZ_SHORT);
		memcpy(p + VARHDRSZ_SHORT, data, len);
	}
	else
	{
		p = vexec_arena_alloc(&batch->arena, len + VARHDRSZ,
							  Max(type->alignby, sizeof(int32)), NULL, NULL);
		SET_VARSIZE(p, len + VARHDRSZ);
		memcpy(VARDATA(p), data, len);
	}
	return PointerGetDatum(p);
}

/* A value of a FIXED column as a Datum. */
static Datum
fixed_datum(VexecBatch *batch, const VexecVec *v, int row)
{
	const VexecType *type = v->type;
	const char *p = (const char *) v->values + (Size) row * v->shape.stride;

	switch (type->tclass)
	{
		case VEXEC_TC_DATE:
			{
				int32		d;

				memcpy(&d, p, sizeof(int32));
				if (v->shape.arrow_values && !DATE_NOT_FINITE(d))
					d -= (int32) VEXEC_EPOCH_DAYS;
				return DateADTGetDatum(d);
			}
		case VEXEC_TC_TIMESTAMP:
			{
				int64		t;

				memcpy(&t, p, sizeof(int64));
				if (v->shape.arrow_values && !TIMESTAMP_NOT_FINITE(t))
					t -= VEXEC_EPOCH_USECS;
				return Int64GetDatum(t);
			}
		case VEXEC_TC_INTERVAL:
			if (v->shape.arrow_values)
			{
				/* {int32 months; int32 days; int64 ns} back to PostgreSQL's */
				Interval   *iv;
				int32		months;
				int32		days;
				int64		ns;

				memcpy(&months, p, sizeof(int32));
				memcpy(&days, p + 4, sizeof(int32));
				memcpy(&ns, p + 8, sizeof(int64));
				iv = (Interval *) vexec_arena_alloc(&batch->arena, sizeof(Interval),
													sizeof(int64), NULL, NULL);
				iv->time = ns / 1000;
				iv->day = days;
				iv->month = months;
				return PointerGetDatum(iv);
			}
			if (((uintptr_t) p) % ALIGNOF_DOUBLE != 0)
			{
				/* a source's interval, not aligned: a copy */
				char	   *q = vexec_arena_alloc(&batch->arena, sizeof(Interval),
												  ALIGNOF_DOUBLE, NULL, NULL);

				memcpy(q, p, sizeof(Interval));
				return PointerGetDatum(q);
			}
			return PointerGetDatum(p);
		case VEXEC_TC_FIXED:
			return fetch_att(p, true, type->typlen);
		default:				/* BYREF */
			if (((uintptr_t) p) % type->alignby == 0)
				return PointerGetDatum(p);
			else
			{
				/* packed (the Arrow format) and not aligned: a copy */
				char	   *q = vexec_arena_alloc(&batch->arena, type->typlen, type->alignby,
												  NULL, NULL);

				memcpy(q, p, type->typlen);
				return PointerGetDatum(q);
			}
	}
}

/* A row's value as PostgreSQL holds it, whatever the column's shape. */
Datum
vexec_vec_datum(VexecBatch *batch, const VexecVec *v, int row, bool *isnull)
{
	if (v->encoding == VEXEC_JOIN_INDEXED)
	{
		row = v->row_index[row];
		v = v->indexed_base;
	}
	if (vexec_vec_isnull(v, row))
	{
		*isnull = true;
		return (Datum) 0;
	}
	*isnull = false;
	if (v->encoding == VEXEC_CONST)
		row = 0;
	else if (v->encoding == VEXEC_DICT)
	{
		bool		dnull;

		return vexec_vec_datum(batch, v->dictionary, v->codes[row], &dnull);
	}

	switch (v->shape.layout)
	{
		case VEXEC_FIXED:
			return fixed_datum(batch, v, row);
		case VEXEC_BYTE_BOOL:
			return BoolGetDatum(((const uint8 *) v->values)[row] != 0);
		case VEXEC_BIT_BOOL:
			return BoolGetDatum(vexec_bit((const uint64 *) v->values, row));
		case VEXEC_SCALED:
			{
				int128		value;

				if (v->shape.width == 8)
				{
					int64		v64;

					memcpy(&v64, (const char *) v->values + (Size) row * 8, sizeof(int64));
					value = v64;
				}
				else
					memcpy(&value, (const char *) v->values + (Size) row * 16, sizeof(int128));
				return vexec_scaled_to_numeric(batch, value, v->shape.scale);
			}
		case VEXEC_DATUM:
			return ((const Datum *) v->values)[row];
		case VEXEC_VIEW:
		case VEXEC_OFFSETS:
			{
				const char *p;
				Size		len;

				if (v->datums != NULL)
					return v->datums[row];
				vexec_vec_value_bytes(v, row, &p, &len);
				return bytes_as_datum(batch, v->type, p, len);
			}
		case VEXEC_STRUCT:
		case VEXEC_LIST:
		case VEXEC_MAP:
			{
				/* PQ21 (§3.40): its source's Datum, in the batch's memory */
				MemoryContext old = MemoryContextSwitchTo(batch->mcxt);
				Datum		d = v->nested->datum(v->nested->owner, v->nested->column, row, isnull);

				MemoryContextSwitchTo(old);
				return d;
			}
	}
	elog(ERROR, "unexpected layout %d", v->shape.layout);
	return (Datum) 0;			/* keep the compiler quiet */
}

/*
 * A row of the batch into a virtual slot of as many attributes as the
 * batch has columns, in their order.
 */
void
vexec_batch_store_row(VexecBatch *batch, int row, TupleTableSlot *slot)
{
	int			i;

	Assert(slot->tts_tupleDescriptor->natts >= batch->ncols);
	ExecClearTuple(slot);
	for (i = 0; i < batch->ncols; i++)
		slot->tts_values[i] = vexec_vec_datum(batch, &batch->cols[i], row, &slot->tts_isnull[i]);
	for (; i < slot->tts_tupleDescriptor->natts; i++)
	{
		slot->tts_values[i] = (Datum) 0;
		slot->tts_isnull[i] = true;
	}
	ExecStoreVirtualTuple(slot);
}
