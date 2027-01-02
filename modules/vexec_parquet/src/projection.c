/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Optional per-backend projection for an immutable local file. A text code
 * is the first row number of that value, across all row groups. Only the
 * build needs a dictionary. Neither hashes nor Parquet dictionary indexes
 * are identities. The original plan remains executable on a cache miss. */
#include "postgres.h"

#include <sys/stat.h>

#include "access/table.h"
#include "access/tableam.h"
#include "catalog/pg_inherits.h"
#include "commands/explain.h"
#include "commands/explain_format.h"
#include "common/hashfn.h"
#include "port/pg_bitutils.h"
#include "utils/fmgrprotos.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/planner.h"
#include "optimizer/pathnode.h"
#include "parser/parse_relation.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/pg_locale.h"
#include "utils/snapmgr.h"

#include "vexec_parquet.h"

#define MAX_WINNERS 64

typedef struct CodeEntry
{
	text	   *key;
	uint32		hash;
	uint32		first;
	uint8		status;
} CodeEntry;

#define SH_PREFIX code
#define SH_ELEMENT_TYPE CodeEntry
#define SH_KEY_TYPE text *
#define SH_KEY key
#define SH_HASH_KEY(tb, k) hash_bytes((unsigned char *) VARDATA_ANY(k), VARSIZE_ANY_EXHDR(k))
#define SH_EQUAL(tb, a, b) (VARSIZE_ANY_EXHDR(a) == VARSIZE_ANY_EXHDR(b) && \
	memcmp(VARDATA_ANY(a), VARDATA_ANY(b), VARSIZE_ANY_EXHDR(a)) == 0)
#define SH_SCOPE static inline
#define SH_STORE_HASH
#define SH_GET_HASH(tb, a) ((a)->hash)
#define SH_DECLARE
#define SH_DEFINE
#include "lib/simplehash.h"

typedef enum ProjectionKind
{
	PROJ_CODES,
	PROJ_LIKE,
	PROJ_LENGTH,
	PROJ_UNIQUE
} ProjectionKind;

typedef struct Projection
{
	MemoryContext context;
	Oid			relid;
	Oid			user;
	AttrNumber	att;
	char	   *path;
	struct stat file;
	int			generation;
	ProjectionKind kind;
	Oid			collation;
	text	   *pattern;
	uint8	   *matches;
	int32	   *lengths;
	uint32		rows;
	uint32	   *codes;
	uint32		nullcode;
} Projection;

static Projection *current;
static int generation;
static create_upper_paths_hook_type previous_upper;

static void
invalidate_projection(Datum arg, Oid relid)
{
	if (current && (!OidIsValid(relid) || current->relid == relid))
		current->generation = 0;
}

static bool
same_file(Projection *p)
{
	struct stat st;

	return stat(p->path, &st) == 0 && st.st_dev == p->file.st_dev &&
		st.st_ino == p->file.st_ino && st.st_size == p->file.st_size &&
		st.st_mtim.tv_sec == p->file.st_mtim.tv_sec &&
		st.st_mtim.tv_nsec == p->file.st_mtim.tv_nsec &&
		st.st_ctim.tv_sec == p->file.st_ctim.tv_sec &&
		st.st_ctim.tv_nsec == p->file.st_ctim.tv_nsec;
}

static void
forget_projection(void)
{
	if (current)
	{
		MemoryContext context = current->context;

		current = NULL;
		MemoryContextDelete(context);
	}
}

PG_FUNCTION_INFO_V1(vpq_clear_projection);
Datum
vpq_clear_projection(PG_FUNCTION_ARGS)
{
	forget_projection();
	PG_RETURN_VOID();
}

static int
compare_keys(const void *a, const void *b, void *arg)
{
	int64 left = *((const int64 *) a);
	int64 right = *((const int64 *) b);

	return (left > right) - (left < right);
}

