/* SPDX-License-Identifier: Apache-2.0 */
/* Streaming windows over input already ordered by PostgreSQL. */
#include "postgres.h"

#include "catalog/pg_aggregate.h"
#include "catalog/pg_type_d.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "utils/memutils.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/tlist.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"

#include "vexec.h"
#include "pg_otel_probe_api.h"
#include "exec/exec.h"
#include "expr/kernel.h"
#include "plan/plan.h"

typedef struct ExtremumEntry
{
	int32		value;
	int			slot;			/* row position modulo the frame width */
} ExtremumEntry;

typedef struct StreamAggregate
{
	Oid			function;
	AttrNumber	argument;
	int64		sum;
	int64		count;
	int32	   *values;
	bool	   *present;
	ExtremumEntry *deque;
	int			head;
	int			length;
	Datum	   *results;		/* current batch, computed columns only */
	bool	   *nulls;
} StreamAggregate;

typedef struct StreamState
{
	CustomScanState css;
	int64		position;
	bool		ranks;			/* a computed output needs peer ranks */
	int64		rank;
	int64		dense_rank;
	int			npartkeys;		/* partition keys precede peer keys */
	int			nkeys;
	AttrNumber *keys;
	FmgrInfo   *equal;
	Oid		   *collations;
	Datum	   *previous;
	bool	   *nulls;
	List	   *outputs;
	int			width;
	StreamAggregate *aggs;
	VexecNode  *vector;
	VexecBatch *batch;
	int			next;
	int64		batches;
	bool		precomputed;
} StreamState;

static Plan *
stream_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path, List *tlist,
			List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);
	Plan	   *child = linitial(children);
	List	   *outputs = NIL;
	List	   *functions = NIL;
	List	   *arguments = NIL;
	List	   *keys = NIL;
	List	   *equal = NIL;
	List	   *collations = NIL;
	ListCell   *lc;
	List	   *partkeys = linitial(path->custom_private);
	List	   *allkeys = list_concat_copy(partkeys, lthird(path->custom_private));

	foreach(lc, allkeys)
	{
		SortGroupClause *group = lfirst(lc);
		TargetEntry *tle = get_sortgroupref_tle(group->tleSortGroupRef, child->targetlist);

		keys = lappend_int(keys, tle->resno);
		equal = lappend_oid(equal, get_opcode(group->eqop));
		collations = lappend_oid(collations, exprCollation((Node *) tle->expr));
	}
	foreach(lc, path->path.pathtarget->exprs)
	{
		Expr	   *e = lfirst(lc);
		TargetEntry *input = tlist_member(e, child->targetlist);

		WindowFunc *w = input ? NULL : (WindowFunc *) e;
		TargetEntry *arg = w && w->args ? tlist_member(linitial(w->args), child->targetlist) : NULL;

		if (w && w->args && !arg)
			elog(ERROR, "streaming window argument missing from input");
		functions = lappend_oid(functions, w ? w->winfnoid : InvalidOid);
		arguments = lappend_int(arguments, arg ? arg->resno : 0);
		outputs = lappend_int(outputs, input ? input->resno : 0);
		scan->custom_scan_tlist = lappend(scan->custom_scan_tlist,
			makeTargetEntry(copyObject(e), list_length(outputs), NULL, false));
	}
	scan->scan.plan.targetlist = tlist;
	scan->scan.plan.lefttree = child;
	scan->custom_private = list_make5(keys, equal, collations, outputs,
		list_make4(functions, arguments, lsecond(path->custom_private), makeInteger(list_length(partkeys))));
	scan->methods = vexec_stream_window_methods();
	return &scan->scan.plan;
}

static bool
peer_rank(Oid function)
{
	return function == F_RANK_ || function == F_DENSE_RANK_;
}

/* After setrefs, the scan descriptor is used only for types and EXPLAIN.
 * Core deparses an actual WindowFunc only in a WindowAgg's namespace.
 * Describe the computed columns as their calls and print the frame on
 * the node. References forwarded from a lower window follow its child. */
