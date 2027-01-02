/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * Deferred keyed maintenance. Re-evaluate the stored definition for every
 * changed input key, including deleted keys. Other rows keep their TIDs.
 */
#include "postgres.h"

#include "access/table.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_type_d.h"
#include "funcapi.h"
#include "commands/tablecmds.h"
#include "commands/matview.h"
#include "executor/executor.h"
#include "executor/spi.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parse_oper.h"
#include "rewrite/rewriteHandler.h"
#include "tcop/tcopprot.h"
#include "storage/lmgr.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/portal.h"
#include "utils/queryenvironment.h"
#include "utils/tuplestore.h"
#include "utils/snapmgr.h"

#include "matview.h"

PG_FUNCTION_INFO_V1(vexec_matview_refresh_incremental);

typedef struct InsertReceiver
{
	DestReceiver dest;
	ResultRelInfo result;
	EState	   *estate;
	TupleTableSlot *slot;
	int64		inserted;
} InsertReceiver;

int64
vexec_matview_key(Datum value, Oid type)
{
	switch (type)
	{
		case INT2OID:
			return DatumGetInt16(value);
		case INT4OID:
		case DATEOID:
			return DatumGetInt32(value);
		case INT8OID:
			return DatumGetInt64(value);
		default:
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("incremental key must be a smallint, integer, bigint or date")));
	}
}

/* A key must partition the result. For a grouped definition this is
 * guaranteed by requiring a directly projected grouping column. */
AttrNumber
vexec_matview_range_key(Query *query, Oid source, const char *key, AttrNumber *output)
{
	AttrNumber	att = get_attnum(source, key);
	List	   *columns = query->targetList;

	if (query->hasGroupRTE)
		columns = (List *) flatten_group_exprs(NULL, query, (Node *) columns);
	foreach_ptr(TargetEntry, tle, columns)
	{
		Var		   *v;

		if (tle->resjunk || !IsA(tle->expr, Var))
			continue;
		v = (Var *) tle->expr;
		if (v->varno != 1 || v->varattno != att)
			continue;
		if (query->hasGroupRTE &&
			!list_member(llast_node(RangeTblEntry, query->rtable)->groupexprs, v))
			continue;
		if (v->vartype != INT2OID && v->vartype != INT4OID &&
			v->vartype != INT8OID && v->vartype != DATEOID)
			break;
		*output = tle->resno;
		return att;
	}
	return InvalidAttrNumber;
}

AttrNumber
vexec_matview_key_column(Query *query, Oid source, const char *key, AttrNumber *output)
{
	AttrNumber	att = vexec_matview_range_key(query, source, key, output);

	if (att && get_attgenerated(source, att) == ATTRIBUTE_GENERATED_VIRTUAL)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("incremental keys must be stored columns"),
						errhint("Transition tables do not contain virtual generated values.")));
	if (att)
		return att;
	ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("incremental key must be a projected integer or date column"),
					errhint("For grouped views, choose a grouping key.")));
}

/* SQL orders the distinct non-null values for binary search. */
static bool
read_keys(Oid watch, ChangedKeys *keys)
{
	Oid			type = OIDOID;
	Datum		arg = ObjectIdGetDatum(watch);

	if (SPI_execute_with_args("SELECT DISTINCT kind,bucket FROM vexec_matview.changes "
							  "WHERE watch=$1 AND kind NOT IN (0,3) ORDER BY kind,bucket LIMIT 10001",
							  1, &type, &arg, NULL, true, 0) != SPI_OK_SELECT)
		elog(ERROR, "could not read incremental keys");
	if (SPI_processed > 10000)
		return false;
	keys->values = palloc_array(int64, SPI_processed);
	for (uint64 i = 0; i < SPI_processed; ++i)
	{
		HeapTuple	row = SPI_tuptable->vals[i];
		TupleDesc	desc = SPI_tuptable->tupdesc;
		bool		isnull;
		Datum		value;

		if (DatumGetInt16(SPI_getbinval(row, desc, 1, &isnull)) != MV_KEY)
			return false;
		value = SPI_getbinval(row, desc, 2, &isnull);
		if (isnull)
			keys->has_null = true;
		else
			keys->values[keys->count++] = DatumGetInt64(value);
	}
	return true;
}

