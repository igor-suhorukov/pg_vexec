/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * The registry and its write barriers live in the database, so even a
 * backend that never enables the planner hook participates in freshness.
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/reloptions.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/dependency.h"
#include "catalog/index.h"
#include "catalog/indexing.h"
#include "catalog/namespace.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_extension_d.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_type_d.h"
#include "catalog/pg_trigger.h"
#include "commands/defrem.h"
#include "commands/event_trigger.h"
#include "commands/extension.h"
#include "commands/matview.h"
#include "commands/trigger.h"
#include "executor/spi.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "storage/lmgr.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/typcache.h"
#include "utils/lsyscache.h"
#include "utils/guc.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"

#include "matview.h"

PG_FUNCTION_INFO_V1(vexec_matview_register);
PG_FUNCTION_INFO_V1(vexec_matview_register_immediate);
PG_FUNCTION_INFO_V1(vexec_matview_unregister);
PG_FUNCTION_INFO_V1(vexec_matview_invalidate);
PG_FUNCTION_INFO_V1(vexec_matview_refreshed);

/*
 * Only trust objects belonging to this extension. The library can be
 * preloaded in a database where the extension has never been created.
 */
Oid
vexec_matview_catalog(const char *name)
{
	Oid			nsp = get_namespace_oid("vexec_matview", true);
	Oid			oid = OidIsValid(nsp) ? get_relname_relid(name, nsp) : InvalidOid;
	Oid			ext = get_extension_oid("vexec_matview", true);

	if (!OidIsValid(oid) || !OidIsValid(ext) ||
		getExtensionOfObject(RelationRelationId, oid) != ext)
		return InvalidOid;
	return oid;
}

bool
vexec_matview_managed_storage(Relation rel)
{
	Form_pg_class form = rel->rd_rel;
	Oid			id = RelationGetRelid(rel);
	HeapTuple	tuple;
	Datum		options;
	bool		isnull;
	bool		managed = true;

	if (!OidIsValid(form->relam))
		return false;
	if (form->relam == HEAP_TABLE_AM_OID ||
		form->relam == get_table_am_oid("vexec_duckdb", true))
		return true;
	if (form->relkind == RELKIND_MATVIEW && vexec_matview_destination(rel))
		return true;
	if (form->relam != get_table_am_oid("vexec_parquet", true))
		return false;

	/*
	 * Only a PostgreSQL-managed Parquet table has a complete DML history.
	 * External files and Iceberg snapshots can change outside PostgreSQL.
	 */
	tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(id));
	options = SysCacheGetAttr(RELOID, tuple, Anum_pg_class_reloptions, &isnull);
	if (!isnull)
	{
		foreach_ptr(DefElem, d, untransformRelOptions(options))
		{
			if (strcmp(d->defname, "location") == 0 ||
				strncmp(d->defname, "iceberg_", 8) == 0 ||
				strncmp(d->defname, "lakekeeper_", 11) == 0 ||
				strncmp(d->defname, "lakefs_", 7) == 0)
				managed = false;
		}
	}
	ReleaseSysCache(tuple);
	return managed;
}

bool
vexec_matview_supported_source(Relation rel)
{
	Form_pg_class form = rel->rd_rel;
	Oid			id = RelationGetRelid(rel);

	return form->relkind == RELKIND_RELATION &&
		form->relpersistence == RELPERSISTENCE_PERMANENT &&
		!form->relrowsecurity && !form->relispartition && !form->relhassubclass &&
		!IsCatalogRelationOid(id) && !has_superclass(id) &&
		RelationGetNamespace(rel) != get_namespace_oid("vexec_matview", true) &&
		vexec_matview_managed_storage(rel);
}

/* Even if a disabled trigger is later re-enabled, it may have missed
 * changes. Compare the trigger version that the refresh observed. */
static bool
watch_active(Oid source, Oid id, TransactionId registered, ItemPointer tid)
{
	Relation	triggers = table_open(TriggerRelationId, AccessShareLock);
	ScanKeyData key;
	SysScanDesc scan;
	HeapTuple	tup;
	bool		active = false;

	ScanKeyInit(&key, Anum_pg_trigger_oid, BTEqualStrategyNumber,
				F_OIDEQ, ObjectIdGetDatum(id));
	scan = systable_beginscan(triggers, TriggerOidIndexId, true, NULL, 1, &key);
	tup = systable_getnext(scan);
	if (tup)
	{
		Form_pg_trigger t = (Form_pg_trigger) GETSTRUCT(tup);

		active = t->tgrelid == source && t->tgisinternal &&
			t->tgenabled == TRIGGER_FIRES_ALWAYS &&
			TransactionIdEquals(HeapTupleHeaderGetRawXmin(tup->t_data), registered) &&
			ItemPointerEquals(&tup->t_self, tid);
	}
	systable_endscan(scan);
	table_close(triggers, AccessShareLock);
	return active;
}

