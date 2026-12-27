/* SPDX-License-Identifier: Apache-2.0 */
/* Ordered foreign windows. Retain only the rows needed by navigation.
 * The child can reuse its borrowed buffers after each batch. */
#include "postgres.h"

#include "catalog/pg_aggregate.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "common/int.h"
#include "utils/numeric.h"
#include "utils/tuplestore.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "utils/fmgroids.h"
#include "utils/memutils.h"

#include "vexec.h"
#include "exec/exec.h"
#include "expr/kernel.h"

typedef struct FrameTotal
{
	int64		count;
	int64		sum;
	int32		extreme;
} FrameTotal;

typedef struct WindowCursor
{
	int			id;
	int64		next;
	TupleTableSlot *slot;
} WindowCursor;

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
	int64		peer_start;
	int64		peer_end;
	int64		dense;
	FrameTotal *totals;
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
distance(WindowFunc *f)
{
	int64		n = list_length(f->args) > 1 ?
		DatumGetInt32(lsecond_node(Const, f->args)->constvalue) : 1;

	return f->winfnoid == F_LAG_ANYELEMENT || f->winfnoid == F_LAG_ANYELEMENT_INT4 ||
		f->winfnoid == F_LAG_ANYCOMPATIBLE_INT4_ANYCOMPATIBLE ? -n : n;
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
buffered_plan(WindowAgg *w)
{
	bool		found = false;
	bool		full = (w->frameOptions & FRAMEOPTION_START_UNBOUNDED_PRECEDING) &&
		((w->frameOptions & FRAMEOPTION_END_UNBOUNDED_FOLLOWING) ||
		 (!w->ordNumCols && !(w->frameOptions & FRAMEOPTION_ROWS) &&
		  (w->frameOptions & FRAMEOPTION_END_CURRENT_ROW))) &&
		!(w->frameOptions & FRAMEOPTION_EXCLUSION);

	foreach_ptr(TargetEntry, tle, w->plan.targetlist)
	{
		WindowFunc *f;

		if (IsA(tle->expr, Var) && ((Var *) tle->expr)->varno == OUTER_VAR)
			continue;
		if (!IsA(tle->expr, WindowFunc))
			return false;
		f = (WindowFunc *) tle->expr;
		if (f->winref != w->winref || f->aggfilter || f->ignore_nulls != NO_NULLTREATMENT ||
			!vexec_kernel_permitted(f->winfnoid))
			return false;
		switch (f->winfnoid)
		{
			case F_RANK_:
			case F_DENSE_RANK_:
			case F_ROW_NUMBER:
			case F_CUME_DIST_:
			case F_PERCENT_RANK_:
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
				if (!full || (f->args && (!IsA(linitial(f->args), Var) ||
										 linitial_node(Var, f->args)->varno != OUTER_VAR)))
					return false;
				break;
			default:
				return false;
		}
		found = true;
	}
	return found;
}

/* After setrefs only a direct window over the chosen input is eligible.
 * The detached WindowAgg describes functions, key operators and types.
 * No second executor is initialized for this descriptor. */
void
vexec_foreign_windows(Plan **link, Plan *input)
{
	WindowAgg  *w;
	CustomScan *scan;
	int			behind = 0;
	int			ahead = 0;
	bool		buffered;

	while (*link && outerPlan(*link) != input)
		link = &outerPlan(*link);
	if (!*link || !IsA(*link, WindowAgg))
		return;
	w = (WindowAgg *) *link;
	if (w->runCondition || w->plan.qual || w->plan.initPlan || w->startOffset || w->endOffset)
		return;
	buffered = !navigation_plan(w, &behind, &ahead);
	if (buffered && !buffered_plan(w))
		return;
	scan = makeNode(CustomScan);
	scan->scan.plan = w->plan;
	scan->scan.plan.type = T_CustomScan;
	scan->scan.plan.targetlist = NIL;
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
	*link = &scan->scan.plan;
}

static void
init_cursor(WindowReader *s, WindowCursor *cursor, EState *estate, TupleDesc desc)
{
	cursor->id = tuplestore_alloc_read_pointer(s->store, EXEC_FLAG_REWIND);
	cursor->slot = ExecInitExtraTupleSlot(estate, desc, &TTSOpsMinimalTuple);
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
		s->store = tuplestore_begin_heap(true, false, work_mem);
		s->peers = execTuplesMatchPrepare(desc, w->ordNumCols, w->ordColIdx,
										 w->ordOperators, w->ordCollations, &css->ss.ps);
		s->totals = palloc0_array(FrameTotal, list_length(w->plan.targetlist));
		init_cursor(s, &s->output, estate, desc);
		init_cursor(s, &s->peer, estate, desc);
	}
	s->ahead = intVal(lthird(priv));
	s->capacity = intVal(lsecond(priv)) + s->ahead + 1;
	s->ring = palloc_array(TupleTableSlot *, s->capacity);
	for (int i = 0; i < s->capacity; i++)
		s->ring[i] = ExecInitExtraTupleSlot(estate, desc, &TTSOpsMinimalTuple);
	s->saved = palloc0_array(TupleTableSlot *, list_length(w->plan.targetlist));
	foreach_ptr(TargetEntry, tle, w->plan.targetlist)
	{
		if (IsA(tle->expr, WindowFunc))
		{
			WindowFunc *f = (WindowFunc *) tle->expr;

			vexec_check_execute(f->winfnoid, GetUserId());
			if (f->winfnoid == F_FIRST_VALUE || f->winfnoid == F_NTH_VALUE)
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
		tuplestore_rescan(s->store);
		cursor->next = 0;
	}
	if (row > cursor->next)
		tuplestore_skiptuples(s->store, row - cursor->next, true);
	if (!tuplestore_gettupleslot(s->store, true, false, cursor->slot))
		elog(ERROR, "foreign window lost a partition row");
	cursor->next = row + 1;
	return cursor->slot;
}

static void
accumulate(WindowReader *s, TupleTableSlot *row)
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
		t = &s->totals[tle->resno - 1];
		if (f->args)
			d = slot_getattr(row, linitial_node(Var, f->args)->varattno, &null);
		if (null)
			continue;
		if (f->winfnoid != F_COUNT_ANY && f->winfnoid != F_COUNT_)
		{
			value = f->winfnoid == F_SUM_INT2 || f->winfnoid == F_AVG_INT2 ?
				DatumGetInt16(d) : DatumGetInt32(d);
			if (f->winfnoid == F_MIN_INT4 || f->winfnoid == F_MAX_INT4)
			{
				if (!t->count || (f->winfnoid == F_MIN_INT4 ? value < t->extreme : value > t->extreme))
					t->extreme = value;
			}
			else if (pg_add_s64_overflow(t->sum, value, &t->sum))
				ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
								errmsg("bigint out of range")));
		}
		t->count++;
	}
}