static int
compare_key(const void *left, const void *right)
{
	int64		a = *(const int64 *) left;
	int64		b = *(const int64 *) right;

	return (a > b) - (a < b);
}

static bool
key_changed(ChangedKeys *keys, int64 key)
{
	int			lo = 0;
	int			hi = keys->count;

	if (!keys->ends)
		return bsearch(&key, keys->values, keys->count, sizeof(int64), compare_key) != NULL;
	while (lo < hi)
	{
		int			mid = lo + (hi - lo) / 2;

		if (key < keys->values[mid])
			hi = mid;
		else if (key > keys->ends[mid])
			lo = mid + 1;
		else
			return true;
	}
	return false;
}

static Datum key_datum(Oid type, int64 v);
static int64 consume_rows(Relation mv, InsertReceiver *out, Portal p);

/* Let the planner choose between a scan and index probes for heap targets.
 * Fetch bounded batches of TIDs using the same snapshot as the replacement.
 * The stored output column may be an alias or only part of a group key. */
static void
remove_heap_rows(Relation view, AttrNumber output, ChangedKeys *keys)
{
	Form_pg_attribute attr = TupleDescAttr(RelationGetDescr(view), output - 1);
	Oid			type = attr->atttypid;
	Oid			arraytype = get_array_type(type);
	Datum	   *values = palloc_array(Datum, keys->count);
	Datum		arg;
	const char *col = quote_identifier(NameStr(attr->attname));
	char	   *name = quote_qualified_identifier(get_namespace_name(RelationGetNamespace(view)),
												   RelationGetRelationName(view));
	char	   *sql = psprintf("SELECT ctid FROM %s WHERE %s OPERATOR(pg_catalog.=) ANY ($1)%s",
							   name, col, keys->has_null ? psprintf(" OR %s IS NULL", col) : "");
	Portal		portal;

	for (int i = 0; i < keys->count; i++)
		values[i] = key_datum(type, keys->values[i]);
	arg = PointerGetDatum(construct_array(values, keys->count, type, attr->attlen,
										 attr->attbyval, attr->attalign));
	SPI_connect();
	portal = SPI_cursor_open_with_args(NULL, sql, 1, &arraytype, &arg, NULL, true,
									   CURSOR_OPT_NO_SCROLL);
	consume_rows(view, NULL, portal);
	SPI_finish();
}

static int
remove_old_rows(Relation view, AttrNumber output, ChangedKeys *keys)
{
	Snapshot	snapshot = GetActiveSnapshot();
	TableScanDesc scan;
	TupleTableSlot *slot;
	Oid			type;
	const VexecMatviewDestination *d = vexec_matview_destination(view);
	int			skipped;

	if (!keys->ends && view->rd_rel->relam == HEAP_TABLE_AM_OID && view->rd_rel->relhasindex)
	{
		remove_heap_rows(view, output, keys);
		return 0;
	}
	scan = table_beginscan(view, snapshot, 0, NULL, 0);
	slot = table_slot_create(view, NULL);
	type = TupleDescAttr(RelationGetDescr(view), output - 1)->atttypid;
	skipped = d && d->prune ? d->prune(scan, vexec_matview_predicate(view, output, keys)) : 0;

	while (table_scan_getnextslot(scan, ForwardScanDirection, slot))
	{
		bool		isnull;
		Datum		value = slot_getattr(slot, output, &isnull);
		int64		key = isnull ? 0 : vexec_matview_key(value, type);

		CHECK_FOR_INTERRUPTS();
		if (isnull ? keys->has_null : key_changed(keys, key))
			simple_table_tuple_delete(view, &slot->tts_tid, snapshot);
		ExecClearTuple(slot);
	}
	ExecDropSingleTupleTableSlot(slot);
	table_endscan(scan);
	return skipped;
}

static Datum
key_datum(Oid type, int64 v)
{
	return type == INT8OID ? Int64GetDatum(v) :
		type == INT2OID ? Int16GetDatum(v) : Int32GetDatum(v);
}

static Expr *
bound_test(Var *key, Form_pg_attribute attr, int64 value, const char *op)
{
	Const	   *limit = makeConst(attr->atttypid, -1, InvalidOid, attr->attlen,
								  key_datum(attr->atttypid, value), false, attr->attbyval);

	return make_op(NULL, list_make2(makeString("pg_catalog"), makeString(pstrdup(op))),
				   (Node *) copyObject(key), (Node *) limit, NULL, -1);
}