/* Only a conjunct on the actual maintenance column can exclude a dirty
 * key. Compare normalized integers, never evaluate caller expressions. */
static bool
excluded_key(List *filters, AttrNumber att, bool isnull, int64 key)
{
	foreach_ptr(Node, n, filters)
	{
		OpExpr	   *op;
		Var		   *var;
		Const	   *c;
		int			strategy;
		int64		value;
		bool		reverse;

		if (IsA(n, NullTest))
		{
			NullTest   *test = (NullTest *) n;

			if (!IsA(test->arg, Var) || test->argisrow)
				continue;
			var = (Var *) test->arg;
			if (var->varno == 1 && var->varattno == att &&
				(test->nulltesttype == IS_NULL) != isnull)
				return true;
			continue;
		}
		if (!IsA(n, OpExpr))
			continue;
		op = (OpExpr *) n;
		if (list_length(op->args) != 2 || op->opno >= FirstNormalObjectId)
			continue;
		reverse = IsA(linitial(op->args), Const);
		var = reverse ? lsecond(op->args) : linitial(op->args);
		c = reverse ? linitial(op->args) : lsecond(op->args);
		if (!IsA(var, Var) || !IsA(c, Const) || c->constisnull ||
			var->varno != 1 || var->varattno != att ||
			(var->vartype == DATEOID ? c->consttype != DATEOID :
			 (c->consttype != INT2OID && c->consttype != INT4OID && c->consttype != INT8OID)))
			continue;
		strategy = get_op_opfamily_strategy(op->opno,
											lookup_type_cache(var->vartype, TYPECACHE_BTREE_OPFAMILY)->btree_opf);
		if (!strategy)
			continue;
		if (isnull)
			return true;
		value = vexec_matview_key(c->constvalue, c->consttype);
		if (reverse)
			strategy = BTMaxStrategyNumber + 1 - strategy;
		switch (strategy)
		{
			case BTLessStrategyNumber: if (key >= value) return true; break;
			case BTLessEqualStrategyNumber: if (key > value) return true; break;
			case BTEqualStrategyNumber: if (key != value) return true; break;
			case BTGreaterEqualStrategyNumber: if (key < value) return true; break;
			case BTGreaterStrategyNumber: if (key <= value) return true; break;
		}
	}
	return false;
}

/* The first change was already fetched. A BEFORE barrier alone cannot
 * establish which keys changed. Require completed captures and stop early
 * on an overlapping key, truncation, or an excessive planning cost. */
static bool
unaffected(SysScanDesc scan, HeapTuple row, Relation changes, Oid source,
		   Datum *values, bool *nulls, ViewScope *scope)
{
	int			pending = 0;
	int			seen = 0;
	TupleDesc	desc = RelationGetDescr(changes);
	List	   *keys = NIL;
	List	   *split = scope && scope->splits && !scope->collect ? linitial(scope->splits) : NIL;

	if (!scope || (!scope->filters && !scope->collect && !split) ||
		nulls[12] || DatumGetInt32(pg_trigger_depth(NULL)) != 0 ||
		get_attgenerated(source, DatumGetInt16(values[10])) == ATTRIBUTE_GENERATED_VIRTUAL)
		return false;
	for (int i = 0; i < 3; i++)
	{
		int			pos = i == 0 ? 7 : (i == 1 ? 12 : 15);

		if (nulls[pos] || !watch_active(source, DatumGetObjectId(values[pos]),
										DatumGetTransactionId(values[pos + 1]),
										(ItemPointer) DatumGetPointer(values[pos + 2])))
			return false;
	}
	do
	{
		bool		isnull;
		int16		kind = DatumGetInt16(heap_getattr(row, 3, desc, &isnull));

		if (++seen > 10000)
			return false;
		if (kind == MV_STATEMENT)
			pending++;
		else if (kind == MV_COMPLETE)
			pending--;
		else if (kind == MV_KEY)
		{
			Datum		value = heap_getattr(row, 2, desc, &isnull);

			if (!excluded_key(scope->filters, DatumGetInt16(values[10]), isnull,
							  isnull ? 0 : DatumGetInt64(value)))
			{
				Const	   *key = makeConst(INT8OID, -1, InvalidOid, 8, value, isnull, FLOAT8PASSBYVAL);

				if (!scope->collect)
				{
					/* Recheck the exact partition used by the cached plan.
					 * A newly dirty key outside it requires the base plan. */
					if (!split || intVal(lsecond(split)) != DatumGetInt16(values[10]) ||
						intVal(lthird(split)) != DatumGetInt16(values[11]) ||
						!list_member(lfourth(split), key))
						return false;
				}
				else if (!list_member(keys, key))
				{
					if (list_length(keys) >= 128)
						return false;
					keys = lappend(keys, copyObject(key));
				}
			}
		}
		else
			return false;
	} while (HeapTupleIsValid(row = systable_getnext(scan)));
	if (pending)
		return false;
	if (keys)
	{
		if (pg_class_aclcheck(source, GetUserId(), ACL_SELECT) != ACLCHECK_OK)
			return false;
		split = list_make4(list_make1_oid(DatumGetObjectId(values[0])),
						   makeInteger(DatumGetInt16(values[10])),
						   makeInteger(DatumGetInt16(values[11])), keys);
		scope->splits = lappend(scope->splits, split);
	}
	return true;
}

