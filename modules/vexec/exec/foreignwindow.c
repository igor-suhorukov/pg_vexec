/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Ordered foreign windows. Retain only the rows needed by navigation.
 * The child can reuse its borrowed buffers after each batch. */
#include "postgres.h"

#include <math.h>

#include "catalog/pg_aggregate.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "common/int.h"
#include "utils/numeric.h"
#include "utils/array.h"
#include "utils/syscache.h"
#include "utils/tuplestore.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/clauses.h"
#include "optimizer/tlist.h"
#include "utils/lsyscache.h"
#include "plan/plan.h"
#include "utils/fmgroids.h"
#include "utils/memutils.h"

#include "vexec.h"
#include "vexec_resource.h"
#include "exec/exec.h"
#include "expr/kernel.h"

typedef struct FrameTotal
{
	int64		count;
	int64		sum;
	int32		extreme;
	Datum		state;
} FrameTotal;

typedef struct FrameKernel
{
	FmgrInfo	transition;
	FmgrInfo	final;
	bool		float_array;
} FrameKernel;

typedef struct WindowCursor
{
	int			id;
	int64		next;
	TupleTableSlot *slot;
} WindowCursor;

typedef struct FrameEdge
{
	WindowCursor cursor;
	TupleTableSlot *first;
	FmgrInfo	in_range;
	int64		index;
	int64		group;
} FrameEdge;

typedef struct WindowReader
{
	CustomScanState css;
	WindowAgg  *spec;
	ExprState  *partition;
	ExprContext *compare;
	VexecNode  *vector;
	VexecBatch *batch;
	int			lane;
	int64		batches;
	TupleTableSlot *input;
	TupleTableSlot *pending;
	bool		eof;
	int			ahead;
	int			capacity;
	TupleTableSlot **ring;
	TupleTableSlot **saved;
	int64		position;
	int64		loaded;
	int64		partitions;
	ExprState  *peers;
	Tuplestorestate *store;
	WindowCursor output;
	WindowCursor peer;
	WindowCursor **values;
	int			value_cursors;
	ExprState **offsets;
	ExprState **defaults;
	ExprState  *bounds[2];
	Datum		bound[2];
	bool		bounds_ready;
	bool		frame_values;
	int64		peer_start;
	int64		peer_end;
	int64		dense;
	FrameTotal *totals;
	FrameTotal *running;
	bool		moving;
	bool		rebuild;
	FrameKernel *kernels;
	WindowAggState *agg;
	MemoryContext scratch;
	FrameEdge	edges[2];
	WindowCursor add;
	WindowCursor remove;
	WindowCursor exclude;
	int64		lower;
	int64		upper;
	int64		spills;
	int64		stop;
	int64		skipped;
	int			functions;
	int64		rebuilds;
} WindowReader;

static bool
navigation(Oid id)
{
	return id == F_LAG_ANYELEMENT || id == F_LAG_ANYELEMENT_INT4 ||
		id == F_LAG_ANYCOMPATIBLE_INT4_ANYCOMPATIBLE ||
		id == F_LEAD_ANYELEMENT || id == F_LEAD_ANYELEMENT_INT4 ||
		id == F_LEAD_ANYCOMPATIBLE_INT4_ANYCOMPATIBLE;
}

static int64
direction(WindowFunc *f, int64 n)
{
	return f->winfnoid == F_LAG_ANYELEMENT || f->winfnoid == F_LAG_ANYELEMENT_INT4 ||
		f->winfnoid == F_LAG_ANYCOMPATIBLE_INT4_ANYCOMPATIBLE ? -n : n;
}

static bool
skip_nulls(WindowFunc *f)
{
	return f->ignore_nulls == IGNORE_NULLS || f->ignore_nulls == PARSER_IGNORE_NULLS;
}

static int64
distance(WindowFunc *f)
{
	int64		n = list_length(f->args) > 1 ?
		DatumGetInt32(lsecond_node(Const, f->args)->constvalue) : 1;

	return direction(f, n);
}

static bool
navigation_plan(WindowAgg *w, int *behind, int *ahead)
{
	bool		found = false;

	foreach_ptr(TargetEntry, tle, w->plan.targetlist)
	{
		WindowFunc *f;
		Oid			id;

		if (IsA(tle->expr, Var) && ((Var *) tle->expr)->varno == OUTER_VAR)
			continue;
		if (!IsA(tle->expr, WindowFunc))
			return false;
		f = (WindowFunc *) tle->expr;
		id = f->winfnoid;
		if (f->winref != w->winref || f->ignore_nulls != NO_NULLTREATMENT ||
			!f->args || !IsA(linitial(f->args), Var) ||
			linitial_node(Var, f->args)->varno != OUTER_VAR ||
			!vexec_kernel_permitted(id))
			return false;
		if (list_length(f->args) > 1 &&
			(!IsA(lsecond(f->args), Const) || lsecond_node(Const, f->args)->constisnull))
			return false;
		if (list_length(f->args) > 2 && !IsA(lthird(f->args), Const))
			return false;
		if (navigation(id))
		{
			int64		n = distance(f);

			if (n < -4096 || n > 4096)
				return false;
			*behind = Max(*behind, -n);
			*ahead = Max(*ahead, n);
		}
		else if ((id != F_FIRST_VALUE && id != F_LAST_VALUE && id != F_NTH_VALUE) ||
				 (id == F_NTH_VALUE && distance(f) <= 0) ||
				 !(w->frameOptions & FRAMEOPTION_ROWS) ||
				 !(w->frameOptions & FRAMEOPTION_START_UNBOUNDED_PRECEDING) ||
				 !(w->frameOptions & FRAMEOPTION_END_CURRENT_ROW) ||
				 (w->frameOptions & FRAMEOPTION_EXCLUSION))
			return false;
		found = true;
	}
	return found && (*behind + *ahead + 1) * (int64) (128 + outerPlan(w)->plan_width)
		<= (int64) work_mem * 1024;
}

static bool
whole_frame(WindowAgg *w)
{
	return (w->frameOptions & FRAMEOPTION_START_UNBOUNDED_PRECEDING) &&
		((w->frameOptions & FRAMEOPTION_END_UNBOUNDED_FOLLOWING) ||
		 (!w->ordNumCols && !(w->frameOptions & FRAMEOPTION_ROWS) &&
		  (w->frameOptions & FRAMEOPTION_END_CURRENT_ROW))) &&
		!(w->frameOptions & FRAMEOPTION_EXCLUSION);
}

static bool
valid_offset(Node *expr, Oid in_range)
{
	Const	   *c;
	int64		n;

	if (!expr)
		return true;
	if (OidIsValid(in_range) && (in_range >= FirstNormalObjectId || !vexec_kernel_permitted(in_range)))
		return false;
	if (IsA(expr, Param))
		return ((Param *) expr)->paramkind == PARAM_EXTERN &&
			(exprType(expr) == INT4OID || exprType(expr) == INT8OID);
	if (!IsA(expr, Const))
		return false;
	c = (Const *) expr;
	if (c->constisnull || (c->consttype != INT8OID && c->consttype != INT4OID))
		return false;
	n = c->consttype == INT8OID ? DatumGetInt64(c->constvalue) : DatumGetInt32(c->constvalue);
	return n >= 0 && n <= PG_INT32_MAX;
}