/* Keep the key's native type so PostgreSQL can use a source index. */
Expr *
vexec_matview_predicate(Relation base, AttrNumber att, ChangedKeys *keys)
{
	Form_pg_attribute attr = TupleDescAttr(RelationGetDescr(base), att - 1);
	Oid			type = attr->atttypid;
	Var		   *key = makeVar(1, att, type, attr->atttypmod, InvalidOid, 0);
	Expr	   *test = NULL;

	if (keys->ends && keys->count)
	{
		List	   *ranges = NIL;

		for (int i = 0; i < keys->count; i++)
		{
			Expr	   *lower = bound_test(key, attr, keys->values[i], ">=");
			Expr	   *upper = bound_test(key, attr, keys->ends[i], "<=");

			ranges = lappend(ranges, makeBoolExpr(AND_EXPR, list_make2(lower, upper), -1));
		}
		test = makeBoolExpr(OR_EXPR, ranges, -1);
	}
	else if (keys->count)
	{
		Datum	   *values = palloc_array(Datum, keys->count);
		ArrayType  *array;
		Const	   *constant;

		for (int i = 0; i < keys->count; ++i)
			values[i] = key_datum(type, keys->values[i]);
		array = construct_array(values, keys->count, type, attr->attlen,
								attr->attbyval, attr->attalign);
		constant = makeConst(get_array_type(type), -1, InvalidOid, -1,
							 PointerGetDatum(array), false, false);
		test = make_scalar_array_op(NULL, list_make2(makeString("pg_catalog"), makeString("=")),
									true, (Node *) key, (Node *) constant, -1);
	}
	if (keys->has_null)
	{
		NullTest   *nullkey = makeNode(NullTest);

		nullkey->arg = (Expr *) copyObject(key);
		nullkey->nulltesttype = IS_NULL;
		nullkey->location = -1;
		test = test ? makeBoolExpr(OR_EXPR, list_make2(test, nullkey), -1) : (Expr *) nullkey;
	}
	return test;
}

static bool
insert_row(TupleTableSlot *input, DestReceiver *dest)
{
	InsertReceiver *out = (InsertReceiver *) dest;
	MemoryContext old;

	ResetPerTupleExprContext(out->estate);
	old = MemoryContextSwitchTo(GetPerTupleMemoryContext(out->estate));
	ExecCopySlot(out->slot, input);
	out->slot->tts_tableOid = RelationGetRelid(out->result.ri_RelationDesc);
	simple_table_tuple_insert(out->result.ri_RelationDesc, out->slot);
	if (out->result.ri_NumIndices > 0 &&
		ExecInsertIndexTuples(&out->result, out->estate, 0, out->slot, NIL, NULL) != NIL)
		elog(ERROR, "unexpected deferred index check on materialized view");
	ExecClearTuple(out->slot);
	MemoryContextSwitchTo(old);
	out->inserted++;
	return true;
}

