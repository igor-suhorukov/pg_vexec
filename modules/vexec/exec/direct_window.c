/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Streaming WINDOW UDFs over input in PostgreSQL's partition/order order. */
#include "postgres.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/tlist.h"
#include "parser/parsetree.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"

#include "pg_otel_probe_api.h"
#include "exec/exec.h"
#include "exec/vector_udf.h"
#include "expr/kernel.h"
#include "plan/plan.h"

typedef struct WindowOutput
{
	int			source;
	Oid			function,
				collation;
	List	   *arguments;
	VexecWindowStep step;
	Size		size;
	void	   *state;
	MemoryContext partition_memory;
} WindowOutput;

typedef struct DirectWindow
{
	VexecNode	node;
	PlanState  *child;
	VexecNode  *vector;
	VexecBatch *single,
			   *pending;
	int			replay;
	int			frame,
				preceding;
	int			nkeys;
	AttrNumber *keys;
	FmgrInfo   *equal;
	Oid		   *collations;
	NullableDatum *previous,
			   *current;
	uint64 *span_selection;
	int64 replayed;
	MemoryContext key_memory;
	bool		started;
	WindowOutput *outputs;
	uint64		borrowed,
				calls;
} DirectWindow;

static bool
accepts(WindowAggPath *wp, int *preceding)
{
	WindowClause *win = wp->winclause;
	int			frame = win->frameOptions;
	bool		found = false;
	Size		bytes = 0;

	if (wp->qual || wp->runCondition || !(frame & FRAMEOPTION_ROWS) ||
		!(frame & FRAMEOPTION_END_CURRENT_ROW) || (frame & (FRAMEOPTION_EXCLUDE_GROUP | FRAMEOPTION_EXCLUDE_TIES)))
		return false;
	*preceding = -1;
	if (!(frame & FRAMEOPTION_START_UNBOUNDED_PRECEDING))
	{
		Const	   *offset = (Const *) win->startOffset;

		if (frame & FRAMEOPTION_START_CURRENT_ROW)
			*preceding = 0;
		else if ((frame & FRAMEOPTION_START_OFFSET_PRECEDING) && offset && IsA(offset, Const) &&
				 !offset->constisnull && offset->consttype == INT8OID &&
				 DatumGetInt64(offset->constvalue) >= 0 && DatumGetInt64(offset->constvalue) <= INT_MAX)
			*preceding = DatumGetInt64(offset->constvalue);
		else
			return false;
	}
	foreach_node(SortGroupClause, key, win->partitionClause)
		if (!vexec_kernel_permitted(get_opcode(key->eqop)) || key->eqop >= FirstNormalObjectId)
			return false;
	foreach_ptr(Expr, expr, wp->path.pathtarget->exprs)
	{
		WindowFunc *w = (WindowFunc *) expr;
		const VexecWindowStreamOps *ops;
		Size		size;

		if (list_member(wp->subpath->pathtarget->exprs, expr))
			continue;
		if (!IsA(w, WindowFunc) || w->winagg || w->winref != win->winref ||
			w->ignore_nulls != NO_NULLTREATMENT || w->aggfilter)
			return false;
		foreach_ptr(Expr, arg, w->args)
			if (!IsA(arg, Var) || !list_member(wp->subpath->pathtarget->exprs, arg))
				return false;
		ops = vexec_window_stream_bind(w->winfnoid);
		if (!ops)
			return false;
		size = ops->state_size(frame, *preceding);
		if (!AllocSizeIsValid(size) || bytes + size > (Size) work_mem * 1024)
			return false;
		bytes += size;
		found = true;
	}
	return found;
}

