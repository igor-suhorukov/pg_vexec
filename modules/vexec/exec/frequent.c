/* SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
 * Weighted Misra-Gries summaries for explicit approximate SQL aggregates.
 * A reduction cancels an equal weight from every counter and the new
 * item. Merging feeds the residual weights through exactly the same rule.
 */
#include "postgres.h"

#include "catalog/pg_type.h"
#include "common/hashfn.h"
#include "common/int.h"
#include "fmgr.h"
#include "libpq/pqformat.h"
#include "mb/pg_wchar.h"
#include "port/pg_bitutils.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/memutils.h"
#include "utils/pg_locale.h"

PG_FUNCTION_INFO_V1(vexec_frequent_step);
PG_FUNCTION_INFO_V1(vexec_frequent_combine);
PG_FUNCTION_INFO_V1(vexec_frequent_serialize);
PG_FUNCTION_INFO_V1(vexec_frequent_deserialize);
PG_FUNCTION_INFO_V1(vexec_frequent_merge);
PG_FUNCTION_INFO_V1(vexec_frequent_final);
PG_FUNCTION_INFO_V1(vexec_frequent_top_k);

#define FREQ_VERSION 0x56464b01
#define FREQ_BYTES (16 * 1024 * 1024)

typedef struct Counter
{
	text	   *key;
	int64		weight;
	uint32		hash;
} Counter;

typedef struct Summary
{
	MemoryContext context;
	int			k;
	int			capacity;
	int			used;
	int			bytes;
	uint16	   *slots;			/* counter index + 1, zero for empty */
	Counter    *items;
} Summary;

static MemoryContext
aggregate_context(FunctionCallInfo fcinfo)
{
	MemoryContext context;

	if (!AggCheckCallContext(fcinfo, &context))
		elog(ERROR, "frequent items transition called outside aggregate");
	return context;
}

static Summary *
summary_get(Summary *s, MemoryContext context, int k)
{
	if (k < 1 || k > 1024 || (s && s->k != k))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("k must be constant within a group and between 1 and 1024")));
	if (!s)
	{
		s = MemoryContextAllocZero(context, sizeof(*s));
		s->context = context;
		s->k = k;
		s->capacity = pg_nextpower2_32(Min(8192, 256 * k));
		s->items = MemoryContextAlloc(context, s->capacity * sizeof(Counter));
		s->slots = MemoryContextAllocZero(context, 2 * s->capacity * sizeof(uint16));
	}
	return s;
}

static void
offer(Summary *s, const char *bytes, int len, int64 weight)
{
	uint32		hash = hash_bytes((const unsigned char *) bytes, len);
	uint32		mask = 2 * s->capacity - 1;
	uint32		pos = hash & mask;
	Counter    *c;

	while (s->slots[pos])
	{
		c = &s->items[s->slots[pos] - 1];
		if (c->hash == hash && VARSIZE(c->key) == VARHDRSZ + len &&
			memcmp(VARDATA(c->key), bytes, len) == 0)
		{
			if (pg_add_s64_overflow(c->weight, weight, &c->weight))
				ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
								errmsg("frequent item count overflow")));
			return;
		}
		pos = (pos + 1) & mask;
	}

	if (s->used == s->capacity)
	{
		int64		delta = weight;
		int			kept = 0;

		for (int i = 0; i < s->used; i++)
			delta = Min(delta, s->items[i].weight);
		memset(s->slots, 0, 2 * s->capacity * sizeof(uint16));
		for (int i = 0; i < s->used; i++)
		{
			c = &s->items[i];
			c->weight -= delta;
			if (c->weight == 0)
			{
				s->bytes -= VARSIZE(c->key);
				pfree(c->key);
				continue;
			}
			pos = c->hash & mask;
			while (s->slots[pos])
				pos = (pos + 1) & mask;
			s->items[kept] = *c;
			s->slots[pos] = ++kept;
		}
		s->used = kept;
		weight -= delta;
		if (!weight)
			return;
		pos = hash & mask;
		while (s->slots[pos])
			pos = (pos + 1) & mask;
	}

	if (len > FREQ_BYTES - s->bytes - VARHDRSZ)
		ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						errmsg("frequent item keys exceed 16 MB per group")));
	c = &s->items[s->used];
	c->hash = hash;
	c->weight = weight;
	c->key = MemoryContextAlloc(s->context, VARHDRSZ + len);
	SET_VARSIZE(c->key, VARHDRSZ + len);
	memcpy(VARDATA(c->key), bytes, len);
	s->bytes += VARHDRSZ + len;
	s->slots[pos] = ++s->used;
}

Datum
vexec_frequent_step(PG_FUNCTION_ARGS)
{
	Summary    *s = PG_ARGISNULL(0) ? NULL : (Summary *) PG_GETARG_POINTER(0);

	if (PG_ARGISNULL(2))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("k cannot be NULL")));
	if (!s && OidIsValid(PG_GET_COLLATION()) &&
		!pg_newlocale_from_collation(PG_GET_COLLATION())->deterministic)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("frequent items require deterministic collation")));
	s = summary_get(s, aggregate_context(fcinfo), PG_GETARG_INT32(2));
	if (!PG_ARGISNULL(1))
	{
		text	   *t = PG_GETARG_TEXT_PP(1);

		offer(s, VARDATA_ANY(t), VARSIZE_ANY_EXHDR(t), 1);
		PG_FREE_IF_COPY(t, 1);
	}
	PG_RETURN_POINTER(s);
}