static bool
load_partition(WindowReader *s)
{
	TupleTableSlot *first = s->ring[0];

	ExecClearTuple(s->output.slot);
	ExecClearTuple(s->peer.slot);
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
		accumulate(s, slot);
		s->loaded++;
		if (slot == s->pending)
			ExecClearTuple(s->pending);
	}
	if (s->loaded)
		s->partitions++;
	return s->loaded != 0;
}

static bool
next_buffered(WindowReader *s)
{
	TupleTableSlot *current;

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
	return true;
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
	if (!(s->store ? next_buffered(s) : next_navigation(s)))
		return NULL;
	foreach_ptr(TargetEntry, tle, s->spec->plan.targetlist)
	{
		int			i = tle->resno - 1;
		bool	   *null = &scan->tts_isnull[i];

		if (IsA(tle->expr, Var))
			scan->tts_values[i] = slot_getattr(s->store ? s->output.slot : s->ring[s->position % s->capacity],
											   ((Var *) tle->expr)->varattno, null);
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

	s->eof = false;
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
	ExecEndNode(outerPlanState(css));
}

static void
reader_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	WindowReader *s = (WindowReader *) css;

	if (s->store)
		ExplainPropertyText("Window Storage", "partition", es);
	else
		ExplainPropertyInteger("Navigation Buffer Rows", NULL, s->capacity, es);
	if (es->analyze)
	{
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
