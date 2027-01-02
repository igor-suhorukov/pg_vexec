/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include <math.h>

#include "access/table.h"
#include "catalog/dependency.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "commands/extension.h"
#include "executor/spi.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/syscache.h"

#include "cluster.h"

PG_MODULE_MAGIC;

/* Use SQL casts owned by the installed pgvector, independent of search_path,
 * its binary layout, or whether it was installed before vexec_cluster. */
const char *
embedding_cast(Oid type)
{
	Oid			ext;
	char	   *schema;

	switch (type)
	{
		case INT2ARRAYOID:
		case INT4ARRAYOID:
		case INT8ARRAYOID:
		case FLOAT4ARRAYOID:
		case FLOAT8ARRAYOID:
		case NUMERICARRAYOID:
			return "::pg_catalog.float8[]";
	}

	ext = get_extension_oid("vector", true);
	if (OidIsValid(ext) && getExtensionOfObject(TypeRelationId, type) == ext)
	{
		Oid			nsp = get_extension_schema(ext);

		if (type == GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid,
									CStringGetDatum("vector"), ObjectIdGetDatum(nsp)) ||
			type == GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid,
									CStringGetDatum("halfvec"), ObjectIdGetDatum(nsp)))
			return "::pg_catalog.float4[]::pg_catalog.float8[]";
		if (type == GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid,
									CStringGetDatum("sparsevec"), ObjectIdGetDatum(nsp)))
		{
			schema = get_namespace_name(nsp);
			return psprintf("::%s::pg_catalog.float4[]::pg_catalog.float8[]",
							quote_qualified_identifier(schema, "vector"));
		}
	}
	ereport(ERROR,
			(errcode(ERRCODE_DATATYPE_MISMATCH),
			 errmsg("unsupported embedding type %s", format_type_be(type)),
			 errhint("Use a numeric array or a vector, halfvec or sparsevec column from pgvector.")));
}

Source
vector_source(Oid relid, const char *id, const char *embedding)
{
	Relation	rel = table_open(relid, AccessShareLock);
	Oid			am = rel->rd_rel->relam;
	Oid			idtype = get_atttype(relid, get_attnum(relid, id));
	Oid			type = get_atttype(relid, get_attnum(relid, embedding));
	Source		src = {0};

	if (!OidIsValid(idtype) || !OidIsValid(type))
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_COLUMN),
						errmsg("missing column \"%s\"", !OidIsValid(idtype) ? id : embedding)));
	if (idtype != INT2OID && idtype != INT4OID && idtype != INT8OID)
		ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
						errmsg("expected a smallint, integer or bigint id")));
	if (OidIsValid(am) && strcmp(get_am_name(am), "lance") == 0)
	{
		Oid			ext = get_extension_oid("lance_tam", true);

		if (!OidIsValid(ext) || getExtensionOfObject(AccessMethodRelationId, am) != ext)
			ereport(ERROR, (errmsg("the lance access method requires lance_tam")));
	}

	src.relid = relid;
	src.qualified = quote_qualified_identifier(get_namespace_name(RelationGetNamespace(rel)),
											  RelationGetRelationName(rel));
	src.id = id;
	src.embedding = embedding;
	src.cast = embedding_cast(type);
	src.sql = psprintf("SELECT %s::pg_catalog.int8, %s%s FROM %s",
					   quote_identifier(id), quote_identifier(embedding),
					   src.cast, src.qualified);
	table_close(rel, NoLock);
	return src;
}

/* Invoke the visitor in the caller's context. All input tuples and detoasted
 * values are released in batches, including during a worker pass. */
void
scan_vectors(const Source *source, bool ordered, VisitPoint visit, void *state)
{
	MemoryContext caller = CurrentMemoryContext;
	const char *sql = ordered ? psprintf("%s ORDER BY 1", source->sql) : source->sql;
	Portal		portal;
	int			dim = 0;

	SPI_connect();
	if (source->cursor)
	{
		/* The provider opens a fresh cursor under the mapped user's
		 * privileges. Validate even when invoked directly from SQL. */
		portal = SPI_cursor_find(source->cursor);
		if (!portal || !portal->visible || portal->status != PORTAL_READY ||
			!portal->tupDesc || portal->tupDesc->natts != 3 ||
			TupleDescAttr(portal->tupDesc, 0)->atttypid != INT8OID ||
			TupleDescAttr(portal->tupDesc, 1)->atttypid != FLOAT8ARRAYOID ||
			TupleDescAttr(portal->tupDesc, 2)->atttypid != INT4OID)
			ereport(ERROR, (errmsg("expected an open cursor returning bigint, float8[], integer")));
	}
	else
		portal = SPI_cursor_open_with_args(NULL, sql, 0, NULL, NULL, NULL, true, 0);
	for (;;)
	{
		SPI_cursor_fetch(portal, true, 256);
		if (!SPI_processed)
			break;
		for (uint64 i = 0; i < SPI_processed; i++)
		{
			HeapTuple	t = SPI_tuptable->vals[i];
			TupleDesc	desc = SPI_tuptable->tupdesc;
			bool		idnull, vecnull, keynull = false;
			Datum		id = SPI_getbinval(t, desc, 1, &idnull);
			Datum		vec = SPI_getbinval(t, desc, 2, &vecnull);
			int32		partition = desc->natts == 3 ?
				DatumGetInt32(SPI_getbinval(t, desc, 3, &keynull)) : 0;
			ArrayType  *array;
			double	   *point;
			MemoryContext old;

			if (vecnull)
				continue;
			if (keynull)
				ereport(ERROR, (errmsg("NULL partition key for a non-NULL embedding")));
			if (idnull && !source->null_id_is_noise)
				ereport(ERROR, (errmsg("NULL id for a non-NULL embedding")));
			array = DatumGetArrayTypeP(vec);
			if (ARR_NDIM(array) != 1 || ARR_ELEMTYPE(array) != FLOAT8OID ||
				array_contains_nulls(array))
				ereport(ERROR, (errmsg("expected a nonempty one-dimensional vector without NULL elements")));
			if (dim && dim != ARR_DIMS(array)[0])
				ereport(ERROR, (errmsg("inconsistent vector dimensions")));
			dim = ARR_DIMS(array)[0];
			point = (double *) ARR_DATA_PTR(array);
			for (int j = 0; j < dim; j++)
				if (!isfinite(point[j]))
					ereport(ERROR, (errmsg("vector coordinates must be finite")));
			old = MemoryContextSwitchTo(caller);
			visit(state, partition, idnull ? -1 : DatumGetInt64(id), dim, point);
			MemoryContextSwitchTo(old);
			if (array != (ArrayType *) DatumGetPointer(vec))
				pfree(array);
		}
		SPI_freetuptable(SPI_tuptable);
		CHECK_FOR_INTERRUPTS();
	}
	SPI_cursor_close(portal);
	SPI_finish();
}