static Datum
prepare_projection(FunctionCallInfo fcinfo, ProjectionKind kind)
{
	Oid			oid = PG_GETARG_OID(0);
	Relation	rel = table_open(oid, AccessShareLock);
	AttrNumber	att = get_attnum(oid, NameStr(*PG_GETARG_NAME(1)));
	VpqTable   *t;
	TableScanDesc scan;
	TupleTableSlot *slot;
	VpqListing *files;
	Projection *p;
	MemoryContext context;
	MemoryContext build;
	code_hash  *dict;
	int64	   *keys = NULL;
	Oid			type = get_atttype(oid, att);
	uint32		row = 0;

	if (*find_rendezvous_variable("Cloudberry/gp_core") != NULL)
		elog(ERROR, "Parquet projections require a local PostgreSQL backend");
	if (pg_class_aclcheck(oid, GetUserId(), ACL_SELECT) != ACLCHECK_OK)
		aclcheck_error(ACLCHECK_NO_PRIV, OBJECT_TABLE, RelationGetRelationName(rel));
	if (!vpq_is_vpq_rel(rel) || rel->rd_rel->relkind != RELKIND_RELATION ||
		rel->rd_rel->relrowsecurity || has_subclass(oid) || !vpq_preloaded)
		elog(ERROR, "projection requires an unpartitioned vexec_parquet table without row security");
	t = vpq_table(rel);
	if (kind == PROJ_UNIQUE)
	{
		if (att <= 0 || (type != INT8OID && type != INT4OID))
			elog(ERROR, "unique projection requires an integer or bigint column");
	}
	else if (att <= 0 || type != TEXTOID ||
		!pg_newlocale_from_collation(t->cols[att - 1].collation)->collate_is_c)
		elog(ERROR, "projection requires a text column with C collation");

	/* Keep both contexts under the statement until a successful build. */
	context = AllocSetContextCreate(CurrentMemoryContext, "Parquet projection", ALLOCSET_DEFAULT_SIZES);
	p = MemoryContextAllocZero(context, sizeof(*p));
	p->context = context;
	p->relid = oid;
	p->user = GetUserId();
	p->att = att;
	p->kind = kind;
	p->collation = t->cols[att - 1].collation;
	p->nullcode = UINT32_MAX;
	if (!t->external || t->opts.iceberg || t->opts.hive_partitioning ||
		!t->opts.location || !is_absolute_path(t->opts.location) ||
		stat(t->opts.location, &p->file) || !S_ISREG(p->file.st_mode))
		elog(ERROR, "projection requires a single immutable local Parquet file");
	p->path = MemoryContextStrdup(context, t->opts.location);
	scan = table_beginscan(rel, GetActiveSnapshot(), 0, NULL, 0);
	files = vpq_scan_listing(scan);
	if (files->nfiles != 1 || files->any_dead || files->policy ||
		files->files[0].first_rowid != 0 || files->rows < 0 ||
		files->rows > MaxAllocSize / sizeof(uint32) ||
		files->rows * sizeof(uint32) > (Size) work_mem * 1024)
		elog(ERROR, "projection requires one unfiltered file with row codes fitting work_mem");
	p->rows = files->rows;
	if (kind == PROJ_UNIQUE)
	{
		if (p->rows > MaxAllocSize / sizeof(int64) ||
			p->rows * sizeof(int64) > (Size) maintenance_work_mem * 1024)
			elog(ERROR, "unique verification exceeds maintenance_work_mem");
		keys = palloc_array(int64, p->rows);
	}
	else if (kind == PROJ_LIKE)
	{
		text *pattern = PG_GETARG_TEXT_PP(2);

		p->pattern = MemoryContextAlloc(context, VARSIZE_ANY(pattern));
		memcpy(p->pattern, pattern, VARSIZE_ANY(pattern));
		p->matches = MemoryContextAllocZero(context, (p->rows + 7) / 8);
	}
	else if (kind == PROJ_LENGTH)
		p->lengths = MemoryContextAlloc(context, sizeof(int32) * p->rows);
	else
		p->codes = MemoryContextAlloc(context, sizeof(uint32) * p->rows);
	build = AllocSetContextCreate(CurrentMemoryContext, "Parquet dictionary", ALLOCSET_DEFAULT_SIZES);
	dict = kind == PROJ_CODES ? code_create(build, 1024, NULL) : NULL;
	vpq_scan_index_columns(scan, bms_make_singleton(att - FirstLowInvalidHeapAttributeNumber));
	slot = table_slot_create(rel, NULL);
	while (table_scan_getnextslot(scan, ForwardScanDirection, slot))
	{
		bool isnull;
		Datum d = slot_getattr(slot, att, &isnull);

		if (row >= p->rows || VPQ_TID_TO_ROWID(&slot->tts_tid) != row)
			elog(ERROR, "non-contiguous Parquet projection");
		if ((row & 8191) == 0)
		{
			CHECK_FOR_INTERRUPTS();
			if (MemoryContextMemAllocated(build, true) > (Size) maintenance_work_mem * 1024)
				elog(ERROR, "Parquet dictionary exceeds maintenance_work_mem");
		}
		if (kind == PROJ_UNIQUE)
		{
			if (isnull)
				elog(ERROR, "unique verification found a NULL key");
			keys[row] = type == INT4OID ? DatumGetInt32(d) : DatumGetInt64(d);
		}
		else if (kind == PROJ_LIKE)
		{
			if (!isnull && DatumGetBool(DirectFunctionCall2Coll(textlike, p->collation,
															   d, PointerGetDatum(p->pattern))))
				p->matches[row >> 3] |= 1U << (row & 7);
		}
		else if (kind == PROJ_LENGTH)
			p->lengths[row] = isnull ? -1 : DatumGetInt32(DirectFunctionCall1(textlen, d));
		else if (isnull)
		{
			if (p->nullcode == UINT32_MAX)
				p->nullcode = row;
			p->codes[row] = p->nullcode;
		}
		else
		{
			text *key = DatumGetTextPP(d);
			bool found;
			CodeEntry *entry = code_insert(dict, key, &found);

			if (!found)
			{
				entry->first = row;
				entry->key = MemoryContextAlloc(build, VARSIZE_ANY(key));
				memcpy(entry->key, key, VARSIZE_ANY(key));
			}
			p->codes[row] = entry->first;
		}
		row++;
	}
	ExecDropSingleTupleTableSlot(slot);
	table_endscan(scan);
	MemoryContextDelete(build);
	if (keys)
	{
		qsort_interruptible(keys, row, sizeof(int64), compare_keys, NULL);
		for (uint32 i = 1; i < row; i++)
			if (keys[i] == keys[i - 1])
				elog(ERROR, "unique verification found a duplicate key");
		pfree(keys);
	}
	table_close(rel, AccessShareLock);
	if (row != p->rows || !same_file(p))
		elog(ERROR, "Parquet file changed while building projection");
	if (generation == INT_MAX)
		elog(ERROR, "too many projections in one session");
	p->generation = ++generation;
	forget_projection();
	MemoryContextSetParent(context, TopMemoryContext);
	current = p;
	PG_RETURN_INT64(row);
}