/* Only fixed, single-input builtins whose transition states are scalars,
 * private internal states, or the three-element float accumulator. */
static bool
extended_kernel(Oid id)
{
	switch (id)
	{
		case F_AVG_INT8:
		case F_SUM_INT8:
		case F_AVG_NUMERIC:
		case F_SUM_NUMERIC:
		case F_AVG_FLOAT4:
		case F_SUM_FLOAT4:
		case F_AVG_FLOAT8:
		case F_SUM_FLOAT8:
		case F_BOOL_AND:
		case F_BOOL_OR:
		case F_EVERY:
		case F_VAR_POP_INT2:
		case F_VAR_POP_INT4:
		case F_VAR_POP_INT8:
		case F_VAR_POP_NUMERIC:
		case F_VAR_POP_FLOAT4:
		case F_VAR_POP_FLOAT8:
		case F_VAR_SAMP_INT2:
		case F_VAR_SAMP_INT4:
		case F_VAR_SAMP_INT8:
		case F_VAR_SAMP_NUMERIC:
		case F_VAR_SAMP_FLOAT4:
		case F_VAR_SAMP_FLOAT8:
		case F_VARIANCE_INT2:
		case F_VARIANCE_INT4:
		case F_VARIANCE_INT8:
		case F_VARIANCE_NUMERIC:
		case F_VARIANCE_FLOAT4:
		case F_VARIANCE_FLOAT8:
		case F_STDDEV_INT2:
		case F_STDDEV_INT4:
		case F_STDDEV_INT8:
		case F_STDDEV_NUMERIC:
		case F_STDDEV_FLOAT4:
		case F_STDDEV_FLOAT8:
		case F_STDDEV_POP_INT2:
		case F_STDDEV_POP_INT4:
		case F_STDDEV_POP_INT8:
		case F_STDDEV_POP_NUMERIC:
		case F_STDDEV_POP_FLOAT4:
		case F_STDDEV_POP_FLOAT8:
		case F_STDDEV_SAMP_INT2:
		case F_STDDEV_SAMP_INT4:
		case F_STDDEV_SAMP_INT8:
		case F_STDDEV_SAMP_NUMERIC:
		case F_STDDEV_SAMP_FLOAT4:
		case F_STDDEV_SAMP_FLOAT8:
			return true;
		default:
			return false;
	}
}

static bool
buffered_plan(WindowAgg *w)
{
	bool		found = false;

	if (!valid_offset(w->startOffset, w->startInRangeFunc) ||
		!valid_offset(w->endOffset, w->endInRangeFunc))
		return false;
	foreach_ptr(TargetEntry, tle, w->plan.targetlist)
	{
		WindowFunc *f;

		if (IsA(tle->expr, Var) && ((Var *) tle->expr)->varno == OUTER_VAR)
			continue;
		if (!IsA(tle->expr, WindowFunc))
			return false;
		f = (WindowFunc *) tle->expr;
		if (f->winref != w->winref || f->aggfilter ||
			(f->ignore_nulls != NO_NULLTREATMENT && !navigation(f->winfnoid) &&
			 f->winfnoid != F_FIRST_VALUE && f->winfnoid != F_LAST_VALUE &&
			 f->winfnoid != F_NTH_VALUE) ||
			!vexec_kernel_permitted(f->winfnoid))
			return false;
		if (navigation(f->winfnoid))
		{
			if (!IsA(linitial(f->args), Var) || linitial_node(Var, f->args)->varno != OUTER_VAR ||
				contain_subplans((Node *) f->args) || contain_volatile_functions((Node *) f->args))
				return false;
			found = true;
			continue;
		}
		switch (f->winfnoid)
		{
			case F_RANK_:
			case F_DENSE_RANK_:
			case F_ROW_NUMBER:
			case F_CUME_DIST_:
			case F_PERCENT_RANK_:
				break;
			case F_FIRST_VALUE:
			case F_LAST_VALUE:
			case F_NTH_VALUE:
				if (!IsA(linitial(f->args), Var) || linitial_node(Var, f->args)->varno != OUTER_VAR ||
					contain_subplans((Node *) f->args) || contain_volatile_functions((Node *) f->args))
					return false;
				break;
			case F_NTILE:
				if (!IsA(linitial(f->args), Const) || linitial_node(Const, f->args)->constisnull ||
					DatumGetInt32(linitial_node(Const, f->args)->constvalue) <= 0)
					return false;
				break;
			case F_COUNT_:
			case F_COUNT_ANY:
			case F_SUM_INT2:
			case F_SUM_INT4:
			case F_AVG_INT2:
			case F_AVG_INT4:
			case F_MIN_INT4:
			case F_MAX_INT4:
				if (f->args && (!IsA(linitial(f->args), Var) ||
										 linitial_node(Var, f->args)->varno != OUTER_VAR))
					return false;
				break;
			default:
				if (!extended_kernel(f->winfnoid) || list_length(f->args) != 1 ||
					!IsA(linitial(f->args), Var) || linitial_node(Var, f->args)->varno != OUTER_VAR)
					return false;
		}
		found = true;
	}
	return found;
}

/* Put immutable window inputs in an ordinary vector projection. Use a
 * searched CASE so false and unknown filters mask argument errors too.
 * Build on a copy so a refused plan never changes the original calls. */
static bool
project_arguments(WindowAgg *w, int *next_id, bool bounded)
{
	Plan	   *input = outerPlan(w);
	Result	   *proj = makeNode(Result);
	List	   *columns = NIL;
	int			flags = w->frameOptions;
	bool		covers = !(flags & (FRAMEOPTION_EXCLUSION | FRAMEOPTION_START_OFFSET_FOLLOWING |
									FRAMEOPTION_END_OFFSET_PRECEDING));

	foreach_ptr(TargetEntry, col, input->targetlist)
		columns = lappend(columns, makeTargetEntry((Expr *) makeVarFromTargetEntry(OUTER_VAR, col),
												 col->resno, NULL, false));
	foreach_ptr(TargetEntry, tle, w->plan.targetlist)
	{
		WindowFunc *f = (WindowFunc *) tle->expr;
		Expr	   *arg;
		TargetEntry *col;
		VexecSteps	steps = {0};

		if (!IsA(f, WindowFunc) || !f->winagg || list_length(f->args) > 1 ||
			(!f->aggfilter && (!f->args || IsA(linitial(f->args), Var))))
			continue;
		arg = f->args ? linitial(f->args) : (Expr *) makeBoolConst(true, false);
		if (contain_subplans((Node *) f->args) || contain_subplans((Node *) f->aggfilter) ||
			contain_mutable_functions((Node *) f->args) || contain_mutable_functions((Node *) f->aggfilter) ||
			((bounded || !covers) && (vexec_expr_may_raise((Node *) arg) ||
									 vexec_expr_may_raise((Node *) f->aggfilter))))
			return false;
		if (f->aggfilter)
		{
			CaseExpr   *c = makeNode(CaseExpr);
			CaseWhen   *when = makeNode(CaseWhen);

			c->casetype = exprType((Node *) arg);
			c->casecollid = exprCollation((Node *) arg);
			when->expr = f->aggfilter;
			when->result = arg;
			c->args = list_make1(when);
			c->defresult = (Expr *) makeNullConst(c->casetype, -1, c->casecollid);
			arg = (Expr *) c;
			f->aggfilter = NULL;
		}
		vexec_oracle_exprs(NULL, list_make1(arg), &steps);
		if (steps.refusal)
			return false;
		col = tlist_member(arg, columns);
		if (!col)
		{
			col = makeTargetEntry(arg, list_length(columns) + 1, NULL, false);
			columns = lappend(columns, col);
		}
		f->args = list_make1(makeVarFromTargetEntry(OUTER_VAR, col));
	}
	if (list_length(columns) != list_length(input->targetlist))
	{
		proj->plan.plan_node_id = (*next_id)++;
		proj->plan.targetlist = columns;
		proj->plan.plan_rows = input->plan_rows;
		proj->plan.plan_width = input->plan_width +
			(list_length(columns) - list_length(input->targetlist)) * sizeof(Datum);
		proj->plan.startup_cost = input->startup_cost;
		proj->plan.total_cost = input->total_cost + cpu_operator_cost * input->plan_rows;
		proj->plan.parallel_safe = input->parallel_safe;
		proj->plan.extParam = input->extParam;
		proj->plan.allParam = input->allParam;
		outerPlan(proj) = input;
		outerPlan(w) = vexec_build_result_from_result(proj);
	}
	return true;
}