static Plan *
window_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path, List *tlist,
			List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);
	Plan	   *child = linitial(children);
	List	   *outputs = NIL,
			   *keys = NIL;

	foreach_node(SortGroupClause, key, (List *) linitial(path->custom_private))
	{
		TargetEntry *e = get_sortgroupref_tle(key->tleSortGroupRef, child->targetlist);

		keys = lappend(keys, list_make3(makeInteger(e->resno), makeInteger(get_opcode(key->eqop)),
										makeInteger(exprCollation((Node *) e->expr))));
	}
	foreach_ptr(Expr, expr, path->path.pathtarget->exprs)
	{
		TargetEntry *src = tlist_member(expr, child->targetlist);
		List	   *args = NIL;
		WindowFunc *w = src ? NULL : (WindowFunc *) expr;

		if (w)
			foreach_ptr(Expr, arg, w->args)
				args = lappend_int(args, tlist_member(arg, child->targetlist)->resno - 1);
		outputs = lappend(outputs, list_make4(makeInteger(src ? src->resno : 0),
											  makeInteger(w ? w->winfnoid : InvalidOid), args, makeInteger(w ? w->inputcollid : InvalidOid)));
		scan->custom_scan_tlist = lappend(scan->custom_scan_tlist,
										  makeTargetEntry(copyObject(expr), list_length(outputs), NULL, false));
	}
	scan->scan.plan.targetlist = tlist;
	scan->scan.plan.lefttree = child;
	scan->custom_private = list_make4(outputs, keys, lsecond(path->custom_private), lthird(path->custom_private));
	scan->methods = vexec_udf_window_methods();
	return &scan->scan.plan;
}

/* Describe the columns in EXPLAIN's child namespace after setrefs. */
void
vexec_udf_window_finish(CustomScan *scan)
{
	List	   *outputs = linitial(scan->custom_private);

	foreach_node(TargetEntry, tle, scan->custom_scan_tlist)
	{
		List	   *spec = list_nth(outputs, tle->resno - 1);
		int			src = intVal(linitial(spec));
		List	   *child = outerPlan(scan)->targetlist;

		if (src)
			tle->expr = (Expr *) makeVarFromTargetEntry(OUTER_VAR, get_tle_by_resno(child, src));
		else
		{
			WindowFunc *w = (WindowFunc *) tle->expr;
			List	   *args = NIL;

			foreach_int(col, (List *) lthird(spec))
				args = lappend(args, makeVarFromTargetEntry(OUTER_VAR, get_tle_by_resno(child, col + 1)));
			tle->expr = (Expr *) makeFuncExpr(w->winfnoid, w->wintype, args, w->wincollid,
											  w->inputcollid, COERCE_EXPLICIT_CALL);
		}
	}
}

void
vexec_consider_udf_window(PlannerInfo *root, RelOptInfo *rel, VexecPlanState *ps)
{
	static const CustomPathMethods methods = {
		.CustomName = "VecWindowFunction",
		.PlanCustomPath = window_plan
	};
	List	   *paths = NIL;

	if (!vexec_enable_window || (ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE))
		return;
	foreach_ptr(Path, path, rel->pathlist)
	{
		WindowAggPath *wp = (WindowAggPath *) path;
		CustomPath *p;
		int			preceding;

		if (!IsA(wp, WindowAggPath) || !accepts(wp, &preceding))
			continue;
		p = makeNode(CustomPath);
		p->path.pathtype = T_CustomScan;
		p->path.parent = rel;
		p->path.pathtarget = path->pathtarget;
		p->path.rows = path->rows;
		p->path.pathkeys = path->pathkeys;
		p->path.disabled_nodes = path->disabled_nodes;
		p->path.startup_cost = wp->subpath->startup_cost;
		p->path.total_cost = wp->subpath->total_cost + cpu_operator_cost * path->rows * vexec_cpu_tuple_factor;
		p->custom_paths = list_make1(wp->subpath);
		p->custom_private = list_make3(wp->winclause->partitionClause,
									   makeInteger(wp->winclause->frameOptions), makeInteger(preceding));
		p->methods = &methods;
		paths = lappend(paths, p);
	}
	if (paths)
		ps->sorts_built = true;
	foreach_ptr(Path, path, paths)
		add_path(rel, path);
}