PG_FUNCTION_INFO_V1(vpq_prepare_codes);
Datum
vpq_prepare_codes(PG_FUNCTION_ARGS)
{
	return prepare_projection(fcinfo, PROJ_CODES);
}

PG_FUNCTION_INFO_V1(vpq_prepare_like);
Datum
vpq_prepare_like(PG_FUNCTION_ARGS)
{
	return prepare_projection(fcinfo, PROJ_LIKE);
}

PG_FUNCTION_INFO_V1(vpq_prepare_lengths);
Datum
vpq_prepare_lengths(PG_FUNCTION_ARGS)
{
	return prepare_projection(fcinfo, PROJ_LENGTH);
}

PG_FUNCTION_INFO_V1(vpq_verify_unique);
Datum
vpq_verify_unique(PG_FUNCTION_ARGS)
{
	return prepare_projection(fcinfo, PROJ_UNIQUE);
}

typedef struct Winner
{
	uint32		row;
	uint32		count;
	Datum		key;
	bool		isnull;
} Winner;

typedef struct ProjectionState
{
	CustomScanState css;
	bool		active;
	bool		ready;
	Datum		scalar;
	bool		scalar_null;
	int			n;
	int			next;
	Winner		top[MAX_WINNERS];
} ProjectionState;

static bool
available(int token)
{
	const char *mode = GetConfigOption("vexec.mode", true, false);

	return token && current && current->generation == token && current->user == GetUserId() &&
		mode && (strcmp(mode, "auto") == 0 || strcmp(mode, "force") == 0) &&
		current->rows * sizeof(uint32) <= (Size) work_mem * 1024 && same_file(current);
}

