/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Streaming windows over contiguous, internally ordered partitions. */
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
#include "optimizer/tlist.h"
#include "parser/parsetree.h"
#include "utils/datum.h"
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
	ExprState  *filter;
	FmgrInfo	filter_fn;
	Oid			filter_collation;
	AttrNumber	filter_left;
	AttrNumber	filter_right;
	Const	   *lag_default;
	Datum		previous;
	Datum		retired;		/* previous result lives until the next call */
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
	VexecNode	node;
	int		   *projection;		/* result column -> scan tuple column */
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
	bool	   *text_keys;
	List	   *outputs;
	int			width;
	StreamAggregate *aggs;
	VexecNode  *vector;
	VexecBatch *batch;
	int			next;
	int64		batches;
	bool		precomputed;
} StreamState;

static bool
lag_one(Oid function)
{
	return function == F_LAG_ANYELEMENT || function == F_LAG_ANYELEMENT_INT4 ||
		function == F_LAG_ANYCOMPATIBLE_INT4_ANYCOMPATIBLE;
}

static Plan *
stream_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path, List *tlist,
			List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);
	Plan	   *child = linitial(children);
	List	   *outputs = NIL;
	List	   *functions = NIL;
	List	   *options = NIL;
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
		WindowFunc *w;
		TargetEntry *arg;
		Node	   *option = NULL;

		/* Leave constants (including pruned subquery outputs) to the
		 * projection instead of treating them as input columns. */
		if (IsA(e, Const))
			continue;
		w = input ? NULL : (WindowFunc *) e;
		arg = w && w->args ? tlist_member(linitial(w->args), child->targetlist) : NULL;
		if (w && w->aggfilter)
		{
			OpExpr	   *op = copyObject((OpExpr *) w->aggfilter);
			ListCell   *ac;

			foreach(ac, op->args)
			{
				TargetEntry *tle = tlist_member(lfirst(ac), child->targetlist);

				if (!tle)
					elog(ERROR, "streaming window filter missing from input");
				lfirst(ac) = makeVarFromTargetEntry(OUTER_VAR, tle);
			}
			option = (Node *) op;
		}
		else if (w && lag_one(w->winfnoid) && list_length(w->args) == 3)
			option = copyObject(lthird(w->args));
		options = lappend(options, option);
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
		list_make5(functions, arguments, lsecond(path->custom_private), makeInteger(list_length(partkeys)), options));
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
	List	   *spec = list_nth(scan->custom_private, 4);
	ListCell   *lc;

	foreach(lc, scan->custom_scan_tlist)
	{
		TargetEntry *tle = lfirst(lc);
		int			attno = list_nth_int(outputs, foreach_current_index(lc));

		if (attno)
			tle->expr = (Expr *) makeVarFromTargetEntry(OUTER_VAR,
				get_tle_by_resno(scan->scan.plan.lefttree->targetlist, attno));
		else if (!((WindowFunc *) tle->expr)->winagg)
		{
			WindowFunc *w = (WindowFunc *) tle->expr;
			List	   *args = copyObject(w->args);

			if (args)
			{
				int arg = list_nth_int(lsecond(spec), foreach_current_index(lc));

				linitial(args) = makeVarFromTargetEntry(OUTER_VAR,
					get_tle_by_resno(outerPlan(scan)->targetlist, arg));
			}
			tle->expr = (Expr *) makeFuncExpr(w->winfnoid, w->wintype, args, w->wincollid,
											 w->inputcollid, COERCE_EXPLICIT_CALL);
		}
		else
		{
			Aggref	   *count = makeNode(Aggref);

			WindowFunc *w = (WindowFunc *) tle->expr;
			int arg = list_nth_int(lsecond(spec), foreach_current_index(lc));

			count->aggfnoid = w->winfnoid;
			if (arg)
			{
				Var *v = makeVarFromTargetEntry(OUTER_VAR, get_tle_by_resno(scan->scan.plan.lefttree->targetlist, arg));
				count->args = list_make1(makeTargetEntry((Expr *) v, 1, NULL, false));
				count->aggargtypes = list_make1_oid(v->vartype);
			}
			if (w->aggfilter)
				count->aggfilter = list_nth((List *) list_nth(spec, 4), foreach_current_index(lc));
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
	bool		text_window = false;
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

		if (IsA(f, Const) || list_member(wp->subpath->pathtarget->exprs, f))
			continue;
		if (!IsA(f, WindowFunc) || f->winref != win->winref ||
			f->ignore_nulls != NO_NULLTREATMENT)
			return false;
		if (f->aggfilter)
		{
			OpExpr *op = (OpExpr *) f->aggfilter;

			text_window = true;

			if (f->winfnoid != F_COUNT_ || !f->winstar || *width ||
				!IsA(op, OpExpr) || op->opno >= FirstNormalObjectId ||
				(op->opfuncid != F_TEXTNE && op->opfuncid != F_TEXTEQ) ||
				!vexec_kernel_permitted(F_COUNT_))
				return false;
			foreach_ptr(Expr, arg, op->args)
				if (!IsA(arg, Var) || !list_member(wp->subpath->pathtarget->exprs, arg))
					return false;
		}
		if (lag_one(f->winfnoid))
		{
			Const *offset = list_length(f->args) > 1 ? (Const *) lsecond(f->args) : NULL;

			text_window = true;
			if (f->wintype != TEXTOID || !IsA(linitial(f->args), Var) ||
				exprType(linitial(f->args)) != TEXTOID ||
				!list_member(wp->subpath->pathtarget->exprs, linitial(f->args)) ||
				(offset && (!IsA(offset, Const) || offset->constisnull ||
							offset->consttype != INT4OID || DatumGetInt32(offset->constvalue) != 1)) ||
				(list_length(f->args) == 3 && !IsA(lthird(f->args), Const)) ||
				!vexec_kernel_permitted(f->winfnoid))
				return false;
		}
		else if (peer_rank(f->winfnoid))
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

		/* Limit by-reference partition keys to text navigation and
		 * filtered counts. Peer keys must still be passed by value. */
		if (!e || g->eqop >= FirstNormalObjectId ||
			(!get_typbyval(exprType((Node *) e)) &&
			 (!text_window || foreach_current_index(lc) >= list_length(win->partitionClause) ||
			  exprType((Node *) e) != TEXTOID || get_opcode(g->eqop) != F_TEXTEQ ||
			  !vexec_kernel_permitted(F_TEXTEQ))) ||
			(foreach_current_index(lc) >= list_length(win->partitionClause) &&
			 exprType((Node *) e) >= FirstNormalObjectId))
			return false;
	}
	return found;
}