static WindowAgg *
window_copy(WindowAgg *w)
{
	WindowAgg  *copy = makeNode(WindowAgg);

	*copy = *w;
	copy->plan.targetlist = copyObject(w->plan.targetlist);
	return copy;
}

/* Preserve the child's attribute numbers for the upper WindowAgg and
 * append native results. Both nodes consume the same ordering. */
static WindowAgg *
split_window(WindowAgg *upper, int *next_id, bool bounded, bool force)
{
	WindowAgg  *lower = window_copy(upper);
	Plan	   *input = outerPlan(upper);
	List	   *pass = NIL;
	int			native = 0;
	int			residual = 0;

	if (contain_volatile_functions((Node *) upper->plan.targetlist) ||
		contain_subplans((Node *) upper->plan.targetlist))
		return NULL;
	foreach_ptr(TargetEntry, col, input->targetlist)
		pass = lappend(pass, makeTargetEntry((Expr *) makeVarFromTargetEntry(OUTER_VAR, col),
										   col->resno, NULL, false));
	foreach_ptr(TargetEntry, tle, upper->plan.targetlist)
	{
		WindowAgg	probe = *upper;
		TargetEntry *out;

		if (IsA(tle->expr, Var))
			continue;
		if (!IsA(tle->expr, WindowFunc))
			return NULL;
		out = copyObject(tle);
		probe.plan.targetlist = list_make1(copyObject(tle));
		if (!project_arguments(&probe, next_id, bounded) || !buffered_plan(&probe))
		{
			residual++;
			continue;
		}
		out->resno = list_length(pass) + 1;
		out->resjunk = false;
		pass = lappend(pass, out);
		tle->expr = (Expr *) makeVarFromTargetEntry(OUTER_VAR, out);
		native++;
	}
	if (!native || !residual)
		return NULL;
	/* A residual WindowAgg still has to consume each output row. Charge
	 * the extra row handoff and the additional window executor before
	 * deciding whether to separate these functions in auto mode. */
	if (!force && native * cpu_operator_cost * (1 - vexec_cpu_operator_factor) <=
		cpu_tuple_cost * vexec_cpu_tuple_factor + native * vexec_convert_cost)
		return NULL;
	lower->plan.plan_node_id = (*next_id)++;
	lower->plan.targetlist = pass;
	lower->plan.total_cost = input->total_cost + input->plan_rows *
		(cpu_tuple_cost * vexec_cpu_tuple_factor + native * cpu_operator_cost * vexec_cpu_operator_factor);
	upper->plan.total_cost += input->plan_rows *
		(cpu_tuple_cost * vexec_cpu_tuple_factor + native * vexec_convert_cost -
		 native * cpu_operator_cost * (1 - vexec_cpu_operator_factor));
	lower->plan.plan_width = input->plan_width + native * sizeof(Datum);
	if (!project_arguments(lower, next_id, bounded))
		return NULL;
	return lower;
}

/* A monotone upper bound on a top-level row_number needs only the
 * current partition key. Leave other run conditions to WindowAgg. */
int64
vexec_window_limit(WindowAgg *w)
{
	OpExpr	   *op;
	Const	   *c;
	int64		n;

	if (!w->topWindow || w->plan.qual || w->plan.initPlan || w->startOffset || w->endOffset ||
		list_length(w->runConditionOrig) != 1 || !IsA(linitial(w->runConditionOrig), OpExpr))
		return -1;
	op = linitial_node(OpExpr, w->runConditionOrig);
	if ((op->opfuncid != F_INT84LE && op->opfuncid != F_INT84LT &&
		 op->opfuncid != F_INT8LE && op->opfuncid != F_INT8LT) ||
		!IsA(linitial(op->args), WindowFunc) ||
		linitial_node(WindowFunc, op->args)->winfnoid != F_ROW_NUMBER ||
		!IsA(lsecond(op->args), Const) || !vexec_kernel_permitted(op->opfuncid) ||
		!vexec_kernel_permitted(F_ROW_NUMBER))
		return -1;
	foreach_ptr(TargetEntry, tle, w->plan.targetlist)
		if (!IsA(tle->expr, Var) && (!IsA(tle->expr, WindowFunc) ||
									((WindowFunc *) tle->expr)->winfnoid != F_ROW_NUMBER))
			return -1;
	c = lsecond_node(Const, op->args);
	if (c->constisnull)
		return -1;
	n = c->consttype == INT4OID ? DatumGetInt32(c->constvalue) : DatumGetInt64(c->constvalue);
	return n <= 0 ? 0 : n - (op->opfuncid == F_INT84LT || op->opfuncid == F_INT8LT);
}

/* After setrefs only a direct window over the chosen input is eligible.
 * The detached WindowAgg describes functions, key operators and types.
 * No second executor is initialized for this descriptor. */