/*
 * Both the planner and ExecutorStart use the caller's MVCC snapshot.
 * A refresh replaces the physical heap even for older snapshots. Matching
 * the files as well as the OIDs prevents reading that newer generation.
 */
static List *
source_candidates(Oid source, Oid only_mv, Snapshot snapshot, ViewScope *scope)
{
	Relation	base = table_open(source, NoLock);
	Relation	registry;
	Relation	changes;
	Oid			regid;
	Oid			changeid;
	Oid			idx;
	SysScanDesc scan;
	ScanKeyData key;
	HeapTuple	tup;
	List	   *result = NIL;

	if (!vexec_matview_supported_source(base))
	{
		result = vexec_matview_external_candidates(base, only_mv, snapshot);
		table_close(base, NoLock);
		return result;
	}
	if (!base->trigdesc ||
		!OidIsValid(regid = vexec_matview_catalog("registry")) ||
		!OidIsValid(changeid = vexec_matview_catalog("changes")))
	{
		table_close(base, NoLock);
		return NIL;
	}
	registry = table_open(regid, AccessShareLock);
	changes = table_open(changeid, AccessShareLock);
	/* Indexes depend on their table, not directly on the extension. */
	idx = get_relname_relid("changes_watch", RelationGetNamespace(changes));
	if (OidIsValid(idx) && IndexGetRelation(idx, true) != changeid)
		idx = InvalidOid;
	if (!((RelationGetDescr(registry)->natts == 7 && RelationGetDescr(changes)->natts == 1) ||
		  ((RelationGetDescr(registry)->natts == 12 ||
				RelationGetDescr(registry)->natts == MV_REGISTRY_COLS) &&
			   (RelationGetDescr(changes)->natts == 3 || RelationGetDescr(changes)->natts == MV_CHANGE_COLS))))
		elog(ERROR, "unexpected vexec_matview catalog layout");
	ScanKeyInit(&key, 2, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(source));
	scan = systable_beginscan(registry, InvalidOid, false, snapshot, 1, &key);
	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		/* Column order is defined in vexec_matview--1.0.sql. */
		Datum		values[MV_REGISTRY_COLS];
		bool		nulls[MV_REGISTRY_COLS];
		Oid			mv;
		Oid			watch;
		Relation	view;
		SysScanDesc dirty;
		ScanKeyData watchkey;
		bool		clean;
		HeapTuple	change;

		heap_deform_tuple(tup, RelationGetDescr(registry), values, nulls);
		mv = DatumGetObjectId(values[0]);
		watch = DatumGetObjectId(values[2]);
		if ((OidIsValid(only_mv) && only_mv != mv) ||
			DatumGetObjectId(values[3]) != base->rd_rel->relfilenode ||
			!watch_active(source, watch, DatumGetTransactionId(values[5]),
						  (ItemPointer) DatumGetPointer(values[6])))
			continue;
		ScanKeyInit(&watchkey, 1, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(watch));
		dirty = systable_beginscan(changes, idx, OidIsValid(idx), snapshot, 1, &watchkey);
		change = systable_getnext(dirty);
		clean = !HeapTupleIsValid(change) ||
			(RelationGetDescr(registry)->natts == MV_REGISTRY_COLS &&
			 unaffected(dirty, change, changes, source, values, nulls, scope));
		systable_endscan(dirty);
		/* A query should not have to wait for an optional refresh. */
		if (!clean || !ConditionalLockRelationOid(mv, AccessShareLock))
			continue;
		view = try_table_open(mv, NoLock);
		if (view && view->rd_rel->relkind == RELKIND_MATVIEW &&
			RelationIsPopulated(view) && vexec_matview_managed_storage(view) &&
			view->rd_rel->relfilenode == DatumGetObjectId(values[4]) &&
			pg_class_aclcheck(mv, GetUserId(), ACL_SELECT) == ACLCHECK_OK &&
			vexec_matview_destination_current(view, snapshot))
			result = lappend_oid(result, mv);
		else
			UnlockRelationOid(mv, AccessShareLock);
		if (view)
			table_close(view, NoLock);
	}
	systable_endscan(scan);
	table_close(changes, AccessShareLock);
	table_close(registry, AccessShareLock);
	table_close(base, NoLock);
	return result;
}