Path *
vexec_stream_window_path(PlannerInfo *root, WindowAggPath *wp, bool packed_only)
{
	CustomPath *p;
	Path	   *input;
	int			width;
	List	   *peer_keys;

	if (!streamable(wp, &width, &peer_keys))
		return NULL;
	input = vexec_packed_sort_path(root, wp->subpath);
	if (!input && packed_only)
		return NULL;
	if (!input)
		input = wp->subpath;
	p = makeNode(CustomPath);
	p->path.pathtype = T_CustomScan;
	p->path.parent = wp->path.parent;
	p->path.pathtarget = wp->path.pathtarget;
	p->path.rows = wp->path.rows;
	p->path.pathkeys = input->pathkeys;
	p->path.disabled_nodes = input->disabled_nodes;
	p->path.startup_cost = input->startup_cost;
	p->path.total_cost = input->total_cost + cpu_operator_cost *
		(1 + list_length(wp->winclause->partitionClause) + list_length(peer_keys)) * wp->path.rows;
	p->custom_paths = list_make1(input);
	p->custom_private = list_make3(wp->winclause->partitionClause, makeInteger(width), peer_keys);
	p->methods = &stream_path;
	return &p->path;
}

static VexecBatch *stream_output(VexecNode *node);

/* setrefs has numbered the window's actual outputs in custom_scan_tlist.
 * A plain reorder, including repeated columns, can borrow child vectors.
 * Leave arbitrary target expressions and quals to PostgreSQL. */
static void
bind_output(StreamState *s)
{
	VexecNode  *node = &s->node;
	PlanState  *ps = &node->css.ss.ps;
	TupleDesc	desc = ExecGetResultType(ps);
	VexecType **types;

	if (!s->vector || ps->qual || !desc->natts || desc->natts > MaxTupleAttributeNumber ||
		desc->natts != list_length(ps->plan->targetlist))
		return;
	types = palloc_array(VexecType *, desc->natts);
	s->projection = palloc_array(int, desc->natts);
	foreach_node(TargetEntry, te, ps->plan->targetlist)
	{
		int			i = foreach_current_index(te);
		Form_pg_attribute att = TupleDescAttr(desc, i);
		Var		   *v = (Var *) te->expr;

		if (!IsA(v, Var) || v->varno != INDEX_VAR || v->varattno <= 0 ||
			v->varattno > list_length(s->outputs) || att->attisdropped ||
			att->atttypid != v->vartype || att->atttypmod != v->vartypmod ||
			get_typtype(att->atttypid) == TYPTYPE_PSEUDO)
			return;
		s->projection[i] = v->varattno - 1;
		types[i] = vexec_type_make(att->atttypid, att->atttypmod, att->attcollation);
	}
	node->out = vexec_batch_create(node->mcxt, desc->natts, types);
	node->next_out = stream_output;
}