void
vexec_foreign_windows(Plan **link, Plan *input, int *next_id, bool bounded, bool force)
{
	WindowAgg  *w;
	WindowAgg  *upper = NULL;
	CustomScan *scan;
	int			behind = 0;
	int			ahead = 0;
	bool		buffered;

	if (IsA(*link, SubqueryScan))
		link = &((SubqueryScan *) *link)->subplan;
	while (*link && outerPlan(*link) != input)
		link = &outerPlan(*link);
	if (!*link || !IsA(*link, WindowAgg))
		return;
	w = (WindowAgg *) *link;
	if ((w->runCondition && vexec_window_limit(w) < 0) || w->plan.qual || w->plan.initPlan)
		return;
	w = window_copy(w);
	if (!project_arguments(w, next_id, bounded) || !buffered_plan(w))
	{
		upper = window_copy((WindowAgg *) *link);
		w = split_window(upper, next_id, bounded, force);
		if (!w)
			return;
	}
	input = outerPlan(w);
	buffered = !w->runCondition && (w->startOffset || w->endOffset || !navigation_plan(w, &behind, &ahead));
	scan = makeNode(CustomScan);
	scan->scan.plan = w->plan;
	scan->scan.plan.type = T_CustomScan;
	scan->scan.plan.targetlist = NIL;
	scan->scan.plan.total_cost = Max(input->total_cost, scan->scan.plan.total_cost);
	if (buffered && !w->partNumCols)
	{
		/* A single partition is blocking. Model one write and one read
		 * of any pages that do not fit in the memory budget. */
		Plan	   *plan = &scan->scan.plan;
		double		bytes = input->plan_rows * (input->plan_width + (double) sizeof(MinimalTupleData));
		double		overflow = Max(0.0, bytes - work_mem * 1024.0);
		double		io = seq_page_cost * ceil(overflow / BLCKSZ);

		plan->startup_cost = Max(plan->startup_cost, input->total_cost) + io;
		plan->total_cost = Max(plan->total_cost + 2 * io, plan->startup_cost);
	}
	foreach_ptr(TargetEntry, tle, w->plan.targetlist)
	{
		TargetEntry *desc = copyObject(tle);
		TargetEntry *project = flatCopyTargetEntry(tle);

		if (IsA(tle->expr, WindowFunc))
		{
			WindowFunc *f = (WindowFunc *) tle->expr;

			if (f->winagg)
			{
				Aggref	   *agg = makeNode(Aggref);

				agg->aggfnoid = f->winfnoid;
				agg->aggtype = f->wintype;
				agg->aggstar = f->winstar;
				agg->aggkind = AGGKIND_NORMAL;
				if (f->args)
				{
					Var		   *arg = linitial_node(Var, f->args);

					agg->args = list_make1(makeTargetEntry((Expr *) copyObject(arg), 1, NULL, false));
					agg->aggargtypes = list_make1_oid(arg->vartype);
				}
				desc->expr = (Expr *) agg;
			}
			else
				desc->expr = (Expr *) makeFuncExpr(f->winfnoid, f->wintype, copyObject(f->args),
											  f->wincollid, f->inputcollid, COERCE_EXPLICIT_CALL);
		}
		desc->resjunk = false;
		project->expr = (Expr *) makeVarFromTargetEntry(INDEX_VAR, desc);
		scan->custom_scan_tlist = lappend(scan->custom_scan_tlist, desc);
		scan->scan.plan.targetlist = lappend(scan->scan.plan.targetlist, project);
	}
	outerPlan(w) = NULL;
	scan->custom_private = list_make4(w, makeInteger(behind), makeInteger(ahead), makeBoolean(buffered));
	scan->methods = vexec_foreign_window_methods();
	if (upper)
	{
		outerPlan(upper) = &scan->scan.plan;
		upper->plan.startup_cost = Max(upper->plan.startup_cost, scan->scan.plan.startup_cost);
		upper->plan.total_cost = Max(upper->plan.total_cost, scan->scan.plan.total_cost);
		*link = &upper->plan;
	}
	else
		*link = &scan->scan.plan;
}

static void
init_cursor(WindowReader *s, WindowCursor *cursor, EState *estate, TupleDesc desc)
{
	cursor->id = tuplestore_alloc_read_pointer(s->store, EXEC_FLAG_REWIND | EXEC_FLAG_BACKWARD);
	cursor->slot = ExecInitExtraTupleSlot(estate, desc, &TTSOpsMinimalTuple);
}

static void
init_kernel(WindowReader *s, WindowFunc *f, int col)
{
	HeapTuple	tuple = SearchSysCache1(AGGFNOID, ObjectIdGetDatum(f->winfnoid));
	Form_pg_aggregate def;
	FrameKernel *kernel;

	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "missing aggregate %u", f->winfnoid);
	def = (Form_pg_aggregate) GETSTRUCT(tuple);
	if (!s->kernels)
	{
		s->kernels = palloc0_array(FrameKernel, list_length(s->spec->plan.targetlist));
		s->agg = makeNode(WindowAggState);
		s->agg->curaggcontext = AllocSetContextCreate(CurrentMemoryContext, "Window transitions",
													 ALLOCSET_SMALL_SIZES);
		s->scratch = AllocSetContextCreate(CurrentMemoryContext, "Window arguments", ALLOCSET_SMALL_SIZES);
	}
	kernel = &s->kernels[col];
	fmgr_info(def->aggtransfn, &kernel->transition);
	if (OidIsValid(def->aggfinalfn))
		fmgr_info(def->aggfinalfn, &kernel->final);
	kernel->float_array = def->aggtranstype == FLOAT8ARRAYOID;
	ReleaseSysCache(tuple);
	s->rebuild = true;
}

static void
reader_begin(CustomScanState *css, EState *estate, int flags)
{
	WindowReader *s = (WindowReader *) css;
	List	   *priv = castNode(CustomScan, css->ss.ps.plan)->custom_private;
	WindowAgg  *w = s->spec = linitial_node(WindowAgg, priv);
	PlanState  *child = ExecInitNode(outerPlan(css->ss.ps.plan), estate, flags);
	TupleDesc	desc = ExecGetResultType(child);

	outerPlanState(css) = child;
	if (vexec_is_vector_state(child) && vexec_node_batchable((VexecNode *) child))
		s->vector = (VexecNode *) child;
	s->compare = CreateExprContext(estate);
	s->partition = execTuplesMatchPrepare(desc, w->partNumCols, w->partColIdx,
										 w->partOperators, w->partCollations, &css->ss.ps);
	s->input = ExecInitExtraTupleSlot(estate, desc, &TTSOpsVirtual);
	s->pending = ExecInitExtraTupleSlot(estate, desc, &TTSOpsMinimalTuple);
	if (boolVal(lfourth(priv)))
	{
		s->store = tuplestore_begin_heap(true, false, vexec_spill_kb(work_mem));
		s->peers = execTuplesMatchPrepare(desc, w->ordNumCols, w->ordColIdx,
										 w->ordOperators, w->ordCollations, &css->ss.ps);
		s->totals = palloc0_array(FrameTotal, list_length(w->plan.targetlist));
		s->values = palloc0_array(WindowCursor *, list_length(w->plan.targetlist));
		/* Dynamic arguments read the partition copy, whose slot ops can
		 * differ from those advertised by the vector child. */
		css->ss.ps.outerops = &TTSOpsMinimalTuple;
		css->ss.ps.outeropsset = css->ss.ps.outeropsfixed = true;
		s->offsets = palloc0_array(ExprState *, list_length(w->plan.targetlist));
		s->defaults = palloc0_array(ExprState *, list_length(w->plan.targetlist));
		s->bounds[0] = ExecInitExpr((Expr *) w->startOffset, &css->ss.ps);
		s->bounds[1] = ExecInitExpr((Expr *) w->endOffset, &css->ss.ps);
		init_cursor(s, &s->output, estate, desc);
		init_cursor(s, &s->peer, estate, desc);
		if (!whole_frame(w))
		{
			s->running = palloc0_array(FrameTotal, list_length(w->plan.targetlist));
			init_cursor(s, &s->add, estate, desc);
			init_cursor(s, &s->remove, estate, desc);
			init_cursor(s, &s->exclude, estate, desc);
			for (int i = 0; i < 2; i++)
			{
				FrameEdge  *edge = &s->edges[i];
				Oid			fn = i ? w->endInRangeFunc : w->startInRangeFunc;

				init_cursor(s, &edge->cursor, estate, desc);
				edge->first = ExecInitExtraTupleSlot(estate, desc, &TTSOpsMinimalTuple);
				if (OidIsValid(fn))
					fmgr_info(fn, &edge->in_range);
			}
		}
	}
	s->stop = vexec_window_limit(w);
	s->ahead = s->store ? 0 : intVal(lthird(priv));
	s->capacity = s->store ? 1 : intVal(lsecond(priv)) + s->ahead + 1;
	s->ring = palloc_array(TupleTableSlot *, s->capacity);
	for (int i = 0; i < s->capacity; i++)
		s->ring[i] = ExecInitExtraTupleSlot(estate, desc, &TTSOpsMinimalTuple);
	s->saved = palloc0_array(TupleTableSlot *, list_length(w->plan.targetlist));
	foreach_ptr(TargetEntry, tle, w->plan.targetlist)
	{
		if (IsA(tle->expr, WindowFunc))
		{
			WindowFunc *f = (WindowFunc *) tle->expr;

			s->functions++;
			vexec_check_execute(f->winfnoid, GetUserId());
			s->moving |= s->running && f->winagg;
			if (extended_kernel(f->winfnoid))
				init_kernel(s, f, tle->resno - 1);
			s->rebuild |= f->winfnoid == F_MIN_INT4 || f->winfnoid == F_MAX_INT4;
			if (s->store && (navigation(f->winfnoid) || f->winfnoid == F_FIRST_VALUE || f->winfnoid == F_LAST_VALUE ||
							 f->winfnoid == F_NTH_VALUE))
			{
				WindowCursor **cursor = &s->values[tle->resno - 1];

				/* A single read pointer and tuple serve every column
				 * at the same position, including on-disk tuples. */
				s->frame_values = true;
				if (list_length(f->args) > 1)
					s->offsets[tle->resno - 1] = ExecInitExpr(lsecond(f->args), &css->ss.ps);
				if (list_length(f->args) > 2)
					s->defaults[tle->resno - 1] = ExecInitExpr(lthird(f->args), &css->ss.ps);
				foreach_ptr(TargetEntry, prev, w->plan.targetlist)
				{
					WindowFunc *other = (WindowFunc *) prev->expr;

					if (prev == tle)
						break;
					if (s->values[prev->resno - 1] && f->winfnoid == other->winfnoid &&
						!skip_nulls(f) && !skip_nulls(other) &&
						(list_length(f->args) < 2 || equal(lsecond(f->args), lsecond(other->args))))
					{
						*cursor = s->values[prev->resno - 1];
						break;
					}
				}
				if (!*cursor)
				{
					*cursor = palloc0(sizeof(WindowCursor));
					init_cursor(s, *cursor, estate, desc);
					s->value_cursors++;
				}
			}
			else if (f->winfnoid == F_FIRST_VALUE || f->winfnoid == F_NTH_VALUE)
				s->saved[tle->resno - 1] = ExecInitExtraTupleSlot(estate, desc, &TTSOpsMinimalTuple);
		}
	}
}