/* A code is a first occurrence exactly when it equals the row offset. */
static void
count_codes(ProjectionState *s, Projection *p)
{
	uint32 count = 0;

	for (uint32 i = 0; i < p->rows; i++)
	{
		if ((i & 65535) == 0)
			CHECK_FOR_INTERRUPTS();
		count += p->codes[i] == i;
	}
	s->scalar = Int64GetDatum(count - (p->nullcode != UINT32_MAX));
	s->n = 1;
}

/* The cache contains individual expression values, never an aggregate. */
static void
scalar_projection(ProjectionState *s, Projection *p, CustomScan *plan)
{
	s->n = 1;
	if (p->kind == PROJ_CODES)
		count_codes(s, p);
	else if (p->kind == PROJ_LIKE)
		s->scalar = Int64GetDatum(pg_popcount((const char *) p->matches, (p->rows + 7) / 8));
	else
	{
		Aggref *agg = (Aggref *) linitial_node(TargetEntry, plan->custom_scan_tlist)->expr;
		int64 sum = 0;
		int64 n = 0;

		for (uint32 i = 0; i < p->rows; i++)
		{
			if ((i & 65535) == 0)
				CHECK_FOR_INTERRUPTS();
			if (p->lengths[i] >= 0)
			{
				sum += p->lengths[i];
				n++;
			}
		}
		s->scalar_null = n == 0;
		if (n && agg->aggfnoid == F_AVG_INT4)
			s->scalar = DirectFunctionCall2(numeric_div,
								DirectFunctionCall1(int8_numeric, Int64GetDatum(sum)),
								DirectFunctionCall1(int8_numeric, Int64GetDatum(n)));
		else
			s->scalar = Int64GetDatum(sum);
	}
}

/* Count every row again on each invocation. Fetch only winning keys. */
static void
rank_codes(ProjectionState *s, Projection *p, int limit)
{
	EState *estate = s->css.ss.ps.state;
	uint32 *counts = palloc0_array(uint32, p->rows);
	Relation rel = ExecGetRangeTableRelation(estate, 1, false);
	TupleTableSlot *slot = table_slot_create(rel, NULL);

	for (uint32 i = 0; i < p->rows; i++)
	{
		if ((i & 65535) == 0)
			CHECK_FOR_INTERRUPTS();
		counts[p->codes[i]]++;
	}
	for (uint32 i = 0; i < p->rows; i++)
	{
		int j;

		if ((i & 65535) == 0)
			CHECK_FOR_INTERRUPTS();
		if (!counts[i] || (s->n == limit && counts[i] <= s->top[limit - 1].count))
			continue;
		j = Min(s->n, limit - 1);
		while (j && counts[i] > s->top[j - 1].count)
		{
			s->top[j] = s->top[j - 1];
			j--;
		}
		s->top[j].row = i;
		s->top[j].count = counts[i];
		if (s->n < limit)
			s->n++;
	}
	pfree(counts);
	vpq_fetch_set_columns(rel, slot, 1, &p->att);
	for (int i = 0; i < s->n; i++)
	{
		ItemPointerData tid;
		Winner *w = &s->top[i];

		vpq_set_tid(&tid, w->row);
		if (!vpq_fetch_row(rel, &tid, estate->es_snapshot, slot))
			elog(ERROR, "missing Parquet projection row");
		w->key = slot_getattr(slot, p->att, &w->isnull);
		if (!w->isnull)
			w->key = datumCopy(w->key, false, -1);
	}
	ExecDropSingleTupleTableSlot(slot);
	if (!same_file(p))
		elog(ERROR, "Parquet file changed while reading projection");
}