void
vexec_stream_window_finish(CustomScan *scan)
{
	List	   *outputs = lfourth(scan->custom_private);
	ListCell   *lc;

	foreach(lc, scan->custom_scan_tlist)
	{
		TargetEntry *tle = lfirst(lc);
		int			attno = list_nth_int(outputs, foreach_current_index(lc));

		if (attno)
			tle->expr = (Expr *) makeVarFromTargetEntry(OUTER_VAR,
				get_tle_by_resno(scan->scan.plan.lefttree->targetlist, attno));
		else if (!((WindowFunc *) tle->expr)->winagg)
			tle->expr = (Expr *) makeFuncExpr(((WindowFunc *) tle->expr)->winfnoid, INT8OID, NIL, InvalidOid,
											 InvalidOid, COERCE_EXPLICIT_CALL);
		else
		{
			Aggref	   *count = makeNode(Aggref);

			WindowFunc *w = (WindowFunc *) tle->expr;
			int arg = list_nth_int(lsecond((List *) list_nth(scan->custom_private, 4)), foreach_current_index(lc));

			count->aggfnoid = w->winfnoid;
			if (arg)
			{
				Var *v = makeVarFromTargetEntry(OUTER_VAR, get_tle_by_resno(scan->scan.plan.lefttree->targetlist, arg));
				count->args = list_make1(makeTargetEntry((Expr *) v, 1, NULL, false));
				count->aggargtypes = list_make1_oid(v->vartype);
			}
			count->aggtype = w->wintype;
			count->aggstar = w->winstar;
			count->aggkind = AGGKIND_NORMAL;
			tle->expr = (Expr *) count;
		}
	}
}

static const CustomPathMethods stream_path = {
	.CustomName = "StreamingWindow", .PlanCustomPath = stream_plan
};

static bool
streamable(WindowAggPath *wp, int *width, List **peer_keys)
{
	WindowClause *win = wp->winclause;
	int			frame = FRAMEOPTION_ROWS | FRAMEOPTION_END_CURRENT_ROW;
	int64		frame_bytes = 0;
	bool		found = false;
	ListCell   *lc;

	*peer_keys = NIL;
	if (wp->runCondition || wp->qual || win->endOffset)
		return false;
	*width = 0;
	if (win->startOffset)
	{
		Const *n = (Const *) win->startOffset;
		int64 offset;

		if (!IsA(n, Const) || n->constisnull || n->consttype != INT8OID ||
			(win->frameOptions & (frame | FRAMEOPTION_START_OFFSET_PRECEDING)) !=
			(frame | FRAMEOPTION_START_OFFSET_PRECEDING) || (win->frameOptions & FRAMEOPTION_EXCLUSION))
			return false;
		offset = DatumGetInt64(n->constvalue);
		if (offset < 0 || offset >= PG_INT32_MAX)
			return false;
		*width = (int) offset + 1;
	}
	foreach(lc, wp->path.pathtarget->exprs)
	{
		WindowFunc *f = (WindowFunc *) lfirst(lc);

		if (list_member(wp->subpath->pathtarget->exprs, f))
			continue;
		if (!IsA(f, WindowFunc) || f->winref != win->winref || f->aggfilter ||
			f->ignore_nulls != NO_NULLTREATMENT)
			return false;
		if (peer_rank(f->winfnoid))
		{
			if (!vexec_kernel_permitted(f->winfnoid))
				return false;
			*peer_keys = win->orderClause;
		}
		else if (f->winfnoid != F_ROW_NUMBER)
		{
			if ((win->frameOptions & frame) != frame || (win->frameOptions & FRAMEOPTION_EXCLUSION) ||
				(!*width && !(win->frameOptions & FRAMEOPTION_START_UNBOUNDED_PRECEDING)))
				return false;
			if (f->winfnoid != F_COUNT_ || !f->winstar)
			{
				Size		entry_bytes;

				switch (f->winfnoid)
				{
					case F_MIN_INT4:
					case F_MAX_INT4:
						entry_bytes = sizeof(ExtremumEntry);
						break;
					case F_SUM_INT4:
						entry_bytes = sizeof(int32) + sizeof(bool);
						break;
					case F_COUNT_ANY:
						entry_bytes = sizeof(bool);
						break;
					default:
						return false;
				}
				if ((!*width && f->winfnoid != F_COUNT_ANY) ||
					(Size) *width > MaxAllocSize / entry_bytes ||
					list_length(f->args) != 1 || !IsA(linitial(f->args), Var) ||
					!list_member(wp->subpath->pathtarget->exprs, linitial(f->args)))
					return false;
				frame_bytes += *width * entry_bytes;
				if (frame_bytes > work_mem * INT64CONST(1024))
					return false;
			}
		}
		found = true;
	}
	foreach(lc, list_concat_copy(win->partitionClause, *peer_keys))
	{
		SortGroupClause *g = lfirst(lc);
		PathTarget *target = wp->subpath->pathtarget;
		Expr	   *e = NULL;
		ListCell   *tc;

		foreach(tc, target->exprs)
			if (get_pathtarget_sortgroupref(target, foreach_current_index(tc)) == g->tleSortGroupRef)
			{
				e = lfirst(tc);
				break;
			}

		if (!e || g->eqop >= FirstNormalObjectId || !get_typbyval(exprType((Node *) e)) ||
			(foreach_current_index(lc) >= list_length(win->partitionClause) &&
			 exprType((Node *) e) >= FirstNormalObjectId))
			return false;
	}
	return found;
}