static TupleTableSlot *
next_input(WindowReader *s)
{
	if (!s->vector)
		return ExecProcNode(outerPlanState(&s->css));
	for (;;)
	{
		int			row;
		VexecBatch *b;
		TupleTableSlot *slot = s->input;

		if (!s->batch || s->lane == s->batch->nrows)
		{
			s->batch = vexec_next_batch(outerPlanState(&s->css));
			if (!s->batch)
				return NULL;
			s->lane = 0;
			s->batches++;
		}
		b = s->batch;
		row = s->lane++;
		if ((s->vector->redo && vexec_bit(s->vector->redo, row)) ||
			(s->vector->child_redo && vexec_bit(s->vector->child_redo, row)))
		{
			slot = vexec_resolve_row(s->vector, row);
			if (!TupIsNull(slot))
				return slot;
			continue;
		}
		if (b->selection && !vexec_bit(b->selection, row))
			continue;
		ExecClearTuple(slot);
		for (int i = 0; i < b->ncols; i++)
			slot->tts_values[i] = vexec_vec_datum(b, &b->cols[i], row, &slot->tts_isnull[i]);
		return ExecStoreVirtualTuple(slot);
	}
}

static bool
same_group(WindowReader *s, ExprState *eq, TupleTableSlot *a, TupleTableSlot *b)
{
	s->compare->ecxt_innertuple = a;
	s->compare->ecxt_outertuple = b;
	return ExecQualAndReset(eq, s->compare);
}

static bool
next_navigation(WindowReader *s)
{
	if (s->position == s->loaded && !TupIsNull(s->pending))
	{
		ExecCopySlot(s->ring[0], s->pending);
		ExecClearTuple(s->pending);
		s->position = 0;
		s->loaded = 1;
	}
	while (s->loaded <= s->position + s->ahead && !s->eof && TupIsNull(s->pending))
	{
		TupleTableSlot *slot = next_input(s);

		if (TupIsNull(slot))
			s->eof = true;
		else if (s->loaded && !same_group(s, s->partition,
										  s->ring[(s->loaded - 1) % s->capacity], slot))
			ExecCopySlot(s->pending, slot);
		else
		{
			ExecCopySlot(s->ring[s->loaded % s->capacity], slot);
			s->loaded++;
		}
	}
	if (s->position == s->loaded && !TupIsNull(s->pending))
		return next_navigation(s);
	if (s->position == s->loaded)
		return false;
	if (!s->position)
		s->partitions++;
	return true;
}

static Datum
navigation_value(WindowReader *s, WindowFunc *f, int col, bool *null)
{
	TupleTableSlot *slot;
	int64		at = s->position;
	AttrNumber	arg = linitial_node(Var, f->args)->varattno;

	if (navigation(f->winfnoid))
	{
		at += distance(f);
		if (at < 0 || at >= s->loaded)
		{
			if (list_length(f->args) == 3)
			{
				Const	   *d = lthird_node(Const, f->args);

				*null = d->constisnull;
				return d->constvalue;
			}
			*null = true;
			return (Datum) 0;
		}
	}
	slot = s->ring[at % s->capacity];
	if (s->saved[col])
	{
		int64		nth = distance(f) - 1;

		if (at < nth)
		{
			*null = true;
			return (Datum) 0;
		}
		if (at == nth)
			ExecCopySlot(s->saved[col], slot);
		slot = s->saved[col];
	}
	return slot_getattr(slot, arg, null);
}

/* Read pointers advance independently. Reusing a peer or current row
 * never repositions the output pointer, including after a disk spill. */
static TupleTableSlot *
at_row(WindowReader *s, WindowCursor *cursor, int64 row)
{
	if (cursor->next == row + 1)
		return cursor->slot;
	tuplestore_select_read_pointer(s->store, cursor->id);
	if (row < cursor->next)
	{
		tuplestore_skiptuples(s->store, cursor->next - row - 2, false);
		if (!tuplestore_gettupleslot(s->store, false, false, cursor->slot))
			elog(ERROR, "foreign window lost a preceding row");
		cursor->next = row + 1;
		return cursor->slot;
	}
	if (row > cursor->next)
		tuplestore_skiptuples(s->store, row - cursor->next, true);
	if (!tuplestore_gettupleslot(s->store, true, false, cursor->slot))
		elog(ERROR, "foreign window lost a partition row");
	cursor->next = row + 1;
	return cursor->slot;
}

/* Use exactly the server's compensated floating-point and arbitrary
 * precision transitions. Finalization can return NULL for a singleton. */