static VexecBatch *
descriptor_batch(TupleDesc desc, MemoryContext memory)
{
	VexecType **types = palloc_array(VexecType *, desc->natts);

	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute a = TupleDescAttr(desc, i);

		types[i] = vexec_type_make(a->atttypid, a->atttypmod, a->attcollation);
	}
	return vexec_batch_create(memory, desc->natts, types);
}

/* Only rows requiring PostgreSQL expression replay cross through a slot.
 * Resolve a replay batch a row at a time, so LIMIT cannot expose later errors. */
static bool
window_redo(VexecNode *child, int row)
{
	return (child->redo && vexec_bit(child->redo, row)) ||
		(child->child_redo && vexec_bit(child->child_redo, row));
}

static VexecBatch *
input_batch(DirectWindow *s)
{
	VexecBatch *one = s->single;

	s->span_selection = NULL;

	for (;;)
	{
		TupleTableSlot *slot = NULL;

		if (s->vector)
		{
			VexecNode  *child = s->vector;
			VexecBatch *b = s->pending;

			if (!b || s->replay == b->nrows)
			{
				b = vexec_next_batch(s->child);
				if (!b)
					return NULL;
				s->pending = NULL;
				if (!(child->redo && vexec_bits_any(child->redo, b->nrows)) &&
					!(child->child_redo && vexec_bits_any(child->child_redo, b->nrows)))
				{
					s->borrowed++;
					return b;
				}
				s->pending = b;
				s->replay = 0;
			}
			{
				int start = s->replay;

				if (!window_redo(child, start))
				{
					uint64 *mask;
					int count = 0;

					vexec_batch_reset(one);
					mask = vexec_bitmap_alloc(one, b->nrows, false);
					do
					{
						int row = s->replay++;

						if (!b->selection || vexec_bit(b->selection, row))
						{
							vexec_bit_set(mask, row);
							count++;
						}
					} while (s->replay < b->nrows && !window_redo(child, s->replay));
					if (!count)
						continue;
					s->span_selection = mask;
					s->borrowed++;
					return b;
				}
				s->replay++;
				s->replayed++;
				slot = vexec_resolve_row(child, start);
				if (!slot)
					continue;
			}
		}
		else
		{
			slot = ExecProcNode(s->child);
			if (TupIsNull(slot))
				return NULL;
		}
		vexec_batch_reset(one);
		vexec_batch_begin_rows_limit(one, IsA(s->child->plan, Sort) ? vexec_batch_rows : 1);
		for (;;)
		{
			slot_getallattrs(slot);
			vexec_batch_add_values(one, slot->tts_values, slot->tts_isnull);
			if (one->nrows == one->room)
				break;
			slot = ExecProcNode(s->child);
			if (TupIsNull(slot))
				break;
		}
		vexec_batch_apply_config(one, &s->node.layout);
		return one;
	}
}

static bool
partition_start(DirectWindow *s, VexecBatch *b, int row)
{
	bool		changed = !s->started;
	NullableDatum *current = s->current;

	for (int k = 0; k < s->nkeys; k++)
	{
		NullableDatum *prev = &s->previous[k];

		current[k].value = vexec_vec_datum(b, &b->cols[s->keys[k]], row, &current[k].isnull);
		if (!changed)
			changed = current[k].isnull != prev->isnull || (!prev->isnull &&
															!DatumGetBool(FunctionCall2Coll(&s->equal[k], s->collations[k], prev->value, current[k].value)));
	}
	if (changed)
	{
		MemoryContext old;

		MemoryContextReset(s->key_memory);
		old = MemoryContextSwitchTo(s->key_memory);
		for (int k = 0; k < s->nkeys; k++)
		{
			VexecType  *type = b->types[s->keys[k]];

			s->previous[k] = current[k];
			if (!current[k].isnull)
				s->previous[k].value = datumCopy(current[k].value, type->typbyval, type->typlen);
		}
		MemoryContextSwitchTo(old);
	}
	s->started = true;
	return changed;
}