void
vexec_consider_stream_window(PlannerInfo *root, RelOptInfo *rel, VexecPlanState *ps)
{
	List	   *paths = NIL;
	ListCell   *lc;

	if (ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE)
		return;
	foreach(lc, rel->pathlist)
	{
		WindowAggPath *wp = lfirst(lc);
		CustomPath *p;
		Path *input;
		int width;
		List *peer_keys;

		if (!IsA(wp, WindowAggPath) || !streamable(wp, &width, &peer_keys))
			continue;
		input = vexec_packed_sort_path(root, wp->subpath);
		if (!input)
			input = wp->subpath;
		p = makeNode(CustomPath);
		p->path.pathtype = T_CustomScan;
		p->path.parent = rel;
		p->path.pathtarget = wp->path.pathtarget;
		p->path.rows = wp->path.rows;
		p->path.pathkeys = wp->path.pathkeys;
		p->path.disabled_nodes = input->disabled_nodes;
		p->path.startup_cost = input->startup_cost;
		p->path.total_cost = input->total_cost + cpu_operator_cost *
			(1 + list_length(wp->winclause->partitionClause) + list_length(peer_keys)) * wp->path.rows;
		p->custom_paths = list_make1(input);
		p->custom_private = list_make3(wp->winclause->partitionClause, makeInteger(width), peer_keys);
		p->methods = &stream_path;
		paths = lappend(paths, p);
	}
	if (paths)
		ps->sorts_built = true;
	foreach(lc, paths)
		add_path(rel, (Path *) lfirst(lc));
}