/* Keep exactly one lock on each view fresh for every input. */
List *
vexec_matview_candidates(List *sources, Oid only_mv, Snapshot snapshot, ViewScope *scope)
{
	List	   *result = source_candidates(linitial_oid(sources), only_mv, snapshot,
											 list_length(sources) == 1 ? scope : NULL);
	ListCell   *cell;

	for_each_from(cell, sources, 1)
	{
		ListCell   *candidate;

		foreach(candidate, result)
		{
			Oid			mv = lfirst_oid(candidate);

			if (!source_candidates(lfirst_oid(cell), mv, snapshot, NULL))
				result = foreach_delete_current(result, candidate);
			/* Release the extra lock on success, the original on failure. */
			UnlockRelationOid(mv, AccessShareLock);
		}
	}
	return result;
}

static Oid
add_watch(Oid source, Oid mv, Oid watch, AttrNumber key, int event, int measure, bool immediate)
{
	CreateTrigStmt *stmt = makeNode(CreateTrigStmt);
	ObjectAddress trigger;
	ObjectAddress ref;

	stmt->trigname = "vexec_matview";
	stmt->funcname = list_make2(makeString("vexec_matview"), makeString(immediate ? "maintain" : "invalidate"));
	stmt->events = TRIGGER_TYPE_INSERT | TRIGGER_TYPE_UPDATE | TRIGGER_TYPE_DELETE;
	if (OidIsValid(watch))
	{
		stmt->row = !event;
		if (event)
		{
			stmt->events = event;
			if (event == TRIGGER_TYPE_DELETE || event == TRIGGER_TYPE_UPDATE)
			{
				TriggerTransition *old = makeNode(TriggerTransition);

				old->name = "vx_old";
				old->isTable = true;
				stmt->transitionRels = lappend(stmt->transitionRels, old);
			}
			if (event == TRIGGER_TYPE_INSERT || event == TRIGGER_TYPE_UPDATE)
			{
				TriggerTransition *new = makeNode(TriggerTransition);

				new->name = "vx_new";
				new->isTable = new->isNew = true;
				stmt->transitionRels = lappend(stmt->transitionRels, new);
			}
		}
		stmt->timing = TRIGGER_TYPE_AFTER;
		stmt->args = list_make2(makeString(psprintf("%u", watch)),
								makeString(psprintf("%d", key)));
		if (measure || immediate)
			stmt->args = lappend(stmt->args, makeString(psprintf("%d", measure)));
	}
	else
	{
		stmt->timing = TRIGGER_TYPE_BEFORE;
		stmt->events |= TRIGGER_TYPE_TRUNCATE;
	}
	if (immediate)
		stmt->args = lappend(stmt->args, makeString(psprintf("%u", mv)));
	trigger = CreateTriggerFiringOn(stmt, NULL, source, InvalidOid, InvalidOid,
									InvalidOid, InvalidOid, InvalidOid, NULL,
									true, false, TRIGGER_FIRES_ALWAYS);
	if (OidIsValid(watch))
		ObjectAddressSet(ref, TriggerRelationId, watch);
	else
		ObjectAddressSet(ref, RelationRelationId, mv);
	recordDependencyOn(&trigger, &ref, DEPENDENCY_AUTO);
	ObjectAddressSet(ref, ExtensionRelationId, get_extension_oid("vexec_matview", false));
	recordDependencyOn(&trigger, &ref, DEPENDENCY_AUTO);
	return trigger.objectId;
}

