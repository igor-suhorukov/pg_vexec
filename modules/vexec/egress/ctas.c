/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Let PostgreSQL's CTAS receiver create/open the table, check permissions and
 * finish it. Only its pure VecSeries data stream is written in heap batches.
 * No private DR_intorel layout is accessed. Capture the new relation's OID
 * before DDL-end triggers run: a callback may rename it and reuse its name. */
#include "postgres.h"
#include "access/heapam.h"
#include "access/table.h"
#include "access/tableam.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class_d.h"
#include "commands/createas.h"
#include "executor/executor.h"
#include "tcop/utility.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "egress/egress.h"
#include "vexec_object_access.h"

static ProcessUtility_hook_type previous;
static IntoClause *active_into;
static int utility_depth;
static void (*native_startup) (DestReceiver *, int, TupleDesc);
static bool (*native_receive) (TupleTableSlot *, DestReceiver *);
static void (*native_shutdown) (DestReceiver *);

typedef struct CtasCapture
{
	Oid oid;
	int depth;
} CtasCapture;
static CtasCapture *capture;
static object_access_hook_type prior_access;

static void
ctas_access(ObjectAccessType access, Oid classid, Oid objectid, int subid, void *arg)
{
	if (capture && !OidIsValid(capture->oid) && capture->depth == utility_depth &&
		access == OAT_POST_CREATE && classid == RelationRelationId && subid == 0 &&
		(!arg || !((ObjectAccessPostCreate *) arg)->is_internal))
	{
		/* Heap CTAS creates its target before any auxiliary relation. The
		 * catalog tuple is not visible yet, so do not look up its name or
		 * invoke a command-counter increment. */
		capture->oid = objectid;
	}
	if (prior_access)
		prior_access(access, classid, objectid, subid, arg);
}

/* Parquet only observes its own relation DDL. Any additional plugin keeps
 * the native receiver path, including one installed by a DDL trigger. */
static bool
can_observe_ctas(void)
{
	return !vexec_other_access_hook() || (object_access_hook == ctas_access && capture);
}

static void
ctas_utility(PlannedStmt *pstmt, const char *text, bool readonly,
			 ProcessUtilityContext context, ParamListInfo params, QueryEnvironment *env,
			 DestReceiver *dest, QueryCompletion *qc)
{
	IntoClause *saved = active_into;
	Node *stmt = pstmt->utilityStmt;
	utility_depth++;
	active_into = NULL;
	if (IsA(stmt, ExplainStmt)) stmt = ((ExplainStmt *) stmt)->query;
	if (IsA(stmt, Query)) stmt = ((Query *) stmt)->utilityStmt;
	if (stmt && vexec_mode != VEXEC_MODE_OFF && vexec_enable_insert && IsA(stmt, CreateTableAsStmt))
	{
		CreateTableAsStmt *ctas = (CreateTableAsStmt *) stmt;
		if (ctas->objtype == OBJECT_TABLE && !ctas->into->skipData &&
			can_observe_ctas() &&
			strcmp(ctas->into->accessMethod ? ctas->into->accessMethod :
				   GetConfigOption("default_table_access_method", false, false), "heap") == 0)
			active_into = ctas->into;
	}
	PG_TRY();
	{
		if (previous) previous(pstmt, text, readonly, context, params, env, dest, qc);
		else standard_ProcessUtility(pstmt, text, readonly, context, params, env, dest, qc);
	}
	PG_FINALLY();
	{ active_into = saved; utility_depth--; }
	PG_END_TRY();
}

bool
vexec_ctas_pending(QueryDesc *query)
{
	VexecNode *node = (VexecNode *) query->planstate;
	if (!active_into || query->dest->mydest != DestIntoRel ||
		query->dest->rStartup != native_startup || query->dest->receiveSlot != native_receive ||
		query->dest->rShutdown != native_shutdown ||
		!IsA(query->planstate->plan, CustomScan) ||
		((CustomScan *) query->planstate->plan)->methods != vexec_series_methods() ||
		node->nquals || query->plannedstmt->parallelModeNeeded) return false;
	/* A DDL-start trigger may have changed the AM, hooks or settings after
	 * ProcessUtility began. Recheck before entering native receiver startup. */
	if (vexec_mode == VEXEC_MODE_OFF || !vexec_enable_insert ||
		!can_observe_ctas() ||
		strcmp(active_into->accessMethod ? active_into->accessMethod :
			   GetConfigOption("default_table_access_method", false, false), "heap") != 0)
		return false;
	for (int i = 0; i < node->ntargets; i++)
		if (!IsA(node->targets[i].expr, Var) && !IsA(node->targets[i].expr, Const)) return false;
	return true;
}