static void
stream_begin(CustomScanState *css, EState *estate, int flags)
{
	StreamState *s = (StreamState *) css;
	List	   *priv = ((CustomScan *) css->ss.ps.plan)->custom_private;
	List	   *keys = linitial(priv);
	List	   *spec = list_nth(priv, 4);

	outerPlanState(css) = ExecInitNode(outerPlan(css->ss.ps.plan), estate, flags);
	/* Foreign inputs may arrive ordered by the wrapper or by our local
	 * VecSort. Borrow their columns through the full partition scan. */
	if (vexec_is_vector_state(outerPlanState(css)) &&
		vexec_node_batchable((VexecNode *) outerPlanState(css)))
	{
		Plan	   *input = outerPlan(css->ss.ps.plan);

		if (castNode(CustomScan, input)->methods == vexec_sort_methods())
			input = outerPlan(input);
		if (input && IsA(input, CustomScan) &&
			((CustomScan *) input)->methods == vexec_foreign_methods())
			s->vector = (VexecNode *) outerPlanState(css);
	}
	s->nkeys = list_length(keys);
	s->npartkeys = list_length(spec) > 3 ? intVal(lfourth(spec)) : s->nkeys;
	s->outputs = lfourth(priv);
	s->width = intVal(lthird(spec));
	s->aggs = palloc0(sizeof(StreamAggregate) * list_length(s->outputs));
	for (int i = 0; i < list_length(s->outputs); i++)
	{
		StreamAggregate *a = &s->aggs[i];
		a->function = list_nth_oid(linitial(spec), i);
		a->argument = list_nth_int(lsecond(spec), i);
		vexec_check_execute(a->function, GetUserId());
		s->ranks |= peer_rank(a->function);
		if (a->function == F_MIN_INT4 || a->function == F_MAX_INT4)
			a->deque = palloc_array(ExtremumEntry, s->width);
		else if (s->width && a->argument)
		{
			a->present = palloc0(sizeof(bool) * s->width);
			if (a->function == F_SUM_INT4)
				a->values = palloc0(sizeof(int32) * s->width);
		}
	}
	s->keys = palloc(sizeof(AttrNumber) * Max(s->nkeys, 1));
	s->equal = palloc(sizeof(FmgrInfo) * Max(s->nkeys, 1));
	s->collations = palloc(sizeof(Oid) * Max(s->nkeys, 1));
	s->previous = palloc0(sizeof(Datum) * Max(s->nkeys, 1));
	s->nulls = palloc0(sizeof(bool) * Max(s->nkeys, 1));
	for (int i = 0; i < s->nkeys; i++)
	{
		Oid			eqfn = list_nth_oid(lsecond(priv), i);

		vexec_check_execute(eqfn, GetUserId());
		s->keys[i] = list_nth_int(keys, i);
		s->collations[i] = list_nth_oid(lthird(priv), i);
		fmgr_info(eqfn, &s->equal[i]);
	}
}

/* Entries are ordered by value, best first. Each is inserted and removed once. */
static Datum
frame_extremum(StreamAggregate *a, int width, int slot, Datum input, bool *isnull)
{
	if (a->length && a->deque[a->head].slot == slot)
	{
		a->head = (a->head + 1) % width;
		a->length--;
	}
	if (!*isnull)
	{
		int32		value = DatumGetInt32(input);
		int			tail;

		while (a->length)
		{
			tail = (a->head + a->length - 1) % width;
			if (a->function == F_MIN_INT4 ? a->deque[tail].value < value : a->deque[tail].value > value)
				break;
			a->length--;
		}
		tail = (a->head + a->length) % width;
		a->deque[tail] = (ExtremumEntry) {value, slot};
		a->length++;
	}
	*isnull = (a->length == 0);
	return *isnull ? (Datum) 0 : Int32GetDatum(a->deque[a->head].value);
}

/* A NULL slot denotes a lane of the borrowed batch. */
static inline Datum
stream_value(StreamState *s, TupleTableSlot *slot, int row, int att, bool *isnull)
{
	if (slot)
		return slot_getattr(slot, att, isnull);
	return vexec_vec_datum(s->batch, &s->batch->cols[att - 1], row, isnull);
}

/* The child is already ordered. Save each by-value key even after the
 * first mismatch, so the next comparison sees the complete preceding row. */
static inline bool
same_keys(StreamState *s, TupleTableSlot *slot, int row, int first, int end, bool same)
{
	for (int k = first; k < end; k++)
	{
		bool		isnull;
		Datum		v = stream_value(s, slot, row, s->keys[k], &isnull);

		if (same)
			same = isnull == s->nulls[k] &&
				(isnull || DatumGetBool(FunctionCall2Coll(&s->equal[k], s->collations[k], v, s->previous[k])));
		s->previous[k] = v;
		s->nulls[k] = isnull;
	}
	return same;
}

/* Advance a partition once per selected lane. Store computed values in
 * batch columns, or in the scan slot when consuming a single row. */