static Datum
register_view(FunctionCallInfo fcinfo, bool immediate)
{
	Oid			mv = PG_GETARG_OID(0);
	Relation	view;
	Query	   *definition;
	List	   *sources;
	List	   *watches = NIL;
	Oid			fact;
	ListCell   *src;
	ListCell   *trig;
	Oid			types[] = {OIDOID, OIDOID, OIDOID, OIDOID, INT2OID, INT2OID, OIDOID, OIDOID};
	Datum		args[8];
	bool		batch = false;
	bool		merge;
	Oid			capture = InvalidOid;
	AttrNumber	key = InvalidAttrNumber;
	AttrNumber	output = InvalidAttrNumber;

	if (!superuser())
		ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						errmsg("only a superuser can register a materialized view")));
	if (IsolationUsesXactSnapshot())
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("register materialized views at READ COMMITTED isolation")));
	view = table_open(mv, AccessExclusiveLock);
	definition = vexec_matview_definition(view);
	sources = definition ? vexec_matview_sources(definition) : NIL;
	if (!sources)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("unsupported materialized view definition")));
	if (immediate && (list_length(sources) != 1 || view->rd_rel->relam != HEAP_TABLE_AM_OID))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("immediate maintenance requires one heap source and a heap target")));
	merge = view->rd_rel->relam == HEAP_TABLE_AM_OID && superuser_arg(view->rd_rel->relowner);
	fact = linitial_oid(sources);
	if (PG_NARGS() == 2 && list_length(sources) > 1 &&
		(list_member_oid(list_copy_tail(sources, 1), fact) ||
		 view->rd_rel->relam != HEAP_TABLE_AM_OID))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("incremental joins require a heap target and a non-repeated first source")));
	table_close(view, NoLock);

	/*
	 * Drain writers before taking the snapshot used to populate the view.
	 * Earlier commits may have been invisible to the registering SELECT.
	 */
	sources = list_union_oid(NIL, sources);
	if (PG_NARGS() == 2)
		list_sort(sources, list_oid_cmp);
	foreach_oid(source, sources)
	{
		Relation	base = table_open(source, ShareRowExclusiveLock);

		if (!vexec_matview_supported_source(base))
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("registration requires permanent, non-inherited heap, managed Parquet or managed DuckDB sources without row security")));
		if (immediate && base->rd_rel->relam != HEAP_TABLE_AM_OID)
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("immediate maintenance requires a heap source")));
		watches = lappend_oid(watches, add_watch(source, mv, InvalidOid, InvalidAttrNumber, 0, 0, immediate));
		if (PG_NARGS() == 2 && source == fact)
		{
			AggregateColumns cols = {0};
			int			measure = 0;

			key = vexec_matview_key_column(definition, source, NameStr(*PG_GETARG_NAME(1)), &output);
			batch = base->rd_rel->relam == HEAP_TABLE_AM_OID &&
				get_attnum(vexec_matview_catalog("registry"), "capture_insert") != InvalidAttrNumber;
			if (batch && merge && get_attnum(vexec_matview_catalog("changes"), "row_delta") &&
				vexec_matview_aggregate_columns(definition, key, &cols) &&
				!TupleDescAttr(RelationGetDescr(base), cols.measure - 1)->attgenerated)
				measure = cols.distinct_count ? -cols.measure : cols.measure;
			capture = add_watch(source, mv, llast_oid(watches), key, batch ? TRIGGER_TYPE_UPDATE : 0, measure, immediate);
			if (batch)
			{
				args[6] = ObjectIdGetDatum(add_watch(source, mv, llast_oid(watches), key, TRIGGER_TYPE_INSERT, measure, immediate));
				args[7] = ObjectIdGetDatum(add_watch(source, mv, llast_oid(watches), key, TRIGGER_TYPE_DELETE, measure, immediate));
				if (immediate)
					add_watch(source, mv, llast_oid(watches), key, TRIGGER_TYPE_TRUNCATE, 0, true);
			}
		}
		table_close(base, NoLock);
	}
	CommandCounterIncrement();
	PushCopiedSnapshot(GetTransactionSnapshot());
	view = table_open(mv, NoLock);
	if (vexec_matview_destination(view))
	{
		vexec_matview_rebuild(view, definition);
		table_close(view, NoLock);
	}
	else
	{
		table_close(view, NoLock);
		RefreshMatViewByOid(mv, false, false, false, "vexec_matview.register", NULL);
	}
	PopActiveSnapshot();
	CommandCounterIncrement();

	args[0] = ObjectIdGetDatum(mv);
	SPI_connect();
	forboth(src, sources, trig, watches)
	{
		args[1] = ObjectIdGetDatum(lfirst_oid(src));
		args[2] = ObjectIdGetDatum(lfirst_oid(trig));
		if (SPI_execute_with_args("INSERT INTO vexec_matview.registry "
								  "(mv,source,watch,source_file,mv_file,watch_xmin,watch_tid) "
								  "SELECT $1,$2,$3,pg_relation_filenode($2),pg_relation_filenode($1),xmin,ctid "
								  "FROM pg_trigger WHERE oid=$3",
								  3, types, args, NULL, false, 0) != SPI_OK_INSERT || SPI_processed != 1)
			elog(ERROR, "could not register materialized view");
	}
	if (OidIsValid(capture))
	{
		args[1] = ObjectIdGetDatum(fact);
		args[3] = ObjectIdGetDatum(capture);
		args[4] = Int16GetDatum(key);
		args[5] = Int16GetDatum(output);
		if (SPI_execute_with_args("UPDATE vexec_matview.registry r SET "
								  "capture=t.oid,capture_xmin=t.xmin,capture_tid=t.ctid,"
								  "key_attnum=$5,output_attnum=$6 FROM pg_trigger t "
								  "WHERE r.mv=$1 AND r.source=$2 AND t.oid=$4",
								  6, types, args, NULL, false, 0) != SPI_OK_UPDATE || SPI_processed != 1)
			elog(ERROR, "could not register incremental tracking");
		if (batch &&
			(SPI_execute_with_args("UPDATE vexec_matview.registry SET "
								   "capture_insert=i.oid,insert_xmin=i.xmin,insert_tid=i.ctid,"
								   "capture_delete=d.oid,delete_xmin=d.xmin,delete_tid=d.ctid "
								   "FROM pg_trigger i, pg_trigger d WHERE mv=$1 AND source=$2 AND i.oid=$7 AND d.oid=$8",
								   8, types, args, NULL, false, 0) != SPI_OK_UPDATE || SPI_processed != 1))
			elog(ERROR, "could not register statement tracking");
	}
	SPI_finish();
	PG_RETURN_VOID();
}

