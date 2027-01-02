/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include "access/table.h"
#include "common/int.h"
#include "miscadmin.h"
#include "catalog/pg_type_d.h"
#include "commands/extension.h"
#include "executor/spi.h"
#include "funcapi.h"
#include "parser/parse_oper.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/float.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/tuplestore.h"
#include "vexec_resource.h"

typedef struct Neighbor
{
	double distance;
	int64 id;
} Neighbor;

static int
neighbor_cmp(const void *lhs, const void *rhs)
{
	const Neighbor *a = lhs;
	const Neighbor *b = rhs;
	int d = float8_cmp_internal(a->distance, b->distance);

	return d ? d : pg_cmp_s64(a->id, b->id);
}

/* The worst retained row sits at the root. Ties follow the SQL id order. */
static void
offer(Neighbor *heap, int n, int k, Neighbor item)
{
	int i;

	if (n < k)
	{
		i = n;
		while (i > 0 && neighbor_cmp(&item, &heap[(i-1)/2]) > 0)
		{
			heap[i] = heap[(i-1)/2];
			i = (i-1)/2;
		}
	}
	else
	{
		if (neighbor_cmp(&item, &heap[0]) >= 0)
			return;
		i = 0;
		while (i < n/2)
		{
			int child = 2*i + 1;

			if (child+1 < n && neighbor_cmp(&heap[child+1], &heap[child]) > 0)
				child++;
			if (neighbor_cmp(&item, &heap[child]) >= 0)
				break;
			heap[i] = heap[child];
			i = child;
		}
	}
	heap[i] = item;
}

PG_FUNCTION_INFO_V1(vexec_pgvector_batch_topk);
Datum
vexec_pgvector_batch_topk(PG_FUNCTION_ARGS)
{
	Oid relid = PG_GETARG_OID(0);
	const char *idname = NameStr(*PG_GETARG_NAME(1));
	const char *vecname = NameStr(*PG_GETARG_NAME(2));
	ArrayType *array = PG_GETARG_ARRAYTYPE_P(3);
	Oid typid = ARR_ELEMTYPE(array);
	int k = PG_GETARG_INT32(4);
	Relation rel;
	Oid idtype;
	int nq, used = 0;
	Datum *queries;
	bool *nulls;
	int16 len;
	bool byval;
	char align;
	FmgrInfo distance;
	char *sql, *schema;
	Neighbor *heaps;
	Portal portal;
	MemoryContext scratch;
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;

	InitMaterializedSRF(fcinfo, 0);
	if (ARR_NDIM(array) > 1 || k < 1)
		ereport(ERROR, (errmsg("expected a one-dimensional query array and positive k")));
	get_typlenbyvalalign(typid, &len, &byval, &align);
	deconstruct_array(array, typid, len, byval, align, &queries, &nulls, &nq);
	if (!nq)
		PG_RETURN_NULL();
	for (int q = 0; q < nq; q++)
		if (nulls[q])
			ereport(ERROR, (errmsg("NULL query vector at position %d", q+1)));
	if ((Size) k > MaxAllocSize / sizeof(Neighbor) / nq)
		ereport(ERROR, (errmsg("batch top-k heaps exceed PostgreSQL allocation limit")));
	heaps = vexec_buffer_alloc(CurrentMemoryContext, sizeof(Neighbor) * (Size) k * nq,
								0, 0, VEXEC_BUFFER_ML);
	schema = get_namespace_name(get_extension_schema(get_extension_oid("vector", false)));
	fmgr_info(get_opcode(LookupOperName(NULL, list_make2(makeString(schema), makeString("<->")),
										typid, typid, false, -1)), &distance);
	rel = table_open(relid, AccessShareLock);
	idtype = get_atttype(relid, get_attnum(relid, idname));
	if ((idtype != INT2OID && idtype != INT4OID && idtype != INT8OID) ||
		get_atttype(relid, get_attnum(relid, vecname)) != typid)
		ereport(ERROR, (errmsg("expected an integer id and an embedding of the query vector type")));
	sql = psprintf("SELECT %s::pg_catalog.int8, %s FROM %s",
				   quote_identifier(idname), quote_identifier(vecname),
				   quote_qualified_identifier(get_namespace_name(RelationGetNamespace(rel)),
											  RelationGetRelationName(rel)));
	table_close(rel, NoLock);
	scratch = AllocSetContextCreate(CurrentMemoryContext, "batch top-k distances", ALLOCSET_SMALL_SIZES);
	SPI_connect();
	portal = SPI_cursor_open_with_args(NULL, sql, 0, NULL, NULL, NULL, true, 0);
	for (;;)
	{
		SPI_cursor_fetch(portal, true, 256);
		if (!SPI_processed)
			break;
		for (uint64 i = 0; i < SPI_processed; i++)
		{
			bool idnull, vecnull;
			HeapTuple t = SPI_tuptable->vals[i];
			TupleDesc desc = SPI_tuptable->tupdesc;
			Datum id = SPI_getbinval(t, desc, 1, &idnull);
			Datum vec = SPI_getbinval(t, desc, 2, &vecnull);
			MemoryContext old;

			if (idnull || vecnull)
				continue;
			old = MemoryContextSwitchTo(scratch);
			vec = PointerGetDatum(PG_DETOAST_DATUM(vec));
			for (int q = 0; q < nq; q++)
			{
				Neighbor hit;

				hit.id = DatumGetInt64(id);
				hit.distance = DatumGetFloat8(FunctionCall2(&distance, vec, queries[q]));
				offer(heaps + (Size) q * k, used, k, hit);
			}
			MemoryContextSwitchTo(old);
			MemoryContextReset(scratch);
			if (used < k)
				used++;
		}
		SPI_freetuptable(SPI_tuptable);
		CHECK_FOR_INTERRUPTS();
	}
	SPI_cursor_close(portal);
	SPI_finish();
	MemoryContextDelete(scratch);
	for (int q = 0; q < nq; q++)
	{
		Neighbor *rows = heaps + (Size) q * k;
		bool outnulls[3] = {false, false, false};

		qsort(rows, used, sizeof(*rows), neighbor_cmp);
		for (int i = 0; i < used; i++)
		{
			Datum out[3] = {Int32GetDatum(ARR_LBOUND(array)[0] + q), Int64GetDatum(rows[i].id),
							Float8GetDatum(rows[i].distance)};

			tuplestore_putvalues(rs->setResult, rs->setDesc, out, outnulls);
		}
	}
	PG_RETURN_NULL();
}
