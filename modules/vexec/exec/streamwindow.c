/* SPDX-License-Identifier: Apache-2.0 */
/* Running counts and row numbers over input already ordered by PostgreSQL. */
#include "postgres.h"

#include "catalog/pg_aggregate.h"
#include "catalog/pg_type_d.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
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
#include "exec/exec.h"
#include "plan/plan.h"

typedef struct StreamState
{
	CustomScanState css;
	int64		position;
	int			nkeys;
	AttrNumber *keys;
	FmgrInfo   *equal;
	Oid		   *collations;
	Datum	   *previous;
	bool	   *nulls;
	List	   *outputs;
} StreamState;

static Plan *
stream_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path, List *tlist,
			List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);
	Plan	   *child = linitial(children);
	List	   *outputs = NIL;
	List	   *keys = NIL;
	List	   *equal = NIL;
	List	   *collations = NIL;
	ListCell   *lc;

	foreach(lc, path->custom_private)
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

		if (!input && !IsA(e, WindowFunc))
			elog(ERROR, "streaming window input missing from child");
		outputs = lappend_int(outputs, input ? input->resno : 0);
		scan->custom_scan_tlist = lappend(scan->custom_scan_tlist,
			makeTargetEntry(copyObject(e), list_length(outputs), NULL, false));
	}
	scan->scan.plan.targetlist = tlist;
	scan->scan.plan.lefttree = child;
	scan->custom_private = list_make4(keys, equal, collations, outputs);
	scan->methods = vexec_stream_window_methods();
	return &scan->scan.plan;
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
		else if (((WindowFunc *) tle->expr)->winfnoid == F_ROW_NUMBER)
			tle->expr = (Expr *) makeFuncExpr(F_ROW_NUMBER, INT8OID, NIL, InvalidOid,
											 InvalidOid, COERCE_EXPLICIT_CALL);
		else
		{
			Aggref	   *count = makeNode(Aggref);

			count->aggfnoid = F_COUNT_;
			count->aggtype = INT8OID;
			count->aggstar = true;
			count->aggkind = AGGKIND_NORMAL;
			tle->expr = (Expr *) count;
		}
	}
}

static const CustomPathMethods stream_path = {
	.CustomName = "StreamingWindow", .PlanCustomPath = stream_plan
};

static bool
streamable(WindowAggPath *wp)
{
	WindowClause *win = wp->winclause;
	int			frame = FRAMEOPTION_ROWS | FRAMEOPTION_START_UNBOUNDED_PRECEDING | FRAMEOPTION_END_CURRENT_ROW;
	bool		found = false;
	ListCell   *lc;

	if (wp->runCondition || wp->qual || win->startOffset || win->endOffset)
		return false;
	foreach(lc, wp->path.pathtarget->exprs)
	{
		WindowFunc *f = (WindowFunc *) lfirst(lc);

		if (list_member(wp->subpath->pathtarget->exprs, f))
			continue;
		if (!IsA(f, WindowFunc) || f->winref != win->winref || f->aggfilter || f->args)
			return false;
		if (f->winfnoid != F_ROW_NUMBER &&
			(f->winfnoid != F_COUNT_ || !f->winstar || (win->frameOptions & frame) != frame ||
			 (win->frameOptions & FRAMEOPTION_EXCLUSION)))
			return false;
		found = true;
	}
	foreach(lc, win->partitionClause)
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

		if (!e || g->eqop >= FirstNormalObjectId || !get_typbyval(exprType((Node *) e)))
			return false;
	}
	return found;
}