Datum
vexec_matview_register(PG_FUNCTION_ARGS)
{
	return register_view(fcinfo, false);
}

Datum
vexec_matview_register_immediate(PG_FUNCTION_ARGS)
{
	return register_view(fcinfo, true);
}

Datum
vexec_matview_unregister(PG_FUNCTION_ARGS)
{
	Oid			mv = PG_GETARG_OID(0);
	Oid			types[] = {OIDOID};
	Datum		args[] = {ObjectIdGetDatum(mv)};
	SPITupleTable *rows;
	bool		isnull;

	if (!superuser())
		ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						errmsg("only a superuser can unregister a materialized view")));
	LockRelationOid(mv, AccessExclusiveLock);
	if (vexec_matview_external_remove(mv))
		PG_RETURN_VOID();
	SPI_connect();
	if (SPI_execute_with_args("DELETE FROM vexec_matview.registry WHERE mv=$1 RETURNING watch",
							  1, types, args, NULL, false, 0) != SPI_OK_DELETE_RETURNING ||
		SPI_processed == 0)
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_OBJECT),
						errmsg("materialized view is not registered")));
	rows = SPI_tuptable;
	for (uint64 i = 0; i < rows->numvals; ++i)
	{
		ObjectAddress trigger;

		args[0] = SPI_getbinval(rows->vals[i], rows->tupdesc, 1, &isnull);
		ObjectAddressSet(trigger, TriggerRelationId, DatumGetObjectId(args[0]));
		performDeletion(&trigger, DROP_RESTRICT, PERFORM_DELETION_INTERNAL);
		if (SPI_execute_with_args("DELETE FROM vexec_matview.changes WHERE watch=$1",
								  1, types, args, NULL, false, 0) != SPI_OK_DELETE)
			elog(ERROR, "could not remove tracked changes");
	}
	SPI_finish();
	PG_RETURN_VOID();
}

static void
record_change(Relation changes, Oid watch, int16 kind, TupleTableSlot *slot, AttrNumber key, bool totals)
{
	Datum		values[MV_CHANGE_COLS] = {ObjectIdGetDatum(watch), 0, Int16GetDatum(kind)};
	bool		nulls[MV_CHANGE_COLS] = {false, true, false};
	HeapTuple	tuple;

	memset(nulls + 3, true, sizeof(bool) * (MV_CHANGE_COLS - 3));
	if (slot)
	{
		Datum		value = slot_getattr(slot, key, &nulls[1]);
		Oid			type = TupleDescAttr(slot->tts_tupleDescriptor, key - 1)->atttypid;

		if (!nulls[1])
			values[1] = Int64GetDatum(vexec_matview_key(value, type));
		if (totals)
		{
			for (int i = 3; i < MV_CHANGE_COLS; ++i)
				values[i] = slot_getattr(slot, i - 1, &nulls[i]);
		}
	}
	tuple = heap_form_tuple(RelationGetDescr(changes), values, nulls);
	CatalogTupleInsert(changes, tuple);
	heap_freetuple(tuple);
}