int64
vexec_matview_replace_rows(Query *query, Relation base, Relation view, AttrNumber att,
			 AttrNumber output, ChangedKeys *keys)
{
	Oid			userid;
	int			context;
	int			level;
	List	   *rewritten;
	PlannedStmt *plan;
	QueryDesc  *qd;
	Tuplestorestate *pending = NULL;
	InsertReceiver out = {0};
	const VexecMatviewDestination *target = vexec_matview_destination(view);
	int			skipped = 0;
	bool		overwrite = target && !base;
	const char *sql = overwrite ? "vexec_matview.refresh_destination" : "vexec_matview.refresh_incremental";

	/* Run the stored definition and index expressions as the owner. This
	 * also prevents substituting a view during its own maintenance. */
	GetUserIdAndSecContext(&userid, &context);
	SetUserIdAndSecContext(view->rd_rel->relowner, context | SECURITY_RESTRICTED_OPERATION);
	level = NewGUCNestLevel();
	RestrictSearchPath();
	if (keys && keys->watch && superuser() && view->rd_rel->relam == HEAP_TABLE_AM_OID)
		pending = vexec_matview_merge(query, base, view, att, output, keys->watch);
	if (keys)
		query->jointree->quals = make_and_qual(query->jointree->quals,
										  (Node *) vexec_matview_predicate(base, att, keys));
	AcquireRewriteLocks(query, true, false);
	rewritten = QueryRewrite(query);
	if (list_length(rewritten) != 1)
		elog(ERROR, "unexpected rewrite during incremental refresh");
	plan = pending ? NULL : pg_plan_query(linitial_node(Query, rewritten), sql, 0, NULL, NULL);

	/* Iceberg position deletes and their replacements must use one
	 * command ID so the writer publishes exactly one snapshot. */
	if (target && !overwrite)
		target->begin(view, false, false);
	if (keys)
		skipped = remove_old_rows(view, output, keys);
	else if (!overwrite)
		pending = vexec_matview_delta(view, plan, sql);
	if (!target || overwrite)
	{
		CommandCounterIncrement();
		UpdateActiveSnapshotCommandId();
	}
	if (overwrite)
		target->begin(view, true, false);
	out.dest = *None_Receiver;
	out.dest.receiveSlot = insert_row;
	out.dest.mydest = DestTransientRel;
	out.estate = CreateExecutorState();
	out.slot = table_slot_create(view, NULL);
	InitResultRelInfo(&out.result, view, 1, NULL, 0);
	ExecOpenIndices(&out.result, false);
	if (pending)
	{
		TupleTableSlot *slot = MakeSingleTupleTableSlot(RelationGetDescr(view), &TTSOpsMinimalTuple);

		while (tuplestore_gettupleslot(pending, true, false, slot))
		{
			CHECK_FOR_INTERRUPTS();
			insert_row(slot, &out.dest);
		}
		ExecDropSingleTupleTableSlot(slot);
		tuplestore_end(pending);
		table_finish_bulk_insert(view, 0);
	}
	else
	{
		qd = CreateQueryDesc(plan, sql, GetActiveSnapshot(), InvalidSnapshot,
							 &out.dest, NULL, NULL, 0);
		ExecutorStart(qd, 0);
		ExecutorRun(qd, ForwardScanDirection, 0);
		table_finish_bulk_insert(view, 0);
		ExecutorFinish(qd);
		ExecutorEnd(qd);
		FreeQueryDesc(qd);
	}
	if (target)
		target->finish(view);
	ExecCloseIndices(&out.result);
	ExecDropSingleTupleTableSlot(out.slot);
	FreeExecutorState(out.estate);
	AtEOXact_GUC(false, level);
	SetUserIdAndSecContext(userid, context);
	if (target)
		vexec_matview_record_destination(view, target, skipped);
	return out.inserted;
}

int64
vexec_matview_rebuild(Relation view, Query *query)
{
	int64		rows;

	CheckTableNotInUse(view, "refresh destination");
	rows = vexec_matview_replace_rows(query, NULL, view, 0, 0, NULL);
	CommandCounterIncrement();
	if (!RelationIsPopulated(view))
		SetMatViewPopulatedState(view, true);
	UpdateActiveSnapshotCommandId();
	return rows;
}

