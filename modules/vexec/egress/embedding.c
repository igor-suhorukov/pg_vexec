/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Numeric Arrow results for pgvector and PostgreSQL real arrays. */
#include "postgres.h"

#include "access/htup_details.h"
#include "access/transam.h"
#include "catalog/dependency.h"
#include "catalog/pg_type.h"
#include "commands/extension.h"
#include "lib/stringinfo.h"
#include "utils/array.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/syscache.h"
#include "varatt.h"

#include "egress/embedding.h"
#include "egress/egress.h"

struct VexecEmbedding
{
	int			width;			/* element bytes */
	int			dim;			/* positive for FixedSizeList */
	bool		pgarray;		/* carries shape, bounds and nullable elements */

	StringInfoData values;
	int32	   *offsets;		/* element offsets for variable-length lists */
	StringInfoData validity;	/* real[] element bitmap, built on first NULL */
	int64		nulls;
	int32	   *shape_offsets;
	int32	   *dims;
	int32	   *lower_bounds;
};

/* Resolve the base type, including domains and installations outside public.
 * A type named vector from another extension or schema has no such layout. */
static int
pgvector_width(Oid typid)
{
	HeapTuple	tup;
	const char *name;
	int			width = 0;
	Oid			ext;

	if (typid < FirstNormalObjectId)
		return 0;
	tup = SearchSysCache1(TYPEOID, ObjectIdGetDatum(typid));
	if (!HeapTupleIsValid(tup))
		elog(ERROR, "cache lookup failed for type %u", typid);
	name = NameStr(((Form_pg_type) GETSTRUCT(tup))->typname);
	if (strcmp(name, "vector") == 0)
		width = sizeof(float4);
	else if (strcmp(name, "halfvec") == 0)
		width = sizeof(uint16);
	ReleaseSysCache(tup);
	if (width == 0)
		return 0;
	ext = get_extension_oid("vector", true);
	return OidIsValid(ext) && getExtensionOfObject(TypeRelationId, typid) == ext ? width : 0;
}

static const char *
embedding_format(bool pgarray, int32 dim)
{
	if (pgarray)
		return "+s";
	return dim > 0 ? psprintf("+w:%d", dim) : "+l";
}

/* Pin the formats advertised on a Flight ticket. A later SET applies to new
 * statements. The parameter reader accepts text for all these SQL types. */
void
vexec_egress_bind_formats(TupleDesc desc, VexecEgressField *fields, bool parameters)
{
	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(desc, i);
		int32		dim = att->atttypmod;
		Oid			base = getBaseTypeAndTypmod(att->atttypid, &dim);
		bool		pgarray = base == FLOAT4ARRAYOID;

		if (!fields[i].format && (pgarray || pgvector_width(base) > 0))
			fields[i].format = parameters || !vexec_arrow_embeddings ?
				"u" : embedding_format(pgarray, dim);
	}
}

VexecEmbedding *
vexec_embedding_type(VexecType *type, char *format, Size size,
					 const char **extension, const char **metadata)
{
	bool		pgarray = type->basetype == FLOAT4ARRAYOID;
	int			width = pgarray ? sizeof(float4) : pgvector_width(type->basetype);
	VexecEmbedding *e;

	if (width == 0)
		return NULL;
	e = palloc0(sizeof(*e));
	e->pgarray = pgarray;
	e->width = width;
	e->dim = pgarray ? -1 : type->basetypmod;
	strlcpy(format, embedding_format(pgarray, e->dim), size);
	if (e->dim > 0)
	{
		*extension = "arrow.fixed_shape_tensor";
		*metadata = psprintf("{\"shape\":[%d]}", e->dim);
	}
	return e;
}

/* An upper bound for deciding whether the receiver can send a vector
 * batch intact. Variable-sized columns are budgeted as rows arrive. */
int
vexec_embedding_max_bytes(VexecEmbedding *e)
{
	return e->dim > 0 ? e->dim * e->width : MaxAllocSize;
}

static struct ArrowSchema *
child_field(const char *format, const char *name, bool nullable)
{
	struct ArrowSchema *s = palloc0(sizeof(*s));

	s->format = format;
	s->name = name;
	s->flags = nullable ? ARROW_FLAG_NULLABLE : 0;
	return s;
}

/* All children share their parent's lifetime, including its release callback. */
static void
list_schema(struct ArrowSchema *s, const char *format, bool nullable)
{
	s->n_children = 1;
	s->children = palloc(sizeof(*s->children));
	s->children[0] = child_field(format, "item", nullable);
	s->children[0]->release = s->release;
}

void
vexec_embedding_schema(VexecEmbedding *e, struct ArrowSchema *s)
{
	static const char *const names[] = {"values", "dimensions", "lower_bounds"};

	if (!e->pgarray)
	{
		list_schema(s, e->width == 4 ? "f" : "e", false);
		return;
	}
	s->n_children = lengthof(names);
	s->children = palloc(sizeof(*s->children) * s->n_children);
	for (int i = 0; i < s->n_children; i++)
	{
		s->children[i] = child_field("+l", names[i], false);
		s->children[i]->release = s->release;
		list_schema(s->children[i], i == 0 ? "f" : "i", i == 0);
	}
}

/* Called in the batch context. StringInfo grows its buffer in the context
 * where it was created, even when rows arrive in a per-tuple context. */
void
vexec_embedding_begin(VexecEmbedding *e, int room)
{
	initStringInfo(&e->values);
	if (e->dim <= 0)
		e->offsets = palloc0(sizeof(int32) * (room + 1));
	if (e->pgarray)
	{
		initStringInfo(&e->validity);
		e->nulls = 0;
		e->shape_offsets = palloc0(sizeof(int32) * (room + 1));
		e->dims = palloc(sizeof(int32) * room * MAXDIM);
		e->lower_bounds = palloc(sizeof(int32) * room * MAXDIM);
	}
}