/* Each transition relation belongs to the firing statement. Let PostgreSQL
 * deduplicate under work_mem, then append in bounded batches as for row
 * capture. No writer needs privileges on the private registry or log. */
static void
capture_batch(TriggerData *data, Relation changes, Oid watch, AttrNumber key)
{
	const char *column = quote_identifier(get_attname(RelationGetRelid(data->tg_relation), key, false));
	const char *sql;
	Portal		cursor;
	int			level = NewGUCNestLevel();
	TupleTableSlot *slot;
	int			measure = data->tg_trigger->tgnargs >= 3 ? pg_strtoint16(data->tg_trigger->tgargs[2]) : 0;

	RestrictSearchPath();
	SPI_connect();
	if (SPI_register_trigger_data(data) != SPI_OK_TD_REGISTER)
		elog(ERROR, "could not register materialized view transitions");
	if (measure)
	{
		const char *name = get_attname(RelationGetRelid(data->tg_relation), abs(measure), false);

		sql = vexec_matview_transition_sql(column, quote_identifier(name), measure < 0,
										   data->tg_oldtable != NULL, data->tg_newtable != NULL);
	}
	else if (data->tg_oldtable && data->tg_newtable)
		sql = psprintf("SELECT %s FROM vx_old UNION SELECT %s FROM vx_new", column, column);
	else
		sql = psprintf("SELECT DISTINCT %s FROM %s", column, data->tg_oldtable ? "vx_old" : "vx_new");
	cursor = SPI_cursor_open_with_args(NULL, sql, 0, NULL, NULL, NULL, true, CURSOR_OPT_NO_SCROLL);
	slot = MakeSingleTupleTableSlot(cursor->tupDesc, &TTSOpsHeapTuple);
	for (;;)
	{
		uint64		n;

		SPI_cursor_fetch(cursor, true, 512);
		n = SPI_processed;
		for (uint64 i = 0; i < n; i++)
		{
			ExecStoreHeapTuple(SPI_tuptable->vals[i], slot, false);
			record_change(changes, watch, MV_KEY, slot, 1, measure != 0);
			ExecClearTuple(slot);
		}
		SPI_freetuptable(SPI_tuptable);
		if (!n)
			break;
	}
	ExecDropSingleTupleTableSlot(slot);
	SPI_cursor_close(cursor);
	SPI_finish();
	AtEOXact_GUC(false, level);
	record_change(changes, watch, MV_COMPLETE, NULL, InvalidAttrNumber, false);
}

/*
 * Every watch has a statement barrier. Opt-in triggers also capture
 * old and new keys, including both sides of a move between groups.
 */
