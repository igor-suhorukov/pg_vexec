/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Deferred keyed maintenance. Re-evaluate the stored definition for every
 * changed input key, including deleted keys. Other rows keep their TIDs.
 */
#include "postgres.h"

#include "access/table.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "catalog/pg_type_d.h"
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
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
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
							  "WHERE watch=$1 AND kind<>0 ORDER BY kind,bucket LIMIT 10001",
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

static Expr *key_predicate(Relation base, AttrNumber att, ChangedKeys *keys);

static int
remove_old_rows(Relation view, AttrNumber output, ChangedKeys *keys)
{
	Snapshot	snapshot = GetActiveSnapshot();
	TableScanDesc scan = table_beginscan(view, snapshot, 0, NULL, 0);
	TupleTableSlot *slot = table_slot_create(view, NULL);
	Oid			type = TupleDescAttr(RelationGetDescr(view), output - 1)->atttypid;

	const VexecMatviewDestination *d = vexec_matview_destination(view);
	int			skipped = d && d->prune ? d->prune(scan, key_predicate(view, output, keys)) : 0;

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
static Expr *
key_predicate(Relation base, AttrNumber att, ChangedKeys *keys)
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
	if (keys)
		query->jointree->quals = make_and_qual(query->jointree->quals,
										  (Node *) key_predicate(base, att, keys));
	AcquireRewriteLocks(query, true, false);
	rewritten = QueryRewrite(query);
	if (list_length(rewritten) != 1)
		elog(ERROR, "unexpected rewrite during incremental refresh");
	plan = pg_plan_query(linitial_node(Query, rewritten), sql, 0, NULL, NULL);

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

Datum
vexec_matview_refresh_incremental(PG_FUNCTION_ARGS)
{
	Oid			mv = PG_GETARG_OID(0);
	Relation	view;
	Relation	base;
	Query	   *query;
	List	   *sources;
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
	if (list_length(sources) != 1)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("expected an incremental materialized view")));
	base = table_open(linitial_oid(sources), ShareRowExclusiveLock);
	CheckTableNotInUse(view, "refresh incrementally");
	CheckTableNotInUse(base, "refresh incrementally");
	if (!vexec_matview_supported_source(base))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("unsupported incremental source")));

	SPI_connect();
	PushCopiedSnapshot(GetTransactionSnapshot());
	if (SPI_execute_with_args(
			"SELECT r.watch,r.key_attnum,r.output_attnum,"
			" r.source_file=pg_relation_filenode(r.source) AND r.mv_file=pg_relation_filenode(r.mv)"
			" AND t.tgenabled='A' AND t.xmin=r.watch_xmin AND t.ctid=r.watch_tid"
			" AND c.tgenabled='A' AND c.xmin=r.capture_xmin AND c.ctid=r.capture_tid"
			" FROM vexec_matview.registry r JOIN pg_trigger t ON t.oid=r.watch"
			" JOIN pg_trigger c ON c.oid=r.capture WHERE r.mv=$1 AND pg_trigger_depth()=0",
			1, &oidtype, &arg, NULL, true, 0) != SPI_OK_SELECT || SPI_processed != 1)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("expected an incremental registration outside a trigger")));
	row = SPI_tuptable->vals[0];
	desc = SPI_tuptable->tupdesc;
	watch = DatumGetObjectId(SPI_getbinval(row, desc, 1, &isnull));
	key = DatumGetInt16(SPI_getbinval(row, desc, 2, &isnull));
	output = DatumGetInt16(SPI_getbinval(row, desc, 3, &isnull));
	safe = DatumGetBool(SPI_getbinval(row, desc, 4, &isnull));
	if (safe && RelationIsPopulated(view) && vexec_matview_destination_current(view, GetActiveSnapshot()) &&
		read_keys(watch, &keys))
	{
		/* Clear the log transactionally before evaluating the definition.
		 * A failure anywhere below rolls back the deletion too. */
		arg = ObjectIdGetDatum(watch);
		if (SPI_execute_with_args("DELETE FROM vexec_matview.changes WHERE watch=$1",
								  1, &oidtype, &arg, NULL, false, 0) != SPI_OK_DELETE)
			elog(ERROR, "could not remove incremental changes");
		if (keys.count || keys.has_null)
			inserted = vexec_matview_replace_rows(query, base, view, key, output, &keys);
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
	PG_RETURN_INT64(inserted);
}