void
vexec_consider_stream_window(RelOptInfo *rel, VexecPlanState *ps)
{
	List	   *paths = NIL;
	ListCell   *lc;

	if (ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE)
		return;
	foreach(lc, rel->pathlist)
	{
		WindowAggPath *wp = lfirst(lc);
		CustomPath *p;

		if (!IsA(wp, WindowAggPath) || !streamable(wp))
			continue;
		p = makeNode(CustomPath);
		p->path.pathtype = T_CustomScan;
		p->path.parent = rel;
		p->path.pathtarget = wp->path.pathtarget;
		p->path.rows = wp->path.rows;
		p->path.pathkeys = wp->path.pathkeys;
		p->path.disabled_nodes = wp->subpath->disabled_nodes;
		p->path.startup_cost = wp->subpath->startup_cost;
		p->path.total_cost = wp->subpath->total_cost + cpu_operator_cost *
			(1 + list_length(wp->winclause->partitionClause)) * wp->path.rows;
		p->custom_paths = list_make1(wp->subpath);
		p->custom_private = wp->winclause->partitionClause;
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

	outerPlanState(css) = ExecInitNode(outerPlan(css->ss.ps.plan), estate, flags);
	s->nkeys = list_length(keys);
	s->outputs = lfourth(priv);
	s->keys = palloc(sizeof(AttrNumber) * Max(s->nkeys, 1));
	s->equal = palloc(sizeof(FmgrInfo) * Max(s->nkeys, 1));
	s->collations = palloc(sizeof(Oid) * Max(s->nkeys, 1));
	s->previous = palloc0(sizeof(Datum) * Max(s->nkeys, 1));
	s->nulls = palloc0(sizeof(bool) * Max(s->nkeys, 1));
	for (int i = 0; i < s->nkeys; i++)
	{
		s->keys[i] = list_nth_int(keys, i);
		s->collations[i] = list_nth_oid(lthird(priv), i);
		fmgr_info(list_nth_oid(lsecond(priv), i), &s->equal[i]);
	}
}

static TupleTableSlot *
stream_exec(CustomScanState *css)
{
	StreamState *s = (StreamState *) css;
	TupleTableSlot *slot = ExecProcNode(outerPlanState(css));
	TupleTableSlot *scan = css->ss.ss_ScanTupleSlot;
	ExprContext *ec = css->ss.ps.ps_ExprContext;
	bool		same = s->position != 0;
	ListCell   *lc;

	if (TupIsNull(slot))
		return ExecClearTuple(css->ss.ps.ps_ResultTupleSlot);
	ResetExprContext(ec);
	for (int k = 0; k < s->nkeys; k++)
	{
		bool		isnull;
		Datum		v = slot_getattr(slot, s->keys[k], &isnull);

		if (same)
			same = isnull == s->nulls[k] &&
				(isnull || DatumGetBool(FunctionCall2Coll(&s->equal[k], s->collations[k], v, s->previous[k])));
		s->previous[k] = v;
		s->nulls[k] = isnull;
	}
	s->position = same ? s->position + 1 : 1;
	ExecClearTuple(scan);
	foreach(lc, s->outputs)
	{
		int			i = foreach_current_index(lc);
		int			attno = lfirst_int(lc);

		scan->tts_isnull[i] = false;
		scan->tts_values[i] = attno ? slot_getattr(slot, attno, &scan->tts_isnull[i]) : Int64GetDatum(s->position);
	}
	ExecStoreVirtualTuple(scan);
	ec->ecxt_scantuple = scan;
	return css->ss.ps.ps_ProjInfo ? ExecProject(css->ss.ps.ps_ProjInfo) :
		ExecCopySlot(css->ss.ps.ps_ResultTupleSlot, scan);
}

static void
stream_rescan(CustomScanState *css)
{
	((StreamState *) css)->position = 0;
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
	ExplainPropertyText("Calculation", "running row count within each partition", es);
}

static const CustomExecMethods stream_exec_methods = {
	.CustomName = "StreamingWindow", .BeginCustomScan = stream_begin, .ExecCustomScan = stream_exec,
	.ReScanCustomScan = stream_rescan, .EndCustomScan = stream_end, .ExplainCustomScan = stream_explain
};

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