static void
begin_projection(CustomScanState *css, EState *estate, int flags)
{
	CustomScan *plan = (CustomScan *) css->ss.ps.plan;
	ProjectionState *s = (ProjectionState *) css;
	foreach_ptr(Plan, child, plan->custom_plans)
		css->custom_ps = lappend(css->custom_ps, ExecInitNode(child, estate, flags));
	s->active = available(intVal(linitial(plan->custom_private)));
}

static TupleTableSlot *
next_projection(CustomScanState *css)
{
	ProjectionState *s = (ProjectionState *) css;
	CustomScan *plan = (CustomScan *) css->ss.ps.plan;
	TupleTableSlot *slot = css->ss.ss_ScanTupleSlot;
	Winner *w;

	if (list_length(css->custom_ps) == 2)
	{
		if (!s->ready)
		{
			s->active = available(intVal(linitial(plan->custom_private)));
			s->ready = true;
		}
		return ExecProcNode((PlanState *) list_nth(css->custom_ps, s->active ? 1 : 0));
	}
	if (!s->ready && s->active)
	{
		s->active = available(intVal(linitial(plan->custom_private)));
		if (s->active)
		{
			MemoryContext old = MemoryContextSwitchTo(css->ss.ps.state->es_query_cxt);

			int limit = intVal(lsecond(plan->custom_private));

			if (limit == 0)
				scalar_projection(s, current, plan);
			else
				rank_codes(s, current, limit);
			MemoryContextSwitchTo(old);
			s->ready = true;
		}
	}
	if (!s->active)
		return ExecProcNode((PlanState *) linitial(css->custom_ps));
	ExecClearTuple(slot);
	if (s->next == s->n)
		return NULL;
	if (intVal(lsecond(plan->custom_private)) == 0)
	{
		slot->tts_values[0] = s->scalar;
		slot->tts_isnull[0] = s->scalar_null;
		s->next++;
		return ExecStoreVirtualTuple(slot);
	}
	w = &s->top[s->next++];
	foreach_ptr(TargetEntry, t, plan->custom_scan_tlist)
	{
		int i = t->resno - 1;

		slot->tts_isnull[i] = false;
		if (IsA(t->expr, Var))
		{
			slot->tts_values[i] = w->key;
			slot->tts_isnull[i] = w->isnull;
		}
		else if (IsA(t->expr, Const))
		{
			slot->tts_values[i] = ((Const *) t->expr)->constvalue;
			slot->tts_isnull[i] = ((Const *) t->expr)->constisnull;
		}
		else
			slot->tts_values[i] = Int64GetDatum(w->count);
	}
	return ExecStoreVirtualTuple(slot);
}

static void
end_projection(CustomScanState *css)
{
	foreach_ptr(PlanState, child, css->custom_ps)
		ExecEndNode(child);
}

static void
rescan_projection(CustomScanState *css)
{
	ProjectionState *s = (ProjectionState *) css;

	s->next = 0;
	if (!s->active || list_length(css->custom_ps) == 2)
		ExecReScan(list_nth(css->custom_ps, s->active ? 1 : 0));
}