static void
advance_window(StreamState *s, TupleTableSlot *slot, int row, TupleTableSlot *scan)
{
	bool		same = s->position != 0;
	ListCell   *lc;

	same = same_keys(s, slot, row, 0, s->npartkeys, same);
	s->position = same ? s->position + 1 : 1;
	if (s->ranks && !same_keys(s, slot, row, s->npartkeys, s->nkeys, same))
	{
		s->rank = s->position;
		s->dense_rank = same ? s->dense_rank + 1 : 1;
	}
	foreach(lc, s->outputs)
	{
		int			i = foreach_current_index(lc);
		StreamAggregate *a = &s->aggs[i];
		int64		result = s->position;
		bool	   *null;
		Datum	   *out;

		if (lfirst_int(lc))
			continue;
		null = scan ? &scan->tts_isnull[i] : &a->nulls[row];
		out = scan ? &scan->tts_values[i] : &a->results[row];
		*null = false;
		if (a->argument)
		{
			bool		isnull;
			Datum		v = stream_value(s, slot, row, a->argument, &isnull);
			int			at = s->width ? (s->position - 1) % s->width : 0;
			int32		value = !isnull && a->function == F_SUM_INT4 ? DatumGetInt32(v) : 0;

			if (a->deque)
			{
				if (!same)
					a->head = a->length = 0;
				*out = frame_extremum(a, s->width, at, v, &isnull);
				*null = isnull;
				continue;
			}
			if (!same)
				a->sum = a->count = 0;
			if (s->width && s->position > s->width && a->present[at])
			{
				a->count--;
				if (a->values)
					a->sum -= a->values[at];
			}
			if (s->width)
			{
				a->present[at] = !isnull;
				if (a->values)
					a->values[at] = value;
			}
			a->count += !isnull;
			/* A bounded frame holds at most INT32_MAX int4 values. */
			a->sum += value;
			result = a->function == F_SUM_INT4 ? a->sum : a->count;
			*null = a->function == F_SUM_INT4 && !a->count;
		}
		else if (a->function == F_RANK_)
			result = s->rank;
		else if (a->function == F_DENSE_RANK_)
			result = s->dense_rank;
		else if (a->function == F_COUNT_ && s->width)
			result = Min(s->position, s->width);
		*out = Int64GetDatum(result);
	}
}

/* Positions, peer comparisons and bounded frames carry over across
 * batches. Never advance past a row awaiting PostgreSQL evaluation. */
static bool
read_window_batch(StreamState *s)
{
	VexecNode  *child = s->vector;
	VexecBatch *b = vexec_next_batch(outerPlanState(&s->css));
	ListCell   *lc;

	s->batch = b;
	if (!b)
		return false;
	s->batches++;
	s->next = 0;
	s->precomputed = !(child->redo && vexec_bits_any(child->redo, b->nrows)) &&
		!(child->child_redo && vexec_bits_any(child->child_redo, b->nrows));
	if (!s->precomputed)
		return true;
	foreach(lc, s->outputs)
	{
		StreamAggregate *a = &s->aggs[foreach_current_index(lc)];

		if (!lfirst_int(lc))
		{
			a->results = vexec_batch_alloc(b, sizeof(Datum) * b->nrows);
			a->nulls = vexec_batch_alloc(b, sizeof(bool) * b->nrows);
		}
	}
	for (int row = 0; row < b->nrows; ++row)
		if (!b->selection || vexec_bit(b->selection, row))
			advance_window(s, NULL, row, NULL);
	return true;
}