static Datum
kernel_call(WindowReader *s, FrameKernel *k, FrameTotal *t, Datum d, bool final, bool *null)
{
	LOCAL_FCINFO(fc, 2);
	FmgrInfo   *fn = final ? &k->final : &k->transition;
	Datum		result;

	if (final && !OidIsValid(fn->fn_oid))
		return t->state;
	if (!t->count && k->float_array)
	{
		Datum		zero[3] = {Float8GetDatum(0), Float8GetDatum(0), Float8GetDatum(0)};
		MemoryContext old = MemoryContextSwitchTo(s->agg->curaggcontext);

		t->state = PointerGetDatum(construct_array(zero, 3, FLOAT8OID, sizeof(float8),
												  FLOAT8PASSBYVAL, TYPALIGN_DOUBLE));
		MemoryContextSwitchTo(old);
	}
	else if (!t->count && fn->fn_strict)
		return d;
	InitFunctionCallInfoData(*fc, fn, final ? 1 : 2, InvalidOid, (Node *) s->agg, NULL);
	fc->args[0].value = t->state;
	fc->args[0].isnull = !t->count && !k->float_array;
	fc->args[1].value = d;
	fc->args[1].isnull = false;
	result = FunctionCallInvoke(fc);
	*null = fc->isnull;
	return result;
}

static void
accumulate(WindowReader *s, FrameTotal *totals, TupleTableSlot *row, int delta)
{
	foreach_ptr(TargetEntry, tle, s->spec->plan.targetlist)
	{
		WindowFunc *f;
		FrameTotal *t;
		bool		null = false;
		Datum		d = 0;
		int32		value;

		if (!IsA(tle->expr, WindowFunc) || !((WindowFunc *) tle->expr)->winagg)
			continue;
		f = (WindowFunc *) tle->expr;
		t = &totals[tle->resno - 1];
		if (f->args)
			d = slot_getattr(row, linitial_node(Var, f->args)->varattno, &null);
		if (null)
			continue;
		if (s->kernels && OidIsValid(s->kernels[tle->resno - 1].transition.fn_oid))
		{
			MemoryContext old = MemoryContextSwitchTo(s->scratch);

			Assert(delta == 1);
			t->state = kernel_call(s, &s->kernels[tle->resno - 1], t, d, false, &null);
			Assert(!null);
			MemoryContextSwitchTo(old);
			MemoryContextReset(s->scratch);
		}
		else if (f->winfnoid != F_COUNT_ANY && f->winfnoid != F_COUNT_)
		{
			value = f->winfnoid == F_SUM_INT2 || f->winfnoid == F_AVG_INT2 ?
				DatumGetInt16(d) : DatumGetInt32(d);
			if (f->winfnoid == F_MIN_INT4 || f->winfnoid == F_MAX_INT4)
			{
				if (!t->count || (f->winfnoid == F_MIN_INT4 ? value < t->extreme : value > t->extreme))
					t->extreme = value;
			}
			else if (pg_add_s64_overflow(t->sum, (int64) delta * value, &t->sum))
				ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
								errmsg("bigint out of range")));
		}
		t->count += delta;
	}
}

static bool
load_partition(WindowReader *s)
{
	TupleTableSlot *first = s->ring[0];

	if (s->agg)
		MemoryContextReset(s->agg->curaggcontext);
	if (s->frame_values)
		for (int i = 0; i < list_length(s->spec->plan.targetlist); i++)
		{
			if (s->values[i])
			{
				ExecClearTuple(s->values[i]->slot);
				s->values[i]->next = 0;
			}
		}
	ExecClearTuple(s->output.slot);
	ExecClearTuple(s->peer.slot);
	if (s->running)
	{
		WindowCursor *cursors[] = {&s->add, &s->remove, &s->exclude,
			&s->edges[0].cursor, &s->edges[1].cursor};

		for (int i = 0; i < lengthof(cursors); i++)
		{
			ExecClearTuple(cursors[i]->slot);
			cursors[i]->next = 0;
		}
		for (int i = 0; i < 2; i++)
			s->edges[i].index = s->edges[i].group = 0;
		s->lower = s->upper = 0;
		memset(s->running, 0, sizeof(FrameTotal) * list_length(s->spec->plan.targetlist));
	}
	tuplestore_clear(s->store);
	tuplestore_select_read_pointer(s->store, 0);
	s->position = s->loaded = s->dense = 0;
	s->peer_start = s->peer_end = 0;
	s->output.next = s->peer.next = 0;
	memset(s->totals, 0, sizeof(FrameTotal) * list_length(s->spec->plan.targetlist));
	while (!s->eof)
	{
		TupleTableSlot *slot = TupIsNull(s->pending) ? next_input(s) : s->pending;

		CHECK_FOR_INTERRUPTS();
		if (TupIsNull(slot))
		{
			s->eof = true;
			break;
		}
		if (!s->loaded)
			ExecCopySlot(first, slot);
		else if (!same_group(s, s->partition, first, slot))
		{
			ExecCopySlot(s->pending, slot);
			break;
		}
		tuplestore_puttupleslot(s->store, slot);
		if (!s->moving)
			accumulate(s, s->totals, slot, 1);
		s->loaded++;
		if (slot == s->pending)
			ExecClearTuple(s->pending);
	}
	if (s->loaded)
	{
		if (!s->running)
		{
			s->lower = 0;
			s->upper = s->loaded;
		}
		s->partitions++;
		if (!tuplestore_in_memory(s->store))
		{
			s->spills++;
			vexec_report_spill(VEXEC_SPILL_WINDOW_STORE);
		}
	}
	return s->loaded != 0;
}

/* Bounds are monotonically advancing, half-open row positions. Offset
 * RANGE uses the order operator family's in_range support function. */
static int64
frame_edge(WindowReader *s, bool end)
{
	WindowAgg  *w = s->spec;
	int			flags = w->frameOptions;
	FrameEdge  *edge = &s->edges[end];
	bool		before = (flags & (end ? FRAMEOPTION_END_OFFSET_PRECEDING :
								   FRAMEOPTION_START_OFFSET_PRECEDING)) != 0;
	ExprState  *offset = s->bounds[end];

	if (flags & (end ? FRAMEOPTION_END_UNBOUNDED_FOLLOWING : FRAMEOPTION_START_UNBOUNDED_PRECEDING))
		return end ? s->loaded : 0;
	if (flags & FRAMEOPTION_ROWS)
	{
		int64		n = offset ? Min(s->loaded, DatumGetInt64(s->bound[end])) : 0;
		int64		at = s->position + (before ? -n : n) + end;

		return Min(s->loaded, Max(0, at));
	}
	if (!offset)
		return end ? s->peer_end : s->peer_start;
	if (flags & FRAMEOPTION_GROUPS)
	{
		int64		n = Min(s->loaded, DatumGetInt64(s->bound[end]));
		int64		target = s->dense - 1 + (before ? -n : n) + end;

		while (edge->index < s->loaded && edge->group < target)
		{
			ExecCopySlot(edge->first, at_row(s, &edge->cursor, edge->index));
			do
			{
				edge->index++;
			} while (edge->index < s->loaded &&
					 same_group(s, s->peers, edge->first, at_row(s, &edge->cursor, edge->index)));
			edge->group++;
		}
		return edge->index;
	}
	while (edge->index < s->loaded)
	{
		TupleTableSlot *other = at_row(s, &edge->cursor, edge->index);
		bool		a_null;
		bool		b_null;
		Datum		a = slot_getattr(other, w->ordColIdx[0], &a_null);
		Datum		b = slot_getattr(s->output.slot, w->ordColIdx[0], &b_null);
		bool		advance;

		if (a_null || b_null)
			advance = a_null == b_null ? end : a_null == w->inRangeNullsFirst;
		else
		{
			bool		match = DatumGetBool(FunctionCall5Coll(&edge->in_range, w->inRangeColl,
															   a, b, s->bound[end],
															   BoolGetDatum(before == w->inRangeAsc),
															   BoolGetDatum(end == w->inRangeAsc)));

			advance = match == end;
		}
		if (!advance)
			break;
		edge->index++;
	}
	return edge->index;
}