static bool
fetch_window(VexecNode *node)
{
	DirectWindow *s = (DirectWindow *) node;
	VexecBatch *b = input_batch(s);
	VexecBatch *out = node->in;
	int		   *rows,
			   *runs,
				n = 0,
				nruns = 0;
	MemoryContext saved;

	if (!b)
		return false;
	vexec_batch_reset(out);
	saved = MemoryContextSwitchTo(out->mcxt);
	out->nrows = b->nrows;
	out->selection = s->span_selection ? s->span_selection : b->selection;
	rows = vexec_batch_alloc(out, sizeof(int) * b->nrows);
	runs = vexec_batch_alloc(out, sizeof(int) * (b->nrows + 1));
	for (int i = 0; i < b->nrows; i++)
		if (!out->selection || vexec_bit(out->selection, i))
		{
			if (partition_start(s, b, i))
				runs[nruns++] = n;
			rows[n++] = i;
		}
	runs[nruns] = n;
	for (int c = 0; c < out->ncols; c++)
	{
		WindowOutput *col = &s->outputs[c];
		VexecVectorBatch args = {0};
		VexecVectorOutput result = {0};
		VexecVec   *inputs[FUNC_MAX_ARGS];
		VexecShape	shape;
		int			run = 0,
					from = 0;

		if (col->source)
		{
			out->cols[c] = b->cols[col->source - 1];
			continue;
		}
		foreach_int(arg, col->arguments)
			inputs[args.nargs++] = &b->cols[arg];
		args.args = vexec_vector_inputs(out, inputs, args.nargs);
		args.function = col->function;
		args.collation = col->collation;
		args.nrows = b->nrows;
		vexec_type_shape(out->types[c], &node->layout, &shape);
		vexec_vec_init(out, &out->cols[c], &shape, b->nrows);
		vexec_vector_output(out, &out->cols[c], &result);
		while (from < n)
		{
			if (run < nruns && from == runs[run])
			{
				MemoryContextReset(col->partition_memory);
				col->state = MemoryContextAllocZero(col->partition_memory, Max(col->size, 1));
				run++;
			}
			vexec_vector_selection(&args, rows + from, runs[run] - from);
			col->step(&args, s->frame, s->preceding, col->state, &result);
			s->calls++;
			from = runs[run];
		}
	}
	MemoryContextSwitchTo(saved);
	return true;
}