static TupleTableSlot *
stream_exec(CustomScanState *css)
{
	StreamState *s = (StreamState *) css;
	TupleTableSlot *slot = NULL;
	TupleTableSlot *scan = css->ss.ss_ScanTupleSlot;
	ExprContext *ec = css->ss.ps.ps_ExprContext;
	int			row = 0;
	ListCell   *lc;

	if (!s->vector)
	{
		slot = ExecProcNode(outerPlanState(css));
		if (TupIsNull(slot))
			return ExecClearTuple(css->ss.ps.ps_ResultTupleSlot);
	}
	else
	{
		for (;;)
		{
			if ((!s->batch || s->next == s->batch->nrows) && !read_window_batch(s))
				return ExecClearTuple(css->ss.ps.ps_ResultTupleSlot);
			row = s->next++;
			if (!s->precomputed &&
				((s->vector->redo && vexec_bit(s->vector->redo, row)) ||
				 (s->vector->child_redo && vexec_bit(s->vector->child_redo, row))))
			{
				slot = vexec_resolve_row(s->vector, row);
				if (!slot)
					continue;
			}
			else if (s->batch->selection && !vexec_bit(s->batch->selection, row))
				continue;
			break;
		}
	}
	ResetExprContext(ec);
	ExecClearTuple(scan);
	if (!s->precomputed)
		advance_window(s, slot, row, scan);
	foreach(lc, s->outputs)
	{
		int			i = foreach_current_index(lc);
		int			attno = lfirst_int(lc);

		if (attno)
			scan->tts_values[i] = stream_value(s, slot, row, attno, &scan->tts_isnull[i]);
		else if (s->precomputed)
		{
			scan->tts_values[i] = s->aggs[i].results[row];
			scan->tts_isnull[i] = s->aggs[i].nulls[row];
		}
	}
	ExecStoreVirtualTuple(scan);
	ec->ecxt_scantuple = scan;
	return css->ss.ps.ps_ProjInfo ? ExecProject(css->ss.ps.ps_ProjInfo) :
		ExecCopySlot(css->ss.ps.ps_ResultTupleSlot, scan);
}

static void
stream_rescan(CustomScanState *css)
{
	StreamState *s = (StreamState *) css;

	s->position = 0;
	s->batch = NULL;
	s->next = 0;
	s->precomputed = false;
	if (!outerPlanState(css)->chgParam)
		ExecReScan(outerPlanState(css));
}

static void
stream_end(CustomScanState *css)
{
	ExecEndNode(outerPlanState(css));
}

static void
stream_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	StreamState *s = (StreamState *) css;
	if (s->vector)
	{
		ExplainPropertyText("Window Input", "batches", es);
		if (es->analyze)
			ExplainPropertyInteger("Window Batches", NULL, s->batches, es);
	}
	if (s->ranks)
		ExplainPropertyInteger("Rank Peer Keys", NULL, s->nkeys - s->npartkeys, es);
	if (s->width)
		ExplainPropertyInteger("Window Frame Rows", NULL, s->width, es);
	else if (!s->ranks)
		ExplainPropertyText("Calculation", "running aggregates within each partition", es);
}

static const CustomExecMethods stream_exec_methods = {
	.CustomName = "StreamingWindow", .BeginCustomScan = stream_begin, .ExecCustomScan = stream_exec,
	.ReScanCustomScan = stream_rescan, .EndCustomScan = stream_end, .ExplainCustomScan = stream_explain
};

static void
stream_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	const StreamState *s = (const StreamState *) ps;

	attrs->add_int(attrs, "vexec.streaming_window.partition_keys", s->npartkeys);
	attrs->add_bool(attrs, "vexec.streaming_window.ranks", s->ranks);
	if (s->ranks)
		attrs->add_int(attrs, "vexec.streaming_window.peer_keys", s->nkeys - s->npartkeys);
	if (s->width > 0)
		attrs->add_int(attrs, "vexec.streaming_window.frame_rows", s->width);
}

void
vexec_stream_window_report_install(void)
{
	pg_otel_probe_register_node_reporter(&stream_exec_methods, stream_report,
										 PG_OTEL_PROBE_ABORT_SAFE);
}

static Node *
stream_create(CustomScan *scan)
{
	StreamState *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->css.methods = &stream_exec_methods;
	return (Node *) s;
}

const CustomScanMethods *
vexec_stream_window_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "StreamingWindow", .CreateCustomScanState = stream_create
	};

	return &methods;
}