/* Reserve contiguous element slots. PostgreSQL's compact real[] omits NULL
 * elements, whereas Arrow gives each element a slot, including NULLs. */
static char *
append_slots(VexecEmbedding *e, int count)
{
	StringInfo	s = &e->values;
	char	   *p;
	int			bytes;

	if (count > (MaxAllocSize - 1 - s->len) / e->width)
		ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						errmsg("embedding values exceed the size limit for an Arrow buffer")));
	bytes = count * e->width;
	enlargeStringInfo(s, bytes);
	p = s->data + s->len;
	s->len += bytes;
	s->data[s->len] = '\0';
	return p;
}

static void
append_pgarray(VexecEmbedding *e, int row, ArrayType *a)
{
	int			ndim = ARR_NDIM(a);
	int			shape = e->shape_offsets[row];
	int			count = ArrayGetNItems(ndim, ARR_DIMS(a));
	int			start = e->offsets[row];
	const uint8 *bitmap = ARR_NULLBITMAP(a);
	const char *src = ARR_DATA_PTR(a);
	char	   *dst = append_slots(e, count);

	e->offsets[row + 1] = start + count;
	e->shape_offsets[row + 1] = shape + ndim;
	memcpy(e->dims + shape, ARR_DIMS(a), ndim * sizeof(int32));
	memcpy(e->lower_bounds + shape, ARR_LBOUND(a), ndim * sizeof(int32));

	if (bitmap || e->validity.len)
	{
		int			bytes = (start + count + 7) / 8 - e->validity.len;

		enlargeStringInfo(&e->validity, bytes);
		memset(e->validity.data + e->validity.len, 0xff, bytes);
		e->validity.len += bytes;
	}
	if (bitmap == NULL)
		memcpy(dst, src, count * sizeof(float4));
	else
	{
		for (int i = 0; i < count; i++, dst += sizeof(float4))
		{
			if (att_isnull(i, bitmap))
			{
				e->validity.data[(start + i) >> 3] &= ~(1U << ((start + i) & 7));
				memset(dst, 0, sizeof(float4));
				e->nulls++;
			}
			else
			{
				memcpy(dst, src, sizeof(float4));
				src += sizeof(float4);
			}
		}
	}
}

int64
vexec_embedding_append(VexecEmbedding *e, int row, Datum d, bool isnull)
{
	int			before = e->values.len;

	if (isnull)
	{
		if (e->dim > 0)
			memset(append_slots(e, e->dim), 0, e->dim * e->width);
		else
			e->offsets[row + 1] = e->offsets[row];
		if (e->pgarray)
			e->shape_offsets[row + 1] = e->shape_offsets[row];
	}
	else if (e->pgarray)
	{
		ArrayType  *a = DatumGetArrayTypeP(d);

		append_pgarray(e, row, a);
		if ((Pointer) a != DatumGetPointer(d))
			pfree(a);
	}
	else
	{
		/* pgvector's vector.h and halfvec.h: int16 dimension, int16
		 * reserved, then native IEEE float32 or binary16 values. */
		struct varlena *v = PG_DETOAST_DATUM_PACKED(d);
		const char *payload = VARDATA_ANY(v);
		Size		len = VARSIZE_ANY_EXHDR(v);
		int16		dim;

		if (len < 4)
			elog(ERROR, "invalid pgvector header in Arrow result");
		memcpy(&dim, payload, sizeof(dim));
		if (dim <= 0 || len != 4 + (Size) dim * e->width ||
			(e->dim > 0 && dim != e->dim))
			elog(ERROR, "invalid pgvector dimensions in Arrow result");
		memcpy(append_slots(e, dim), payload + 4, len - 4);
		if (e->offsets)
			e->offsets[row + 1] = e->offsets[row] + dim;
		if ((Pointer) v != DatumGetPointer(d))
			pfree(v);
	}
	return e->values.len - before;
}

static struct ArrowArray *
child_array(struct ArrowArray *parent, int i, int64 n, int nbuffers)
{
	struct ArrowArray *a = palloc0(sizeof(*a));

	a->length = n;
	a->n_buffers = nbuffers;
	a->buffers = palloc0(sizeof(*a->buffers) * nbuffers);
	a->release = parent->release;
	parent->children[i] = a;
	return a;
}

static struct ArrowArray *
list_values(struct ArrowArray *list, int count, const int32 *offsets, const void *data)
{
	struct ArrowArray *child;

	list->n_buffers = offsets ? 2 : 1;
	if (offsets)
		list->buffers[1] = offsets;
	list->n_children = 1;
	list->children = palloc(sizeof(*list->children));
	child = child_array(list, 0, count, 2);
	child->buffers[1] = data;
	return child;
}

void
vexec_embedding_array(VexecEmbedding *e, struct ArrowArray *a)
{
	int			count = e->values.len / e->width;
	int			n = a->length;
	struct ArrowArray *list;
	struct ArrowArray *values;

	if (!e->pgarray)
	{
		list_values(a, count, e->offsets, e->values.data);
		return;
	}
	a->n_buffers = 1;
	a->n_children = 3;
	a->children = palloc(sizeof(*a->children) * a->n_children);
	list = child_array(a, 0, n, 2);
	values = list_values(list, count, e->offsets, e->values.data);
	values->null_count = e->nulls;
	values->buffers[0] = e->nulls ? e->validity.data : NULL;
	for (int i = 1; i <= 2; i++)
	{
		list = child_array(a, i, n, 2);
		list_values(list, e->shape_offsets[n], e->shape_offsets,
					i == 1 ? e->dims : e->lower_bounds);
	}
}