static void
explain_projection(CustomScanState *css, List *ancestors, ExplainState *es)
{
	ProjectionState *s = (ProjectionState *) css;

	ExplainPropertyBool("Projection Active", s->active, es);
	if (list_length(css->custom_ps) == 2)
		ExplainPropertyBool("Verified Unique Input", s->active, es);
	else if (s->ready && intVal(lsecond(((CustomScan *) css->ss.ps.plan)->custom_private)) > 0)
		ExplainPropertyInteger("Keys Fetched", NULL, s->n, es);
}

static const CustomExecMethods exec_methods = {
	.CustomName = "ParquetProjection",
	.BeginCustomScan = begin_projection,
	.ExecCustomScan = next_projection,
	.EndCustomScan = end_projection,
	.ReScanCustomScan = rescan_projection,
	.ExplainCustomScan = explain_projection
};

static Node *
create_projection(CustomScan *plan)
{
	ProjectionState *s = palloc0_object(ProjectionState);

	NodeSetTag(s, T_CustomScanState);
	s->css.methods = &exec_methods;
	return (Node *) s;
}

static const CustomScanMethods scan_methods = {
	.CustomName = "ParquetProjection",
	.CreateCustomScanState = create_projection
};

static Plan *
plan_projection(PlannerInfo *root, RelOptInfo *rel, CustomPath *path,
				List *tlist, List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);

	scan->scan.plan.targetlist = tlist;
	scan->custom_scan_tlist = copyObject(tlist);
	scan->custom_private = path->custom_private;
	scan->custom_plans = children;
	scan->methods = &scan_methods;
	return &scan->scan.plan;
}

static const CustomPathMethods path_methods = {
	.CustomName = "ParquetProjection",
	.PlanCustomPath = plan_projection
};

static bool
projection_var(Node *n, Projection *p)
{
	Var *v = (Var *) n;

	return IsA(n, Var) && v->varno == 1 && v->varattno == p->att &&
		v->vartype == TEXTOID && v->varcollid == p->collation;
}

static bool
matches_like(PlannerInfo *root, Projection *p)
{
	Node *quals = root->parse->jointree->quals;
	OpExpr *op;
	Const *c;
	text *pattern;

	if (!quals || !IsA(quals, List) || list_length((List *) quals) != 1 ||
		list_length(root->simple_rel_array[1]->baserestrictinfo) != 1)
		return false;
	op = linitial((List *) quals);
	if (!IsA(op, OpExpr) || get_opcode(op->opno) != F_TEXTLIKE ||
		op->inputcollid != p->collation || list_length(op->args) != 2 ||
		!projection_var(linitial(op->args), p))
		return false;
	c = lsecond(op->args);
	if (!IsA(c, Const) || c->constisnull || c->consttype != TEXTOID)
		return false;
	pattern = DatumGetTextPP(c->constvalue);
	return VARSIZE_ANY_EXHDR(pattern) == VARSIZE_ANY_EXHDR(p->pattern) &&
		memcmp(VARDATA_ANY(pattern), VARDATA_ANY(p->pattern), VARSIZE_ANY_EXHDR(pattern)) == 0;
}

/* With a verified nonnull unique grouping column, every surviving row
 * contributes one group. All groups tie on count(*). Apply LIMIT before
 * grouping and leave SUM/AVG, NULLs and output types to PostgreSQL. */