static void
window_begin(CustomScanState *css, EState *estate, int flags)
{
	DirectWindow *s = (DirectWindow *) css;
	CustomScan *scan = (CustomScan *) css->ss.ps.plan;
	List	   *priv = scan->custom_private;
	List	   *keys = lsecond(priv);
	VexecNode  *node = &s->node;
	TupleDesc	desc = css->ss.ss_ScanTupleSlot->tts_tupleDescriptor;

	vexec_node_begin(node, estate);
	outerPlanState(css) = s->child = ExecInitNode(outerPlan(scan), estate, flags);
	if (vexec_is_vector_state(s->child) && vexec_node_batchable((VexecNode *) s->child))
		s->vector = (VexecNode *) s->child;
	s->single = descriptor_batch(ExecGetResultType(s->child), node->mcxt);
	s->frame = intVal(lthird(priv));
	s->preceding = intVal(lfourth(priv));
	s->key_memory = AllocSetContextCreate(node->mcxt, "window partition key", ALLOCSET_SMALL_SIZES);
	s->nkeys = list_length(keys);
	s->keys = palloc_array(AttrNumber, s->nkeys);
	s->equal = palloc_array(FmgrInfo, s->nkeys);
	s->collations = palloc_array(Oid, s->nkeys);
	s->current = palloc_array(NullableDatum, s->nkeys);
	s->previous = palloc0_array(NullableDatum, s->nkeys);
	foreach_ptr(List, key, keys)
	{
		int			k = foreach_current_index(key);

		s->keys[k] = intVal(linitial(key)) - 1;
		vexec_check_execute(intVal(lsecond(key)), GetUserId());
		fmgr_info(intVal(lsecond(key)), &s->equal[k]);
		s->collations[k] = intVal(lthird(key));
	}
	node->fetch = fetch_window;
	node->input_slot = css->ss.ss_ScanTupleSlot;
	node->input_varno = INDEX_VAR;
	node->ninput = desc->natts;
	node->input_attnos = palloc_array(AttrNumber, desc->natts);
	node->in = descriptor_batch(desc, node->mcxt);
	s->outputs = palloc0_array(WindowOutput, desc->natts);
	foreach_ptr(List, spec, (List *) linitial(priv))
	{
		int			c = foreach_current_index(spec);
		WindowOutput *col = &s->outputs[c];

		node->input_attnos[c] = c + 1;
		col->source = intVal(linitial(spec));
		col->function = intVal(lsecond(spec));
		col->arguments = lthird(spec);
		col->collation = intVal(lfourth(spec));
		if (col->function)
		{
			const VexecWindowStreamOps *ops;

			vexec_check_execute(col->function, GetUserId());
			ops = vexec_window_stream_bind(col->function);
			col->size = ops ? ops->state_size(s->frame, s->preceding) : SIZE_MAX;
			if (!AllocSizeIsValid(col->size))
				elog(ERROR, "window function no longer supplies its streaming kernel");
			col->step = node->layout.format == VEXEC_FORMAT_ARROW ? ops->arrow : ops->postgres;
			col->partition_memory = AllocSetContextCreate(node->mcxt, "window function partition",
														ALLOCSET_SMALL_SIZES);
		}
	}
	vexec_node_compile(node, NIL, scan->scan.plan.targetlist);
}
static TupleTableSlot *
window_exec(CustomScanState *css)
{
	return vexec_node_exec(&((DirectWindow *) css)->node);
}
static void
window_rescan(CustomScanState *css)
{
	DirectWindow *s = (DirectWindow *) css;

	s->started = false;
	s->pending = NULL;
	if (!s->child->chgParam)
		ExecReScan(s->child);
	vexec_node_rescan(&s->node);
}
static void
window_end(CustomScanState *css)
{
	DirectWindow *s = (DirectWindow *) css;

	ExecEndNode(s->child);
	vexec_node_end(&s->node);
}
static void
window_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	DirectWindow *s = (DirectWindow *) css;

	if (es->analyze)
	{
		ExplainPropertyInteger("Borrowed Input Batches", NULL, s->borrowed, es);
		if (s->replayed)
			ExplainPropertyInteger("Window Input Rows Replayed", NULL, s->replayed, es);
		ExplainPropertyInteger("Window Kernel Calls", NULL, s->calls, es);
	}
}
static void
window_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	const DirectWindow *s = (const DirectWindow *) ps;

	attrs->add_int(attrs, "vexec.window_function.borrowed_batches", s->borrowed);
	attrs->add_int(attrs, "vexec.window_function.replayed_rows", s->replayed);
	attrs->add_int(attrs, "vexec.window_function.kernel_calls", s->calls);
}

static const CustomExecMethods window_exec_methods = {
	.CustomName = "VecWindowFunction",
	.BeginCustomScan = window_begin,
	.ExecCustomScan = window_exec,
	.ReScanCustomScan = window_rescan,
	.EndCustomScan = window_end,
	.ExplainCustomScan = window_explain
};

void
vexec_udf_window_report_install(void)
{
	pg_otel_probe_register_node_reporter(&window_exec_methods, window_report,
										 PG_OTEL_PROBE_ABORT_SAFE);
}

static Node *
window_create(CustomScan *scan)
{
	DirectWindow *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->node.css.methods = &window_exec_methods;
	s->node.kind = VEXEC_NODE_INGEST;
	return (Node *) s;
}
const CustomScanMethods *
vexec_udf_window_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "VecWindowFunction",
		.CreateCustomScanState = window_create
	};

	return &methods;
}