typedef struct CtasSink
{
	Relation rel;
	BulkInsertState bulk;
	CommandId cid;
	TupleTableSlot *slots[1000];
} CtasSink;

/* Run the original receiver's startup, including DDL triggers, and observe
 * the native table creation. Native startup owns its lock and all checks. */
void *
vexec_ctas_begin(DestReceiver *dest, TupleDesc desc)
{
	CtasCapture current = {.depth = utility_depth};
	CtasCapture *saved = capture;
	object_access_hook_type saved_access = object_access_hook;
	CtasSink *s;
	Relation rel;
	capture = &current;
	/* Nested CTAS already has the observer installed. Keep its predecessor
	 * even if a newly loaded plugin retains our hook after startup. */
	if (saved_access != ctas_access)
		prior_access = saved_access;
	object_access_hook = ctas_access;
	PG_TRY();
	{ dest->rStartup(dest, CMD_SELECT, desc); }
	PG_FINALLY();
	{
		capture = saved;
		/* A plugin loaded by a callback may wrap our observer. Keep that
		 * plugin's newly installed hook; our inactive observer is harmless. */
		if (object_access_hook == ctas_access) object_access_hook = saved_access;
	}
	PG_END_TRY();
	if (!OidIsValid(current.oid)) return NULL;
	rel = table_open(current.oid, NoLock);
	if (rel->rd_rel->relam != HEAP_TABLE_AM_OID || rel->rd_rel->relhasindex ||
		rel->rd_rel->relkind != RELKIND_RELATION)
	{ table_close(rel, NoLock); return NULL; }
	s = palloc0(sizeof(*s)); s->rel = rel;
	s->cid = GetCurrentCommandId(true); s->bulk = GetBulkInsertState();
	/* heap_multi_insert materializes each slot. Let the slot own the heap
	 * tuple until ExecClearTuple, avoiding a separate copy of by-ref values
	 * and a heap tuple allocated for the lifetime of the query. */
	for (int i = 0; i < lengthof(s->slots); i++)
		s->slots[i] = MakeSingleTupleTableSlot(RelationGetDescr(rel), &TTSOpsHeapTuple);
	return s;
}

int64
vexec_ctas_send(void *state, DestReceiver *dest, VexecNode *node, VexecBatch *b, const int *map)
{
	CtasSink *s = state;
	int64 sent = 0;
	TupleTableSlot *row = node->css.ss.ps.ps_ResultTupleSlot;
	for (int start = 0; start < b->nrows; start += 1000)
	{
		int n = Min(1000, b->nrows - start);
		for (int i = 0; i < n; i++)
		{
			TupleTableSlot *slot = s ? s->slots[i] : row;
			ExecClearTuple(slot);
			for (int j = 0; j < slot->tts_tupleDescriptor->natts; j++)
				slot->tts_values[j] = vexec_vec_datum(b, &b->cols[map[j]], start+i, &slot->tts_isnull[j]);
			ExecStoreVirtualTuple(slot);
			if (!s) dest->receiveSlot(slot, dest);
		}
		if (s)
		{
			/* next_visible resets this scratch space before the next batch. */
			MemoryContext old = MemoryContextSwitchTo(GetPerTupleMemoryContext(node->css.ss.ps.state));

			table_multi_insert(s->rel, s->slots, n, s->cid, TABLE_INSERT_SKIP_FSM, s->bulk);
			MemoryContextSwitchTo(old);
			for (int i = 0; i < n; i++) ExecClearTuple(s->slots[i]);
			node->ctas_batches++;
		}
		sent += n;
		CHECK_FOR_INTERRUPTS();
	}
	return sent;
}
void
vexec_ctas_end(void *state)
{
	CtasSink *s = state;
	if (!s) return;
	for (int i = 0; i < lengthof(s->slots); i++) ExecDropSingleTupleTableSlot(s->slots[i]);
	FreeBulkInsertState(s->bulk);
	table_close(s->rel, NoLock);
	pfree(s);
}
void vexec_ctas_install(void)
{
	DestReceiver *native = CreateIntoRelDestReceiver(NULL);
	native_startup = native->rStartup;
	native_receive = native->receiveSlot;
	native_shutdown = native->rShutdown;
	native->rDestroy(native);
	previous = ProcessUtility_hook; ProcessUtility_hook = ctas_utility;
}