int64
vexec_matview_apply(Oid mv, bool immediate)
{
	Relation	view;
	Relation	base = NULL;
	Query	   *query;
	List	   *sources;
	List	   *locked;
	Oid			oidtype = OIDOID;
	Datum		arg = ObjectIdGetDatum(mv);
	HeapTuple	row;
	TupleDesc	desc;
	bool		isnull;
	bool		safe;
	Oid			watch;
	AttrNumber	key;
	AttrNumber	output;
	ChangedKeys keys = {0};
	int64		inserted = 0;
	bool		batch;

	if (!superuser())
		ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						errmsg("only a superuser can refresh incrementally")));
	if (IsolationUsesXactSnapshot() || InSecurityRestrictedOperation())
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("refresh incrementally at READ COMMITTED isolation outside restricted operations")));

	/* Drain writers before choosing the snapshot. Ordinary readers can
	 * continue to see the previous generation through MVCC. */
	view = table_open(mv, ExclusiveLock);
	query = vexec_matview_definition(view);
	sources = query ? vexec_matview_sources(query) : NIL;
	if (!sources || list_member_oid(list_copy_tail(sources, 1), linitial_oid(sources)))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("expected an incremental materialized view")));
	CheckTableNotInUse(view, "refresh incrementally");
	/* Every result row belongs to the projected key of the first input.
	 * Changes to any other input may affect arbitrary keys. Lock the
	 * entire join in stable order before checking their write barriers. */
	locked = list_union_oid(NIL, sources);
	list_sort(locked, list_oid_cmp);
	foreach_oid(source, locked)
	{
		Relation	input = table_open(source, immediate ? AccessShareLock : ShareRowExclusiveLock);

		if (!immediate)
			CheckTableNotInUse(input, "refresh incrementally");
		if (!vexec_matview_supported_source(input))
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("unsupported incremental source")));
		if (source == linitial_oid(sources))
			base = input;
		else
			table_close(input, NoLock);
	}

	SPI_connect();
	PushCopiedSnapshot(GetTransactionSnapshot());
	if (SPI_execute_with_args(
			"SELECT r.watch,r.key_attnum,r.output_attnum,"
			" r.source_file=pg_relation_filenode(r.source) AND r.mv_file=pg_relation_filenode(r.mv)"
			" AND t.tgenabled='A' AND t.xmin=r.watch_xmin AND t.ctid=r.watch_tid"
			" AND c.tgenabled='A' AND c.xmin=r.capture_xmin AND c.ctid=r.capture_tid"
			" FROM vexec_matview.registry r JOIN pg_trigger t ON t.oid=r.watch"
			" JOIN pg_trigger c ON c.oid=r.capture WHERE r.mv=$1",
			1, &oidtype, &arg, NULL, true, 0) != SPI_OK_SELECT || SPI_processed != 1)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("expected an incremental registration outside a trigger")));
	row = SPI_tuptable->vals[0];
	desc = SPI_tuptable->tupdesc;
	watch = DatumGetObjectId(SPI_getbinval(row, desc, 1, &isnull));
	key = DatumGetInt16(SPI_getbinval(row, desc, 2, &isnull));
	output = DatumGetInt16(SPI_getbinval(row, desc, 3, &isnull));
	safe = DatumGetBool(SPI_getbinval(row, desc, 4, &isnull)) &&
		get_attgenerated(RelationGetRelid(base), key) != ATTRIBUTE_GENERATED_VIRTUAL;
	batch = get_attnum(vexec_matview_catalog("registry"), "capture_insert") != InvalidAttrNumber;
	if (safe && batch)
	{
		if (SPI_execute_with_args(
				"SELECT r.capture_insert IS NULL OR ("
				" i.tgenabled='A' AND i.xmin=r.insert_xmin AND i.ctid=r.insert_tid"
				" AND d.tgenabled='A' AND d.xmin=r.delete_xmin AND d.ctid=r.delete_tid)"
				" FROM vexec_matview.registry r LEFT JOIN pg_trigger i ON i.oid=r.capture_insert"
				" LEFT JOIN pg_trigger d ON d.oid=r.capture_delete WHERE r.mv=$1 AND r.capture IS NOT NULL",
				1, &oidtype, &arg, NULL, true, 0) != SPI_OK_SELECT || SPI_processed != 1)
			elog(ERROR, "could not check statement tracking");
		safe = DatumGetBool(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull)) && !isnull;
	}
	if (immediate)
	{
		Datum		id = ObjectIdGetDatum(watch);

		/* MERGE, ON CONFLICT and nested statements can have several
		 * transition sets. Publish only after the final set is captured. */
		if (SPI_execute_with_args(
				"SELECT FROM vexec_matview.changes WHERE watch=$1 HAVING"
				" count(*) FILTER (WHERE kind IN (0,2)) <> count(*) FILTER (WHERE kind=3)",
				1, &oidtype, &id, NULL, true, 1) != SPI_OK_SELECT)
			elog(ERROR, "could not check completed captures");
		if (SPI_processed || !RelationIsPopulated(view))
		{
			table_close(base, NoLock);
			table_close(view, NoLock);
			PopActiveSnapshot();
			SPI_finish();
			return 0;
		}
	}
	if (safe && list_length(sources) > 1)
	{
		List	   *dimensions = list_copy_tail(sources, 1);

		safe = vexec_matview_candidates(dimensions, mv, GetActiveSnapshot(), NULL) != NIL;
		if (safe)
			UnlockRelationOid(mv, AccessShareLock);
	}
	safe = safe && RelationIsPopulated(view) && vexec_matview_destination_current(view, GetActiveSnapshot()) &&
		read_keys(watch, &keys);
	if (safe || immediate)
	{
		/* Aggregate maintenance reads the log under the refresh snapshot.
		 * Both publication and log removal roll back on a failed write. */
		if (get_attnum(vexec_matview_catalog("changes"), "row_delta"))
			keys.watch = watch;
		if (!safe)
			inserted = vexec_matview_replace_rows(query, base, view, 0, 0, NULL);
		else if (keys.count || keys.has_null)
			inserted = vexec_matview_replace_rows(query, base, view, key, output, &keys);
		/* Version the registry row in the publishing transaction so a
		 * concurrent native refresh can reject an obsolete snapshot. */
		if (SPI_execute_with_args("UPDATE vexec_matview.registry SET "
								  "source_file=pg_relation_filenode(source), mv_file=pg_relation_filenode(mv) "
								  "WHERE mv=$1", 1, &oidtype, &arg, NULL, false, 0) != SPI_OK_UPDATE)
			elog(ERROR, "could not publish incremental generation");
		arg = ObjectIdGetDatum(watch);
		if (SPI_execute_with_args("DELETE FROM vexec_matview.changes WHERE watch=$1",
								  1, &oidtype, &arg, NULL, false, 0) != SPI_OK_DELETE)
			elog(ERROR, "could not remove incremental changes");
		table_close(base, NoLock);
		table_close(view, NoLock);
	}
	else
	{
		char	   *name = quote_qualified_identifier(get_namespace_name(RelationGetNamespace(view)),
													RelationGetRelationName(view));

		bool		destination = vexec_matview_destination(view) != NULL;

		/* Native refresh also resets the statement barrier via the DDL hook. */
		table_close(base, NoLock);
		table_close(view, NoLock);
		if (destination)
			vexec_matview_refresh_target(mv, false);
		else if (SPI_execute(psprintf("REFRESH MATERIALIZED VIEW %s", name), false, 0) != SPI_OK_UTILITY)
			elog(ERROR, "could not perform full refresh");
		inserted = -1;
	}
	PopActiveSnapshot();
	SPI_finish();
	return inserted;
}