static void
move_frame(WindowReader *s)
{
	int			flags = s->spec->frameOptions;
	int64		lo = frame_edge(s, false);
	int64		hi = frame_edge(s, true);
	Size		size = sizeof(FrameTotal) * list_length(s->spec->plan.targetlist);
	int64		skip_lo = hi;
	int64		skip_hi = hi;

	hi = Max(lo, hi);
	if (!s->moving)
	{
		s->lower = lo;
		s->upper = hi;
		return;
	}
	if (flags & FRAMEOPTION_EXCLUDE_CURRENT_ROW)
	{
		skip_lo = s->position;
		skip_hi = skip_lo + 1;
	}
	else if (flags & (FRAMEOPTION_EXCLUDE_GROUP | FRAMEOPTION_EXCLUDE_TIES))
	{
		skip_lo = s->peer_start;
		skip_hi = s->peer_end;
	}
	skip_lo = Max(lo, skip_lo);
	skip_hi = Min(hi, skip_hi);
	/* Rebuild states without an inverse transition. Rebuild when the lower edge
	 * moves or rows are excluded. A growing prefix still advances once. */
	if (s->rebuild && (lo != s->lower || (flags & FRAMEOPTION_EXCLUSION)))
	{
		if (s->agg)
			MemoryContextReset(s->agg->curaggcontext);
		s->rebuilds++;
		memset(s->running, 0, size);
		s->upper = lo;
	}
	else
		for (int64 i = s->lower; i < Min(lo, s->upper); i++)
			accumulate(s, s->running, at_row(s, &s->remove, i), -1);
	for (int64 i = Max(s->upper, lo); i < hi; i++)
	{
		CHECK_FOR_INTERRUPTS();
		if (s->rebuild && i >= skip_lo && i < skip_hi &&
			(!(flags & FRAMEOPTION_EXCLUDE_TIES) || i != s->position))
			continue;
		accumulate(s, s->running, at_row(s, &s->add, i), 1);
	}
	s->lower = lo;
	s->upper = hi;
	memcpy(s->totals, s->running, size);
	if (!s->rebuild)
		for (int64 i = skip_lo; i < skip_hi; i++)
			if (!(flags & FRAMEOPTION_EXCLUDE_TIES) || i != s->position)
				accumulate(s, s->totals, at_row(s, &s->exclude, i), -1);
}

static bool
next_buffered(WindowReader *s)
{
	TupleTableSlot *current;

	if (!s->bounds_ready)
	{
		for (int i = 0; i < 2; i++)
		{
			bool		null;

			if (!s->bounds[i])
				continue;
			s->bound[i] = ExecEvalExprSwitchContext(s->bounds[i], s->css.ss.ps.ps_ExprContext, &null);
			if (null)
				ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
								errmsg("%s", i ? "frame ending offset must not be null" :
									   "frame starting offset must not be null")));
			if (!(s->spec->frameOptions & FRAMEOPTION_RANGE) && DatumGetInt64(s->bound[i]) < 0)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PRECEDING_OR_FOLLOWING_SIZE),
								errmsg("%s", i ? "frame ending offset must not be negative" :
									   "frame starting offset must not be negative")));
		}
		s->bounds_ready = true;
	}
	if (s->position == s->loaded && !load_partition(s))
		return false;
	current = at_row(s, &s->output, s->position);
	if (s->position == s->peer_end)
	{
		s->peer_start = s->position;
		s->dense++;
		do
		{
			s->peer_end++;
		} while (s->peer_end < s->loaded &&
				 same_group(s, s->peers, current, at_row(s, &s->peer, s->peer_end)));
	}
	if (s->running && (s->moving || s->frame_values) && (s->position == s->peer_start ||
					  (s->spec->frameOptions & (FRAMEOPTION_ROWS | FRAMEOPTION_EXCLUDE_TIES |
												FRAMEOPTION_EXCLUDE_CURRENT_ROW))))
		move_frame(s);
	return true;
}

/* Different positions have independent cursors to protect pass-by-reference results. */
static Datum
framed_value(WindowReader *s, WindowFunc *f, int col, bool *null)
{
	int			opts = s->spec->frameOptions;
	bool		last = f->winfnoid == F_LAST_VALUE;
	ExprContext *ec = s->css.ss.ps.ps_ExprContext;
	AttrNumber	arg = linitial_node(Var, f->args)->varattno;
	WindowCursor *cursor = s->values[col];
	int64		n = direction(f, 1);
	int64		at;
	int64		from = s->peer_start;
	int64		to = s->peer_end;
	bool		keep = (opts & FRAMEOPTION_EXCLUDE_TIES) != 0;

	ec->ecxt_outertuple = s->output.slot;
	if (s->offsets[col])
	{
		Datum		value = ExecEvalExprSwitchContext(s->offsets[col], ec, null);

		if (*null)
			return 0;
		n = direction(f, DatumGetInt32(value));
	}
	/* Navigation addresses the partition, independent of frame exclusion. */
	if (navigation(f->winfnoid))
	{
		at = s->position + n;
		if (skip_nulls(f) && n)
		{
			int			step = n > 0 ? 1 : -1;

			at = s->position;
			while (n != 0)
			{
				CHECK_FOR_INTERRUPTS();
				at += step;
				if (at < 0 || at >= s->loaded)
					break;
				if (!slot_attisnull(at_row(s, cursor, at), arg))
					n -= step;
			}
		}
		if (at >= 0 && at < s->loaded)
			return slot_getattr(at_row(s, cursor, at), arg, null);
		if (s->defaults[col])
			return ExecEvalExprSwitchContext(s->defaults[col], ec, null);
		*null = true;
		return 0;
	}
	if (n <= 0)
		ereport(ERROR, (errcode(ERRCODE_INVALID_ARGUMENT_FOR_NTH_VALUE),
						errmsg("argument of nth_value must be greater than zero")));
	if (opts & FRAMEOPTION_EXCLUDE_CURRENT_ROW)
	{
		from = s->position;
		to = from + 1;
	}
	from = Max(from, s->lower);
	to = Min(to, s->upper);
	keep &= s->position >= s->lower && s->position < s->upper;
	at = last ? s->upper - 1 : s->lower + n - 1;
	if (skip_nulls(f))
	{
		at = last ? s->upper - 1 : s->lower;
		while (at >= s->lower && at < s->upper)
		{
			CHECK_FOR_INTERRUPTS();
			if ((!(opts & FRAMEOPTION_EXCLUSION) || at < from || at >= to ||
				 (keep && at == s->position)) &&
				!slot_attisnull(at_row(s, cursor, at), arg) && --n == 0)
				break;
			at += last ? -1 : 1;
		}
	}
	else if ((opts & FRAMEOPTION_EXCLUSION) && to > from)
	{
		if (last && at < to)
			at = keep ? s->position : from - 1;
		else if (!last && at >= from)
			at = keep && at == from ? s->position : at + to - from - keep;
	}
	if (at < s->lower || at >= s->upper)
	{
		*null = true;
		return 0;
	}
	return slot_getattr(at_row(s, cursor, at), arg, null);
}