static bool
singleton_groups(PlannerInfo *root, Projection *p, SortGroupClause *sort)
{
	bool unique = false;
	bool count_order = false;
	Node *quals = root->parse->jointree->quals;

	if (quals)
	{
		OpExpr *op;

		if (!IsA(quals, List) || list_length((List *) quals) != 1)
			return false;
		op = linitial((List *) quals);
		if (!IsA(op, OpExpr) || get_opcode(op->opno) != F_TEXTNE ||
			list_length(op->args) != 2 || !IsA(linitial(op->args), Var) ||
			!IsA(lsecond(op->args), Const))
			return false;
	}
	foreach_ptr(TargetEntry, t, root->processed_tlist)
	{
		if (IsA(t->expr, Var))
		{
			Var *v = (Var *) t->expr;

			if (v->varno != 1 || v->varattno <= 0 ||
				(v->vartype != INT8OID && v->vartype != INT4OID) ||
				!get_sortgroupref_clause_noerr(t->ressortgroupref, root->processed_groupClause))
				return false;
			if (v->varattno == p->att)
				unique = true;
		}
		else if (IsA(t->expr, Aggref))
		{
			Aggref *a = (Aggref *) t->expr;

			if (a->aggfilter || a->aggdistinct || a->aggorder)
				return false;
			if (a->aggfnoid == F_COUNT_ && a->aggstar)
				count_order |= t->ressortgroupref == sort->tleSortGroupRef;
			else if ((a->aggfnoid != F_SUM_INT2 && a->aggfnoid != F_SUM_INT4 &&
					  a->aggfnoid != F_AVG_INT2 && a->aggfnoid != F_AVG_INT4) ||
					 list_length(a->args) != 1 ||
					 !IsA(linitial_node(TargetEntry, a->args)->expr, Var))
				return false;
		}
		else
			return false;
	}
	return unique && count_order;
}

static int
projection_limit(PlannerInfo *root, Projection *p)
{
	Query *q = root->parse;
	RangeTblEntry *r;
	Const *limit = (Const *) q->limitCount;
	SortGroupClause *sort;
	bool grouped = false;
	bool ranked = false;

	if (root->parent_root || q->commandType != CMD_SELECT || !q->hasAggs ||
		q->hasRowSecurity || q->hasSubLinks || q->hasTargetSRFs || q->hasWindowFuncs ||
		q->cteList || q->rowMarks || q->distinctClause || q->groupingSets ||
		root->hasHavingQual || q->setOperations || q->limitOffset ||
		!q->jointree ||
		list_length(q->jointree->fromlist) != 1 ||
		!IsA(linitial(q->jointree->fromlist), RangeTblRef) ||
		linitial_node(RangeTblRef, q->jointree->fromlist)->rtindex != 1)
		return -1;
	r = linitial_node(RangeTblEntry, q->rtable);
	if (r->rtekind != RTE_RELATION || r->relid != p->relid || r->tablesample ||
		r->securityQuals || r->inh || !r->perminfoindex ||
		OidIsValid(getRTEPermissionInfo(q->rteperminfos, r)->checkAsUser) ||
		(p->kind == PROJ_LIKE ? !matches_like(root, p) :
		 (p->kind != PROJ_UNIQUE && (q->jointree->quals || root->simple_rel_array[1]->baserestrictinfo))))
		return -1;
	if (p->kind != PROJ_UNIQUE && !limit && !q->groupClause && !q->sortClause && list_length(root->processed_tlist) == 1)
	{
		Aggref *a = (Aggref *) linitial_node(TargetEntry, root->processed_tlist)->expr;
		Node *arg;

		if (!IsA(a, Aggref) || a->aggfilter || a->aggorder)
			return -1;
		if (p->kind == PROJ_LIKE)
			return a->aggfnoid == F_COUNT_ && a->aggstar ? 0 : -1;
		if (list_length(a->args) != 1)
			return -1;
		arg = (Node *) linitial_node(TargetEntry, a->args)->expr;
		if (p->kind == PROJ_LENGTH)
		{
			FuncExpr *f = (FuncExpr *) arg;

			if (a->aggdistinct || (a->aggfnoid != F_SUM_INT4 && a->aggfnoid != F_AVG_INT4) ||
				!IsA(f, FuncExpr) || f->funcid != F_LENGTH_TEXT || list_length(f->args) != 1)
				return -1;
			return projection_var(linitial(f->args), p) ? 0 : -1;
		}
		return a->aggfnoid == F_COUNT_ANY && list_length(a->aggdistinct) == 1 &&
			get_opcode(linitial_node(SortGroupClause, a->aggdistinct)->eqop) == F_TEXTEQ &&
			projection_var(arg, p) ? 0 : -1;
	}
	if ((p->kind != PROJ_CODES && p->kind != PROJ_UNIQUE) || q->limitOption != LIMIT_OPTION_COUNT || !limit || !IsA(limit, Const) ||
		limit->constisnull || limit->consttype != INT8OID ||
		DatumGetInt64(limit->constvalue) < 1 || DatumGetInt64(limit->constvalue) > MAX_WINNERS ||
		list_length(q->sortClause) != 1 || !q->groupClause)
		return -1;
	sort = linitial_node(SortGroupClause, q->sortClause);
	if (get_opcode(sort->sortop) != F_INT8GT)
		return -1;
	if (p->kind == PROJ_UNIQUE)
		return singleton_groups(root, p, sort) ? DatumGetInt64(limit->constvalue) : -1;
	foreach_ptr(TargetEntry, t, root->processed_tlist)
	{
		if (IsA(t->expr, Aggref))
		{
			Aggref *a = (Aggref *) t->expr;

			if (a->aggfnoid != F_COUNT_ || !a->aggstar || a->aggfilter || a->aggdistinct ||
				a->aggorder || t->ressortgroupref != sort->tleSortGroupRef)
				return -1;
			ranked = true;
		}
		else if (IsA(t->expr, Var))
		{
			Var *v = (Var *) t->expr;

			if (v->varno != 1 || v->varattno != p->att || v->vartype != TEXTOID ||
				!get_sortgroupref_clause_noerr(t->ressortgroupref, q->groupClause))
				return -1;
			grouped = true;
		}
		else if (!IsA(t->expr, Const))
			return -1;
	}
	return grouped && ranked ? DatumGetInt64(limit->constvalue) : -1;
}