Datum
vexec_matview_refresh_incremental(PG_FUNCTION_ARGS)
{
	if (DatumGetInt32(pg_trigger_depth(NULL)) != 0)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("expected an incremental registration outside a trigger")));
	PG_RETURN_INT64(vexec_matview_apply(PG_GETARG_OID(0), false));
}

/* A change provider supplies complete new groups as a relation, never
 * executable SQL. Select the same hash buckets on both sides. A collision
 * replaces more rows, without changing grouping or duplicate semantics. */
static char *
group_scan(Relation rel, bool old, Datum *columns, int count, bool cursor)
{
	StringInfoData sql;
	char	   *name = quote_qualified_identifier(get_namespace_name(RelationGetNamespace(rel)),
											   RelationGetRelationName(rel));

	initStringInfo(&sql);
	appendStringInfo(&sql, "SELECT %s FROM %s WHERE ", old ? "ctid" : "*", name);
	if (count)
	{
		appendStringInfoString(&sql, "pg_catalog.hash_record_extended(ROW(");
		for (int i = 0; i < count; i++)
		{
			const char *key = TextDatumGetCString(columns[i]);

			if (strlen(key) >= NAMEDATALEN || get_attnum(RelationGetRelid(rel), key) <= 0)
				elog(ERROR, "invalid materialized grouping column");
			appendStringInfo(&sql, "%s%s", i ? "," : "", quote_identifier(key));
		}
		appendStringInfoString(&sql, "),0)");
	}
	else
		appendStringInfoString(&sql, "0::bigint");
	appendStringInfoString(&sql, cursor ?
						   " IN (SELECT bucket FROM vx_changed_buckets)" : " = ANY ($1)");
	return sql.data;
}

static int64
apply_groups(Relation mv, InsertReceiver *out, const char *scan, ArrayType *dirty)
{
	Oid			type = INT8ARRAYOID;
	Datum		arg = PointerGetDatum(dirty);
	Portal		p = SPI_cursor_open_with_args(NULL, scan, dirty ? 1 : 0, &type, &arg,
											   NULL, false, CURSOR_OPT_NO_SCROLL);

	return consume_rows(mv, out, p);
}