Datum
vexec_frequent_combine(PG_FUNCTION_ARGS)
{
	Summary    *s = PG_ARGISNULL(0) ? NULL : (Summary *) PG_GETARG_POINTER(0);

	if (!PG_ARGISNULL(1))
	{
		Summary    *r = (Summary *) PG_GETARG_POINTER(1);

		s = summary_get(s, aggregate_context(fcinfo), r->k);
		for (int i = 0; i < r->used; i++)
		{
			Counter    *c = &r->items[i];

			offer(s, VARDATA(c->key), VARSIZE(c->key) - VARHDRSZ, c->weight);
		}
	}
	if (!s)
		PG_RETURN_NULL();
	PG_RETURN_POINTER(s);
}

Datum
vexec_frequent_serialize(PG_FUNCTION_ARGS)
{
	Summary    *s = (Summary *) PG_GETARG_POINTER(0);
	StringInfoData buf;

	pq_begintypsend(&buf);
	pq_sendint32(&buf, FREQ_VERSION);
	pq_sendint32(&buf, GetDatabaseEncoding());
	pq_sendint32(&buf, s->k);
	pq_sendint32(&buf, s->used);
	for (int i = 0; i < s->used; i++)
	{
		Counter    *c = &s->items[i];
		int			len = VARSIZE(c->key) - VARHDRSZ;

		pq_sendint64(&buf, c->weight);
		pq_sendint32(&buf, len);
		pq_sendbytes(&buf, VARDATA(c->key), len);
	}
	PG_RETURN_BYTEA_P(pq_endtypsend(&buf));
}

/* SQL bytea and parallel aggregate states use the same checked wire format.
 * Stream into the destination to avoid a second long-lived allocation. */
static Summary *
read_summary(Summary *s, MemoryContext context, bytea *data)
{
	StringInfoData buf;
	int			n;

	initReadOnlyStringInfo(&buf, VARDATA_ANY(data), VARSIZE_ANY_EXHDR(data));
	if (pq_getmsgint(&buf, 4) != FREQ_VERSION ||
		pq_getmsgint(&buf, 4) != GetDatabaseEncoding())
		ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						errmsg("invalid frequent item version or encoding")));
	s = summary_get(s, context, pq_getmsgint(&buf, 4));
	n = pq_getmsgint(&buf, 4);
	if (n < 0 || n > s->capacity)
		ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						errmsg("invalid frequent item cardinality")));
	for (int i = 0; i < n; i++)
	{
		int64		weight = pq_getmsgint64(&buf);
		int			len = pq_getmsgint(&buf, 4);
		const char *key;

		if (weight <= 0 || len < 0 || len > FREQ_BYTES)
			ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
							errmsg("invalid frequent item weight or length")));
		key = pq_getmsgbytes(&buf, len);
		pg_verify_mbstr(GetDatabaseEncoding(), key, len, false);
		offer(s, key, len, weight);
	}
	pq_getmsgend(&buf);
	return s;
}

Datum
vexec_frequent_deserialize(PG_FUNCTION_ARGS)
{
	if (PG_ARGISNULL(0))
		PG_RETURN_NULL();
	PG_RETURN_POINTER(read_summary(NULL, aggregate_context(fcinfo), PG_GETARG_BYTEA_PP(0)));
}

Datum
vexec_frequent_merge(PG_FUNCTION_ARGS)
{
	Summary    *s = PG_ARGISNULL(0) ? NULL : (Summary *) PG_GETARG_POINTER(0);

	if (!PG_ARGISNULL(1))
		s = read_summary(s, aggregate_context(fcinfo), PG_GETARG_BYTEA_PP(1));
	if (!s)
		PG_RETURN_NULL();
	PG_RETURN_POINTER(s);
}

static int
rank_counter(const void *a, const void *b)
{
	const Counter *x = *(const Counter *const *) a;
	const Counter *y = *(const Counter *const *) b;
	int			lx = VARSIZE(x->key) - VARHDRSZ;
	int			ly = VARSIZE(y->key) - VARHDRSZ;
	int			cmp;

	if (x->weight != y->weight)
		return x->weight > y->weight ? -1 : 1;
	cmp = memcmp(VARDATA(x->key), VARDATA(y->key), Min(lx, ly));
	return cmp != 0 ? cmp : lx - ly;
}

static ArrayType *
top_items(Summary *s)
{
	Counter   **items;
	Datum	   *values;
	int			n = Min(s->k, s->used);

	if (!n)
		return construct_empty_array(TEXTOID);
	items = palloc_array(Counter *, s->used);
	values = palloc_array(Datum, n);
	for (int i = 0; i < s->used; i++)
		items[i] = &s->items[i];
	qsort(items, s->used, sizeof(Counter *), rank_counter);
	for (int i = 0; i < n; i++)
		values[i] = PointerGetDatum(items[i]->key);
	return construct_array(values, n, TEXTOID, -1, false, TYPALIGN_INT);
}

Datum
vexec_frequent_final(PG_FUNCTION_ARGS)
{
	PG_RETURN_ARRAYTYPE_P(top_items((Summary *) PG_GETARG_POINTER(0)));
}

Datum
vexec_frequent_top_k(PG_FUNCTION_ARGS)
{
	PG_RETURN_ARRAYTYPE_P(top_items(read_summary(NULL, CurrentMemoryContext, PG_GETARG_BYTEA_PP(0))));
}