static void
projection_paths(PlannerInfo *root, UpperRelationKind stage, RelOptInfo *input,
				 RelOptInfo *output, void *extra)
{
	int limit;
	ListCell *lc;

	if (previous_upper)
		previous_upper(root, stage, input, output, extra);
	if (stage != UPPERREL_FINAL || !current || !current->generation ||
		(limit = projection_limit(root, current)) < 0 || !available(current->generation))
		return;
	/* Retain the original plan for cached statements after a clear, file
	 * replacement or role change. Preserve the planner's path ordering. */
	foreach(lc, output->pathlist)
	{
		Path *child = lfirst(lc);
		CustomPath *path = makeNode(CustomPath);

		path->path = *child;
		NodeSetTag(path, T_CustomPath);
		path->path.pathtype = T_CustomScan;
		path->path.parallel_safe = false;
		path->custom_paths = list_make1(child);
		if (current->kind == PROJ_UNIQUE)
		{
			RelOptInfo *base = root->simple_rel_array[1];
			Path *source = base->cheapest_total_path;
			LimitPath *bounded;
			AggPath *groups;

			if (!source || source->param_info || source->parallel_aware)
				continue;
			bounded = create_limit_path(root, base, source, NULL, root->parse->limitCount,
										LIMIT_OPTION_COUNT, 0, limit);
			groups = create_agg_path(root, output, &bounded->path, child->pathtarget,
									 AGG_HASHED, AGGSPLIT_SIMPLE, root->processed_groupClause,
									 NIL, NULL, limit);
			path->custom_paths = lappend(path->custom_paths, groups);
		}
		path->custom_private = list_make2(makeInteger(current->generation), makeInteger(limit));
		path->methods = &path_methods;
		lfirst(lc) = path;
	}
}

void
vpq_projection_init(void)
{
	previous_upper = create_upper_paths_hook;
	create_upper_paths_hook = projection_paths;
	CacheRegisterRelcacheCallback(invalidate_projection, (Datum) 0);
	RegisterCustomScanMethods(&scan_methods);
}