static Datum
buffered_value(WindowReader *s, WindowFunc *f, int col, bool *null)
{
	FrameTotal *t = &s->totals[col];

	*null = false;
	switch (f->winfnoid)
	{
		case F_COUNT_:
		case F_COUNT_ANY:
			return Int64GetDatum(t->count);
		case F_ROW_NUMBER:
			return Int64GetDatum(s->position + 1);
		case F_RANK_:
			return Int64GetDatum(s->peer_start + 1);
		case F_DENSE_RANK_:
			return Int64GetDatum(s->dense);
		case F_PERCENT_RANK_:
			return Float8GetDatum(s->loaded == 1 ? 0.0 : (double) s->peer_start / (s->loaded - 1));
		case F_CUME_DIST_:
			return Float8GetDatum((double) s->peer_end / s->loaded);
		case F_NTILE:
			{
				int32		n = DatumGetInt32(linitial_node(Const, f->args)->constvalue);
				int64		q = s->loaded / n;
				int64		r = s->loaded % n;
				int64		split = r * (q + 1);

				return Int32GetDatum(1 + (s->position < split ? s->position / (q + 1) :
										 r + (s->position - split) / q));
			}
	}
	*null = !t->count;
	if (*null)
		return 0;
	if (s->kernels && OidIsValid(s->kernels[col].transition.fn_oid))
		return kernel_call(s, &s->kernels[col], t, 0, true, null);
	if (f->winfnoid == F_AVG_INT4 || f->winfnoid == F_AVG_INT2)
		return NumericGetDatum(numeric_div_safe(int64_to_numeric(t->sum),
											   int64_to_numeric(t->count), NULL));
	if (f->winfnoid == F_MIN_INT4 || f->winfnoid == F_MAX_INT4)
		return Int32GetDatum(t->extreme);
	return Int64GetDatum(t->sum);
}

static TupleTableSlot *
reader_exec(CustomScanState *css)
{
	WindowReader *s = (WindowReader *) css;
	TupleTableSlot *scan = css->ss.ss_ScanTupleSlot;
	ExprContext *ec = css->ss.ps.ps_ExprContext;

	ResetExprContext(ec);
	ExecClearTuple(scan);
	for (;;)
	{
		if (!(s->store ? next_buffered(s) : next_navigation(s)))
			return NULL;
		if (s->stop < 0 || s->position < s->stop)
			break;
		s->skipped++;
		if (!s->spec->partNumCols)
			return NULL;
		s->position++;
		CHECK_FOR_INTERRUPTS();
	}
	foreach_ptr(TargetEntry, tle, s->spec->plan.targetlist)
	{
		int			i = tle->resno - 1;
		bool	   *null = &scan->tts_isnull[i];

		if (IsA(tle->expr, Var))
			scan->tts_values[i] = slot_getattr(s->store ? s->output.slot : s->ring[s->position % s->capacity],
											   ((Var *) tle->expr)->varattno, null);
		else if (s->stop >= 0)
		{
			*null = false;
			scan->tts_values[i] = Int64GetDatum(s->position + 1);
		}
		else if (s->store && s->values[i])
			scan->tts_values[i] = framed_value(s, (WindowFunc *) tle->expr, i, null);
		else if (s->store)
		{
			MemoryContext old = MemoryContextSwitchTo(ec->ecxt_per_tuple_memory);

			scan->tts_values[i] = buffered_value(s, (WindowFunc *) tle->expr, i, null);
			MemoryContextSwitchTo(old);
		}
		else
			scan->tts_values[i] = navigation_value(s, (WindowFunc *) tle->expr, i, null);
	}
	s->position++;
	ExecStoreVirtualTuple(scan);
	ec->ecxt_scantuple = scan;
	return css->ss.ps.ps_ProjInfo ? ExecProject(css->ss.ps.ps_ProjInfo) :
		ExecCopySlot(css->ss.ps.ps_ResultTupleSlot, scan);
}

static void
reader_rescan(CustomScanState *css)
{
	WindowReader *s = (WindowReader *) css;

	s->eof = s->bounds_ready = false;
	s->batch = NULL;
	s->position = s->loaded = 0;
	ExecClearTuple(s->pending);
	if (!outerPlanState(css)->chgParam)
		ExecReScan(outerPlanState(css));
}

static void
reader_end(CustomScanState *css)
{
	WindowReader *s = (WindowReader *) css;

	if (s->store)
		tuplestore_end(s->store);
	if (s->agg)
	{
		MemoryContextDelete(s->agg->curaggcontext);
		MemoryContextDelete(s->scratch);
	}
	ExecEndNode(outerPlanState(css));
}

static void
reader_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	WindowReader *s = (WindowReader *) css;

	ExplainPropertyInteger("Native Window Functions", NULL, s->functions, es);
	if (s->store)
	{
		int			flags = s->spec->frameOptions;

		ExplainPropertyText("Window Storage", "partition", es);
		ExplainPropertyInteger("Window Value Cursors", NULL, s->value_cursors, es);
		ExplainPropertyText("Window Frame", flags & FRAMEOPTION_ROWS ? "ROWS" :
							flags & FRAMEOPTION_RANGE ? "RANGE" : "GROUPS", es);
		if (es->analyze)
		{
			char	   *storage;
			int64		bytes;

			tuplestore_get_stats(s->store, &storage, &bytes);
			ExplainPropertyInteger("Spilled Partitions", NULL, s->spills, es);
			ExplainPropertyText("Peak Window Storage", storage, es);
			ExplainPropertyInteger("Peak Window Space", "kB", (bytes + 1023) / 1024, es);
		}
	}
	else if (s->stop < 0)
		ExplainPropertyInteger("Navigation Buffer Rows", NULL, s->capacity, es);
	if (s->stop >= 0)
	{
		ExplainPropertyInteger("Window Row Limit", NULL, s->stop, es);
		if (es->analyze)
			ExplainPropertyInteger("Window Rows Skipped", NULL, s->skipped, es);
	}
	if (es->analyze)
	{
		if (s->rebuild)
			ExplainPropertyInteger("Frame Rebuilds", NULL, s->rebuilds, es);
		ExplainPropertyInteger("Window Batches", NULL, s->batches, es);
		ExplainPropertyInteger("Window Partitions", NULL, s->partitions, es);
	}
}

static Node *
create_reader(CustomScan *scan)
{
	static const CustomExecMethods methods = {
		.CustomName = "VecForeignWindow", .BeginCustomScan = reader_begin,
		.ExecCustomScan = reader_exec, .ReScanCustomScan = reader_rescan,
		.EndCustomScan = reader_end, .ExplainCustomScan = reader_explain
	};
	WindowReader *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->css.methods = &methods;
	return (Node *) s;
}

const CustomScanMethods *
vexec_foreign_window_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "VecForeignWindow", .CreateCustomScanState = create_reader
	};

	return &methods;
}