static void
stream_begin(CustomScanState *css, EState *estate, int flags)
{
	StreamState *s = (StreamState *) css;
	List	   *priv = ((CustomScan *) css->ss.ps.plan)->custom_private;
	List	   *keys = linitial(priv);
	List	   *spec = list_nth(priv, 4);

	vexec_node_begin(&s->node, estate);
	outerPlanState(css) = ExecInitNode(outerPlan(css->ss.ps.plan), estate, flags);
	if (vexec_is_vector_state(outerPlanState(css)) &&
		vexec_node_batchable((VexecNode *) outerPlanState(css)))
		s->vector = (VexecNode *) outerPlanState(css);
	s->nkeys = list_length(keys);
	s->npartkeys = list_length(spec) > 3 ? intVal(lfourth(spec)) : s->nkeys;
	s->outputs = lfourth(priv);
	s->width = intVal(lthird(spec));
	s->aggs = palloc0(sizeof(StreamAggregate) * list_length(s->outputs));
	for (int i = 0; i < list_length(s->outputs); i++)
	{
		StreamAggregate *a = &s->aggs[i];
		Node	   *option = list_nth((List *) list_nth(spec, 4), i);

		a->function = list_nth_oid(linitial(spec), i);
		a->argument = list_nth_int(lsecond(spec), i);
		vexec_check_execute(a->function, GetUserId());
		s->ranks |= peer_rank(a->function);
		if (lag_one(a->function))
		{
			a->lag_default = (Const *) option;
			continue;
		}
		if (option)
		{
			OpExpr	   *op = castNode(OpExpr, option);

			/* streamable checked two text columns and = or <>. Let
			 * ExecInitQual check function permissions for both modes. */
			a->filter = ExecInitQual(list_make1(option), &css->ss.ps);
			fmgr_info(op->opfuncid, &a->filter_fn);
			a->filter_collation = op->inputcollid;
			a->filter_left = linitial_node(Var, op->args)->varattno;
			a->filter_right = lsecond_node(Var, op->args)->varattno;
		}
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
	s->text_keys = palloc0_array(bool, Max(s->nkeys, 1));
	s->previous = palloc0(sizeof(Datum) * Max(s->nkeys, 1));
	s->nulls = palloc0(sizeof(bool) * Max(s->nkeys, 1));
	for (int i = 0; i < s->nkeys; i++)
	{
		Oid			eqfn = list_nth_oid(lsecond(priv), i);

		vexec_check_execute(eqfn, GetUserId());
		s->keys[i] = list_nth_int(keys, i);
		s->text_keys[i] = TupleDescAttr(ExecGetResultType(outerPlanState(css)),
										  s->keys[i] - 1)->atttypid == TEXTOID;
		s->collations[i] = list_nth_oid(lthird(priv), i);
		fmgr_info(eqfn, &s->equal[i]);
	}
	bind_output(s);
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

/* A parent can change or reset its working context between calls. */
static inline Datum
save_text(StreamState *s, Datum value)
{
	MemoryContext old = MemoryContextSwitchTo(s->node.css.ss.ps.state->es_query_cxt);
	Datum		copy = datumCopy(value, false, -1);

	MemoryContextSwitchTo(old);
	return copy;
}

/* Own by-reference keys across child calls, including batch boundaries.
 * Once a key differs, replace the remaining keys as well. */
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
		if (!same)
		{
			if (s->text_keys[k])
			{
				if (s->previous[k])
					pfree(DatumGetPointer(s->previous[k]));
				v = isnull ? (Datum) 0 : save_text(s, v);
			}
			s->previous[k] = v;
			s->nulls[k] = isnull;
		}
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
		if (lag_one(a->function))
		{
			bool		isnull;
			Datum		v = stream_value(s, slot, row, a->argument, &isnull);

			if (scan)
			{
				if (a->retired)
					pfree(DatumGetPointer(a->retired));
				a->retired = a->previous;
			}
			if (same)
			{
				*out = a->previous;
				*null = !a->previous;
			}
			else
			{
				*null = !a->lag_default || a->lag_default->constisnull;
				*out = *null ? (Datum) 0 : a->lag_default->constvalue;
			}
			a->previous = isnull ? (Datum) 0 : scan ? save_text(s, v) : v;
			continue;
		}
		if (a->filter)
		{
			if (!same)
				a->count = 0;
			if (slot)
			{
				ExprContext *ec = s->node.css.ss.ps.ps_ExprContext;

				ec->ecxt_outertuple = slot;
				a->count += ExecQual(a->filter, ec);
			}
			else
			{
				bool		nl,
							nr;
				Datum		left = stream_value(s, NULL, row, a->filter_left, &nl);
				Datum		right = stream_value(s, NULL, row, a->filter_right, &nr);

				if (!nl && !nr)
					a->count += DatumGetBool(FunctionCall2Coll(&a->filter_fn, a->filter_collation,
															 left, right));
			}
			result = a->count;
		}
		else if (a->argument)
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
	VexecBatch *b = vexec_next_batch(outerPlanState(&s->node.css));
	ListCell   *lc;

	s->batch = b;
	if (!b)
		return false;
	s->batches++;
	s->node.stats.batches++;
	s->node.stats.rows_in += b->nrows;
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
			if (lag_one(a->function))
			{
				/* The first lane can refer to the previous batch's
				 * carry until this entire batch has been consumed. */
				if (a->retired)
					pfree(DatumGetPointer(a->retired));
				a->retired = a->previous;
			}
		}
	}
	for (int row = 0; row < b->nrows; ++row)
		if (!b->selection || vexec_bit(b->selection, row))
			advance_window(s, NULL, row, NULL);
	/* All interior lag results borrow the input batch. Own only the
	 * last selected value for the next call (also across empty batches). */
	foreach(lc, s->outputs)
	{
		StreamAggregate *a = &s->aggs[foreach_current_index(lc)];

		if (lag_one(a->function) && a->previous)
			a->previous = save_text(s, a->previous);
	}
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

	s->node.ran = true;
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