static int64
consume_rows(Relation mv, InsertReceiver *out, Portal p)
{
	TupleTableSlot *input = out ? MakeSingleTupleTableSlot(RelationGetDescr(mv), &TTSOpsHeapTuple) : NULL;
	int64		rows = 0;

	/* Never keep a relation-sized array of old TIDs or new tuples. */
	for (;;)
	{
		SPITupleTable *batch;
		uint64		n;

		CHECK_FOR_INTERRUPTS();
		SPI_cursor_fetch(p, true, 256);
		n = SPI_processed;
		batch = SPI_tuptable;
		for (uint64 i = 0; i < n; i++)
		{
			HeapTuple	row = batch->vals[i];

			if (out)
			{
				ExecStoreHeapTuple(row, input, false);
				insert_row(input, &out->dest);
				ExecClearTuple(input);
			}
			else
			{
				bool		isnull;
				Datum		tid = SPI_getbinval(row, batch->tupdesc, 1, &isnull);

				if (isnull || TupleDescAttr(batch->tupdesc, 0)->atttypid != TIDOID)
					elog(ERROR, "missing materialized row identity");
				simple_table_tuple_delete(mv, (ItemPointer) DatumGetPointer(tid), GetActiveSnapshot());
			}
			rows++;
		}
		SPI_freetuptable(batch);
		if (!n)
			break;
	}
	SPI_cursor_close(p);
	if (input)
		ExecDropSingleTupleTableSlot(input);
	return rows;
}

/* Consume the cursor once, including when its query contains volatile
 * expressions. The two scans must see exactly the same bucket set. An
 * ephemeral named relation gives the planner the actual row count and
 * can spill at work_mem without creating a temporary table in a 2PC
 * transaction. Never interpolate the caller's cursor name into SQL. */
static Tuplestorestate *
register_buckets(const char *cursor, EphemeralNamedRelation buckets)
{
	Portal		input = SPI_cursor_find(cursor);
	Tuplestorestate *store;

	if (!PortalIsValid(input) || input->status != PORTAL_READY || !input->tupDesc ||
		input->tupDesc->natts != 1 || TupleDescAttr(input->tupDesc, 0)->atttypid != INT8OID)
		ereport(ERROR, (errcode(ERRCODE_INVALID_CURSOR_STATE),
						errmsg("expected an open cursor with one bigint column")));
	store = tuplestore_begin_heap(true, false, work_mem);
	buckets->md.name = "vx_changed_buckets";
	buckets->md.enrtype = ENR_NAMED_TUPLESTORE;
	buckets->md.tupdesc = CreateTemplateTupleDesc(1);
	TupleDescInitEntry(buckets->md.tupdesc, 1, "bucket", INT8OID, -1, 0);
	TupleDescFinalize(buckets->md.tupdesc);
	buckets->reldata = store;
	for (;;)
	{
		SPITupleTable *batch;
		uint64		n;

		CHECK_FOR_INTERRUPTS();
		SPI_cursor_fetch(input, true, 1024);
		n = SPI_processed;
		batch = SPI_tuptable;
		for (uint64 i = 0; i < n; i++)
		{
			if (heap_attisnull(batch->vals[i], 1, batch->tupdesc))
				ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
								errmsg("materialized group hash cannot be null")));
			tuplestore_puttuple(store, batch->vals[i]);
		}
		SPI_freetuptable(batch);
		buckets->md.enrtuples += n;
		if (!n)
			break;
	}
	if (SPI_register_relation(buckets) != SPI_OK_REL_REGISTER)
		elog(ERROR, "could not register materialized group hashes");
	return store;
}