Datum
vexec_matview_invalidate(PG_FUNCTION_ARGS)
{
	TriggerData *data = (TriggerData *) fcinfo->context;
	Relation	changes;
	Trigger    *trigger;
	Oid			immediate = InvalidOid;

	if (!CALLED_AS_TRIGGER(fcinfo) || !data->tg_trigger->tgisinternal)
		elog(ERROR, "expected an internal vexec_matview trigger");
	trigger = data->tg_trigger;
	if (trigger->tgnargs == 1 || trigger->tgnargs == 4)
	{
		immediate = atooid(trigger->tgargs[trigger->tgnargs - 1]);
		if (IsolationUsesXactSnapshot() || InSecurityRestrictedOperation())
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("immediate maintenance requires READ COMMITTED outside restricted operations")));
		/* Serialize writers before any source rows are changed. The AFTER
		 * callback takes a new snapshot after the previous writer commits. */
		if (TRIGGER_FIRED_BEFORE(data->tg_event))
			LockRelationOid(immediate, ExclusiveLock);
	}
	changes = table_open(vexec_matview_catalog("changes"), RowExclusiveLock);
	if (RelationGetDescr(changes)->natts != 1 && RelationGetDescr(changes)->natts != 3 &&
		RelationGetDescr(changes)->natts != MV_CHANGE_COLS)
		elog(ERROR, "unexpected vexec_matview change log layout");
	if (TRIGGER_FIRED_FOR_ROW(data->tg_event))
	{
		Oid			watch = atooid(trigger->tgargs[0]);
		AttrNumber	key = pg_strtoint16(trigger->tgargs[1]);

		record_change(changes, watch, MV_KEY, data->tg_trigslot, key, false);
		if (TRIGGER_FIRED_BY_UPDATE(data->tg_event))
			record_change(changes, watch, MV_KEY, data->tg_newslot, key, false);
	}
	else if (TRIGGER_FIRED_AFTER(data->tg_event) && TRIGGER_FIRED_BY_TRUNCATE(data->tg_event))
		record_change(changes, atooid(trigger->tgargs[0]), MV_COMPLETE, NULL, InvalidAttrNumber, false);
	else if (TRIGGER_FIRED_AFTER(data->tg_event))
		capture_batch(data, changes, atooid(trigger->tgargs[0]), pg_strtoint16(trigger->tgargs[1]));
	else
		record_change(changes, trigger->tgoid,
					  TRIGGER_FIRED_BY_TRUNCATE(data->tg_event) ? MV_TRUNCATE : MV_STATEMENT,
					  NULL, InvalidAttrNumber, false);
	table_close(changes, NoLock);
	if (OidIsValid(immediate) && TRIGGER_FIRED_AFTER(data->tg_event))
	{
		CommandCounterIncrement();
		vexec_matview_apply(immediate, true);
	}
	PG_RETURN_POINTER(NULL);
}

/*
 * DDL event triggers also run for REFRESH from a session without preload.
 * Use the refresh statement's snapshot, never a new SPI snapshot that
 * could see writes the materialized view itself did not read.
 */
Datum
vexec_matview_refreshed(PG_FUNCTION_ARGS)
{
	SPIPlanPtr	plan;

	if (!CALLED_AS_EVENT_TRIGGER(fcinfo))
		elog(ERROR, "expected a materialized view event trigger");
	SPI_connect();
	/* A writer can publish and consume its change records while native
	 * REFRESH is waiting for its lock. Never let an older snapshot replace
	 * that generation after the writer has already cleared the log. */
	plan = SPI_prepare("SELECT r.xmin FROM vexec_matview.registry r "
					   "JOIN pg_event_trigger_ddl_commands() d ON d.objid=r.mv "
					   "WHERE d.classid='pg_class'::regclass AND d.command_tag='REFRESH MATERIALIZED VIEW'",
					   0, NULL);
	if (!plan || SPI_execute_snapshot(plan, NULL, NULL, GetLatestSnapshot(),
									  InvalidSnapshot, true, true, 0) != SPI_OK_SELECT)
		elog(ERROR, "could not check materialized view generation");
	for (uint64 i = 0; i < SPI_processed; i++)
	{
		bool		isnull;
		TransactionId xid = DatumGetTransactionId(SPI_getbinval(SPI_tuptable->vals[i],
																SPI_tuptable->tupdesc, 1, &isnull));

		if (TransactionIdIsNormal(xid) && !TransactionIdIsCurrentTransactionId(xid) &&
			XidInMVCCSnapshot(xid, GetActiveSnapshot()))
			ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
							errmsg("materialized view changed after the refresh snapshot"),
							errhint("Retry the refresh in a new transaction.")));
	}
	plan = SPI_prepare(
					   "WITH updated AS ("
					   " UPDATE vexec_matview.registry r SET"
					   " mv_file=pg_relation_filenode(r.mv), watch_xmin=t.xmin, watch_tid=t.ctid,"
					   " source_file=CASE WHEN s.relrowsecurity OR s.relhassubclass OR pg_trigger_depth()>0"
					   " THEN 0::oid ELSE pg_relation_filenode(r.source) END"
					   " FROM pg_event_trigger_ddl_commands() d, pg_class s, pg_trigger t"
					   " WHERE d.classid='pg_class'::regclass AND d.objid=r.mv AND s.oid=r.source AND t.oid=r.watch"
					   " AND d.command_tag='REFRESH MATERIALIZED VIEW'"
					   " RETURNING r.watch)"
					   " DELETE FROM vexec_matview.changes c USING updated u WHERE u.watch=c.watch",
					   0, NULL);
	if (!plan || SPI_execute_snapshot(plan, NULL, NULL, GetActiveSnapshot(),
									  InvalidSnapshot, false, true, 0) != SPI_OK_DELETE)
		elog(ERROR, "could not record materialized view refresh");
	SPI_finish();
	PG_RETURN_NULL();
}