/* Hand a complete batch to vector parents, including Arrow egress.
 * Child columns are borrowed through the next pull. Publish selected
 * lanes in order and materialize only the computed window columns. */
static VexecBatch *
stream_output(VexecNode *node)
{
	StreamState *s = (StreamState *) node;
	VexecBatch *out = node->out;

	for (;;)
	{
		VexecBatch *b;

		vexec_batch_reset(out);
		if ((!s->batch || s->next == s->batch->nrows) && !read_window_batch(s))
			return NULL;
		b = s->batch;
		if (!s->precomputed || s->next)
		{
			/* A kernel deferred a row to PostgreSQL. Resolve one
			 * visible result at a time so a parent LIMIT still stops
			 * before a subsequent error. */
			TupleTableSlot *slot = stream_exec(&node->css);

			if (TupIsNull(slot))
				return NULL;
			vexec_batch_begin_rows_limit(out, 1);
			vexec_batch_add_slot(out, slot, NULL);
			vexec_batch_apply_config(out, &node->layout);
			return out;
		}
		s->next = b->nrows;
		if (!vexec_batch_selected(b))
			continue;
		out->nrows = b->nrows;
		out->selection = b->selection;
		for (int i = 0; i < out->ncols; i++)
		{
			int			index = s->projection[i];
			int			att = list_nth_int(s->outputs, index);
			VexecVec   *v = &out->cols[i];
			StreamAggregate *a = &s->aggs[index];

			if (att)
				*v = b->cols[att - 1];
			else
			{
				VexecShape	shape;

				vexec_type_build_shape(v->type, &shape);
				vexec_vec_init(out, v, &shape, b->nrows);
				for (int j = 0; j < b->nrows; ++j)
					if (!b->selection || vexec_bit(b->selection, j))
						vexec_vec_write_build(out, v, j, &a->results[j], a->nulls[j]);
			}
		}
		vexec_batch_compact(out);
		vexec_batch_apply_config_keep_bytes(out, &node->layout);
		return out;
	}
}

static void
stream_rescan(CustomScanState *css)
{
	StreamState *s = (StreamState *) css;

	vexec_node_rescan(&s->node);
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
	vexec_node_end((VexecNode *) css);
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
	if (es->analyze && s->node.stats.batches_out)
		ExplainPropertyInteger("Window Output Batches", NULL, s->node.stats.batches_out, es);
	if (s->ranks)
		ExplainPropertyInteger("Rank Peer Keys", NULL, s->nkeys - s->npartkeys, es);
	if (s->width)
		ExplainPropertyInteger("Window Frame Rows", NULL, s->width, es);
	else if (!s->ranks)
	{
		bool		lag = false;

		for (int i = 0; i < list_length(s->outputs); ++i)
			lag |= lag_one(s->aggs[i].function);
		if (lag && s->vector)
			ExplainPropertyText("Window Navigation", "lag with one carry per batch", es);
		else
			ExplainPropertyText("Calculation", "running aggregates within each partition", es);
	}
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
	s->node.css.methods = &stream_exec_methods;
	s->node.kind = VEXEC_NODE_STREAM_WINDOW;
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