static Datum
replace_groups(FunctionCallInfo fcinfo, bool cursor)
{
	Oid			dest = PG_GETARG_OID(0);
	Oid			src = PG_GETARG_OID(1);
	ArrayType  *keys = PG_GETARG_ARRAYTYPE_P(2);
	ArrayType  *dirty = cursor ? NULL : PG_GETARG_ARRAYTYPE_P(3);
	EphemeralNamedRelationData buckets = {0};
	Tuplestorestate *store = NULL;
	Relation	mv,
				replacement;
	Datum	   *columns;
	int			n;
	InsertReceiver out = {0};
	char	   *old,
			   *fresh;
	TupleDesc	desc;
	Datum		counts[2];
	bool		nulls[2] = {false, false};
	Oid			userid;
	int			context;
	int			level;

	if (!superuser() || InSecurityRestrictedOperation())
		ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						errmsg("materialized group replacement requires a trusted administrator")));
	if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE ||
		ARR_NDIM(keys) > 1 || array_contains_nulls(keys) || dest == src ||
		(dirty && (ARR_NDIM(dirty) > 1 || array_contains_nulls(dirty))))
		elog(ERROR, "invalid materialized group replacement");
	mv = table_open(dest, ShareRowExclusiveLock);
	replacement = table_open(src, AccessShareLock);
	if (mv->rd_rel->relkind != RELKIND_MATVIEW || mv->rd_rel->relam != HEAP_TABLE_AM_OID ||
		!RelationIsPopulated(mv) || mv->rd_rel->relowner != GetUserId() ||
		replacement->rd_rel->relowner != GetUserId() ||
		(replacement->rd_rel->relkind != RELKIND_VIEW && replacement->rd_rel->relkind != RELKIND_RELATION) ||
		RelationGetDescr(mv)->natts != RelationGetDescr(replacement)->natts)
		elog(ERROR, "expected an owned, populated heap materialized view and a compatible source");
	for (int i = 0; i < RelationGetDescr(mv)->natts; i++)
	{
		Form_pg_attribute a = TupleDescAttr(RelationGetDescr(mv), i);
		Form_pg_attribute b = TupleDescAttr(RelationGetDescr(replacement), i);

		if (a->attisdropped || b->attisdropped || a->atttypid != b->atttypid ||
			a->atttypmod != b->atttypmod || a->attcollation != b->attcollation ||
			strcmp(NameStr(a->attname), NameStr(b->attname)))
			elog(ERROR, "materialized replacement column %d does not match", i + 1);
	}
	deconstruct_array(keys, TEXTOID, -1, false, TYPALIGN_INT, &columns, NULL, &n);
	old = group_scan(mv, true, columns, n, cursor);
	fresh = group_scan(replacement, false, columns, n, cursor);

	GetUserIdAndSecContext(&userid, &context);
	SetUserIdAndSecContext(userid, context | SECURITY_RESTRICTED_OPERATION);
	level = NewGUCNestLevel();
	RestrictSearchPath();
	/* A trigger or SPI caller can have a registered active snapshot.
	 * Never advance that caller's command ID in place. */
	PushCopiedSnapshot(GetTransactionSnapshot());
	SPI_connect();
	if (cursor)
		store = register_buckets(TextDatumGetCString(PG_GETARG_DATUM(3)), &buckets);
	counts[0] = Int64GetDatum(apply_groups(mv, NULL, old, dirty));
	CommandCounterIncrement();
	UpdateActiveSnapshotCommandId();
	out.estate = CreateExecutorState();
	out.slot = table_slot_create(mv, NULL);
	InitResultRelInfo(&out.result, mv, 1, NULL, 0);
	ExecOpenIndices(&out.result, false);
	counts[1] = Int64GetDatum(apply_groups(mv, &out, fresh, dirty));
	table_finish_bulk_insert(mv, 0);
	ExecCloseIndices(&out.result);
	ExecDropSingleTupleTableSlot(out.slot);
	FreeExecutorState(out.estate);
	if (store)
	{
		if (SPI_unregister_relation(buckets.md.name) != SPI_OK_REL_UNREGISTER)
			elog(ERROR, "could not unregister materialized group hashes");
		tuplestore_end(store);
	}
	SPI_finish();
	CommandCounterIncrement();
	PopActiveSnapshot();
	AtEOXact_GUC(false, level);
	SetUserIdAndSecContext(userid, context);
	table_close(replacement, NoLock);
	table_close(mv, NoLock);
	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(desc, counts, nulls)));
}

PG_FUNCTION_INFO_V1(vexec_matview_replace_groups);
Datum
vexec_matview_replace_groups(PG_FUNCTION_ARGS)
{
	return replace_groups(fcinfo, false);
}

PG_FUNCTION_INFO_V1(vexec_matview_replace_group_set);
Datum
vexec_matview_replace_group_set(PG_FUNCTION_ARGS)
{
	return replace_groups(fcinfo, true);
}
