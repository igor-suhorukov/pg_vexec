/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Vector input for ordinary PostgreSQL C WINDOW functions. PostgreSQL owns
 * partition spooling, peer groups, frame arithmetic and exclusion semantics. */
#include "postgres.h"

#include "access/transam.h"
#include "access/xact.h"
#include "access/parallel.h"
#include "catalog/pg_type_d.h"
#include "utils/lsyscache.h"
#include "common/hashfn.h"
#include "port/pg_bitutils.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "parser/parse_oper.h"
#include "utils/array.h"
#include "utils/datum.h"
#include "utils/tuplesort.h"
#include "windowapi.h"

#include "vexec.h"
#include "vexec_window.h"
#include "exec/exec.h"
#include "exec/vector_udf.h"
#include "expr/expr.h"

typedef struct FrameReader
{
	VexecBatch *values;
	VexecLayoutConfig layout;
	Oid			function;
	Oid			collation;
	VexecWindowConsume consume;
	void	   *state;
	MemoryContext caller;
} FrameReader;

static Datum
frame_datum(const VexecWindowBatch *frame, int arg, int row, bool *isnull)
{
	VexecBatch *values = frame->private_data;

	return vexec_vec_datum(values, &values->cols[arg], row, isnull);
}

static void
flush_frame(FrameReader *reader)
{
	VexecBatch *values = reader->values;
	VexecVec   *columns[FUNC_MAX_ARGS];
	VexecWindowBatch frame = {0};
	MemoryContext old;

	if (!values->nrows)
		return;
	for (int i = 0; i < values->ncols; i++)
	{
		VexecShape	shape;

		columns[i] = &values->cols[i];
		vexec_type_shape(columns[i]->type, &reader->layout, &shape);

		/*
		 * Types whose values do not fit the preferred shape retain their
		 * build layout. Consumers inspect the actual descriptor.
		 */
		vexec_vec_convert(values, columns[i], &shape);
	}
	frame.input.function = reader->function;
	frame.input.collation = reader->collation;
	frame.input.nargs = values->ncols;
	frame.input.nrows = frame.input.count = values->nrows;
	frame.input.args = vexec_vector_inputs(values, columns, values->ncols);
	frame.private_data = values;
	frame.datum = frame_datum;
	old = MemoryContextSwitchTo(reader->caller);
	reader->consume(&frame, reader->state);
	MemoryContextSwitchTo(old);
	vexec_batch_reset(values);
}

static void
append_frame(FrameReader *reader, TupleTableSlot *slot)
{
	VexecBatch *values = reader->values;

	if (!values->nrows)
		vexec_batch_begin_rows(values);
	slot_getallattrs(slot);
	vexec_batch_add_values(values, slot->tts_values, slot->tts_isnull);
	if (values->nrows == values->room)
		flush_frame(reader);
}

/* Explicit order first. DISTINCT appends any remaining value arguments so
 * all equal tuples are adjacent, including duplicate NULL tuples. */
static Tuplesortstate *
frame_sort(const VexecWindowSpec *spec, TupleDesc desc, ExprState **equal)
{
	AttrNumber	attrs[FUNC_MAX_ARGS];
	Oid			operators[FUNC_MAX_ARGS],
				equalities[FUNC_MAX_ARGS],
				collations[FUNC_MAX_ARGS];
	bool		nulls_first[FUNC_MAX_ARGS],
				seen[FUNC_MAX_ARGS] = {false};
	int			n = 0;

	for (int i = 0; i < spec->norder + (spec->distinct ? spec->nvalues : 0); i++)
	{
		const VexecWindowOrder *key = i < spec->norder ? &spec->order[i] : NULL;
		int			arg = key ? key->argument : i - spec->norder;
		Form_pg_attribute att;
		Oid			lt,
					equality,
					gt;

		if (arg < 0 || arg >= desc->natts || (spec->distinct && arg >= spec->nvalues))
			elog(ERROR, "invalid vector window sort argument %d", arg);
		if (seen[arg])
			continue;
		seen[arg] = true;
		att = TupleDescAttr(desc, arg);
		get_sort_group_operators(att->atttypid, !key || !key->descending, spec->distinct,
								 key && key->descending, &lt, &equality, &gt, NULL);
		attrs[n] = arg + 1;
		operators[n] = key && key->descending ? gt : lt;
		collations[n] = att->attcollation;
		equalities[n] = equality;
		nulls_first[n++] = key && key->nulls_first;
	}
	if (spec->distinct)
		*equal = execTuplesMatchPrepare(desc, n, attrs, equalities, collations, NULL);
	return n ? tuplesort_begin_heap(desc, n, attrs, operators, collations, nulls_first,
									work_mem, NULL, TUPLESORT_NONE) : NULL;
}

void
vexec_visit_window_args(FunctionCallInfo fcinfo, int first, int filter, const VexecWindowSpec *spec,
			VexecWindowConsume consume, void *state)
{
	WindowObject win = PG_WINDOW_OBJECT();
	WindowFunc *fn = (WindowFunc *) fcinfo->flinfo->fn_expr;
	FrameReader reader = {0};
	TupleDesc	desc;
	TupleTableSlot *input;
	Tuplesortstate *sort;
	VexecType  *types[FUNC_MAX_ARGS];
	ExprState  *equal = NULL;
	MemoryContext work,
				row;
	bool		isout = false;
	int			nargs = PG_NARGS() - first;

	if (!WindowObjectIsValid(win) || !fn || !IsA(fn, WindowFunc) || !spec || !consume ||
		(spec->norder && !spec->order) ||
		spec->nvalues < 1 || spec->nvalues > nargs ||
		spec->norder < 0 || spec->norder > FUNC_MAX_ARGS)
		elog(ERROR, "invalid vector window call");
	WinCheckAndInitializeNullTreatment(win, false, fcinfo);
	reader.caller = CurrentMemoryContext;
	work = AllocSetContextCreate(reader.caller, "vexec window frame", ALLOCSET_DEFAULT_SIZES);
	row = AllocSetContextCreate(work, "vexec window row", ALLOCSET_SMALL_SIZES);
	MemoryContextSwitchTo(work);
	reader.function = fn->winfnoid;
	reader.collation = PG_GET_COLLATION();
	reader.consume = consume;
	reader.state = state;
	reader.layout = vexec_layout_config();
	desc = CreateTemplateTupleDesc(nargs);
	for (int i = 0; i < nargs; i++)
	{
		Node	   *arg = list_nth(fn->args, first + i);

		TupleDescInitEntry(desc, i + 1, NULL, exprType(arg), exprTypmod(arg), 0);
		TupleDescInitEntryCollation(desc, i + 1, exprCollation(arg));
		if (i < spec->nvalues)
			types[i] = vexec_type_make(exprType(arg), exprTypmod(arg), exprCollation(arg));
	}
	TupleDescFinalize(desc);
	reader.values = vexec_batch_create(work, spec->nvalues, types);
	input = MakeSingleTupleTableSlot(desc, &TTSOpsVirtual);
	sort = frame_sort(spec, desc, &equal);
	for (int64 r = 0; !isout; r++)
	{
		CHECK_FOR_INTERRUPTS();
		if (r > PG_INT32_MAX)
			ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
							errmsg("window frame exceeds the PostgreSQL window API offset range")));
		MemoryContextSwitchTo(row);
		ExecClearTuple(input);
		if (filter >= 0)
		{
			bool null;
			Datum pass = WinGetFuncArgInFrame(win, filter, (int) r, WINDOW_SEEK_HEAD, r == 0, &null, &isout);
			if (isout || null || !DatumGetBool(pass))
			{
				MemoryContextSwitchTo(work);
				MemoryContextReset(row);
				continue;
			}
		}
		for (int i = 0; i < nargs; i++)
		{
			Form_pg_attribute att = TupleDescAttr(desc, i);
			Datum		value = WinGetFuncArgInFrame(win, first + i, (int) r, WINDOW_SEEK_HEAD,
													 filter < 0 && r == 0 && i == 0, &input->tts_isnull[i], &isout);

			if (isout)
				break;
			/* WindowAgg reuses its access slot on the next argument fetch. */
			if (!input->tts_isnull[i])
				input->tts_values[i] = datumCopy(value, att->attbyval, att->attlen);
		}
		if (!isout)
		{
			ExecStoreVirtualTuple(input);
			if (sort)
				tuplesort_puttupleslot(sort, input);
			else
				append_frame(&reader, input);
		}
		MemoryContextSwitchTo(work);
		MemoryContextReset(row);
	}
	if (sort)
	{
		TupleTableSlot *out = MakeSingleTupleTableSlot(desc, &TTSOpsMinimalTuple);
		TupleTableSlot *prev = spec->distinct ? MakeSingleTupleTableSlot(desc, &TTSOpsMinimalTuple) : NULL;
		ExprContext *cmp = NULL;

		if (prev)
		{
			cmp = CreateStandaloneExprContext();
			cmp->ecxt_innertuple = prev;
			cmp->ecxt_outertuple = out;
		}
		tuplesort_performsort(sort);
		while (tuplesort_gettupleslot(sort, true, false, out, NULL))
		{
			CHECK_FOR_INTERRUPTS();
			MemoryContextSwitchTo(row);
			if (TupIsNull(prev) || !ExecQualAndReset(equal, cmp))
			{
				append_frame(&reader, out);
				if (prev)
					ExecCopySlot(prev, out);
			}
			MemoryContextSwitchTo(work);
			MemoryContextReset(row);
		}
		if (prev)
		{
			FreeExprContext(cmp, true);
			ExecDropSingleTupleTableSlot(prev);
		}
		ExecDropSingleTupleTableSlot(out);
		tuplesort_end(sort);
	}
	flush_frame(&reader);
	ExecDropSingleTupleTableSlot(input);
	MemoryContextSwitchTo(reader.caller);
	MemoryContextDelete(work);
}

static void
visit_frame(FunctionCallInfo fcinfo, const VexecWindowSpec *spec,
			VexecWindowConsume consume, void *state)
{
	vexec_visit_window_args(fcinfo, 0, -1, spec, consume, state);
}

typedef struct FindWindow
{
	WindowFunc *fn;
	WindowAggState *owner;
} FindWindow;

static bool
find_window(PlanState *ps, FindWindow *find)
{
	if (IsA(ps, WindowAggState))
	{
		WindowAggState *ws = (WindowAggState *) ps;
		ListCell   *lc;

		foreach(lc, ws->funcs)
			if (((WindowFuncExprState *) lfirst(lc))->wfunc == find->fn)
		{
			find->owner = ws;
			return true;
		}
	}
	return planstate_tree_walker(ps, find_window, find);
}

WindowAggState *
vexec_window_owner(FunctionCallInfo fcinfo)
{
	PlanState *root = vexec_running_plan();
	FindWindow find = {(WindowFunc *) fcinfo->flinfo->fn_expr, NULL};
	return root && find_window(root, &find) ? find.owner : NULL;
}

typedef struct FrameCache
{
	bool		checked;
	bool		eligible;
	int			options;
	int			startoff,
				endoff;
	int			budget;
	WindowAggState *owner;
	AttrNumber	range_key;
	bool		guard_bounds;
	bool		key_byval;
	int16		key_len;
	int64		length;
	int64		first;
	int			count;
	MemoryContext memory;
	VexecBatch *output;
} FrameCache;

/* Only speculate with core numeric in_range functions whose nonnegative
 * offsets cannot raise errors for values in later, possibly unrequested rows. */
static bool
numeric_offset(Node *expr)
{
	Const *c;

	if (!expr)
		return true;
	if (!IsA(expr, Const))
		return false;
	c = (Const *) expr;
	if (c->constisnull)
		return false;
	switch (c->consttype)
	{
		case INT2OID: return DatumGetInt16(c->constvalue) >= 0;
		case INT4OID: return DatumGetInt32(c->constvalue) >= 0;
		case INT8OID: return DatumGetInt64(c->constvalue) >= 0;
		case FLOAT8OID: return DatumGetFloat8(c->constvalue) >= 0;
		default: return false;
	}
}

static bool
frame_cache_init(FunctionCallInfo fcinfo, FrameCache *cache)
{
	PlanState  *root = vexec_running_plan();
	FindWindow	find = {(WindowFunc *) fcinfo->flinfo->fn_expr, NULL};
	WindowAgg  *plan;
	Plan	   *input;
	ListCell   *lc;

	if (!root || !PG_NARGS() || !find_window(root, &find))
		return false;
	plan = (WindowAgg *) find.owner->ss.ps.plan;
	input = outerPlan(plan);

	/*
	 * Lookahead may only read already-computed tuple values. Both Sort
	 * and VecWindowHashAgg consume their input before returning a row.
	 */
	if (!input || !(IsA(input, Sort) ||
					(IsA(input, CustomScan) && ((CustomScan *) input)->methods == vexec_window_methods())) ||
		plan->runCondition || find.fn->ignore_nulls != NO_NULLTREATMENT)
		return false;
	foreach(lc, find.fn->args)
		if (!IsA(lfirst(lc), Var) && !IsA(lfirst(lc), Const))
		return false;
	for (int i = 0; i < plan->partNumCols; i++)
		if (plan->partOperators[i] >= FirstNormalObjectId)
			return false;
	for (int i = 0; i < plan->ordNumCols; i++)
		if (plan->ordOperators[i] >= FirstNormalObjectId)
			return false;
	cache->options = plan->frameOptions;
	cache->owner = find.owner;
	if ((cache->options & FRAMEOPTION_RANGE) && (plan->startOffset || plan->endOffset))
	{
		Form_pg_attribute key;

		/* Opfamily callbacks installed by extensions may have side effects. */
		if (plan->ordNumCols != 1 ||
			(plan->startOffset && (plan->startInRangeFunc >= FirstNormalObjectId ||
									FmgrHookIsNeeded(plan->startInRangeFunc))) ||
			(plan->endOffset && (plan->endInRangeFunc >= FirstNormalObjectId ||
									FmgrHookIsNeeded(plan->endInRangeFunc))))
			return false;
		cache->range_key = plan->ordColIdx[0];
		key = TupleDescAttr(find.owner->temp_slot_1->tts_tupleDescriptor, cache->range_key-1);
		cache->key_len = key->attlen;
		cache->key_byval = key->attbyval;
		cache->guard_bounds = !numeric_offset(plan->startOffset) || !numeric_offset(plan->endOffset);
		if (cache->guard_bounds && (IsInParallelMode() || IsParallelWorker()))
			return false;
	}
	else
	{
		/* Core has evaluated these offsets, checked their types and rejected
		 * negatives. A larger offset spans every row in a bounded chunk. */
		if (plan->startOffset)
			cache->startoff = Min(DatumGetInt64(find.owner->startOffsetValue), (int64) PG_INT32_MAX);
		if (plan->endOffset)
			cache->endoff = Min(DatumGetInt64(find.owner->endOffsetValue), (int64) PG_INT32_MAX);
	}
	cache->budget = vexec_batch_rows;
	cache->length = PG_INT64_MAX;
	cache->memory = AllocSetContextCreate(GetMemoryChunkContext(cache), "vexec window outputs",
										  ALLOCSET_DEFAULT_SIZES);
	return true;
}

static void
add_span(VexecWindowFrame *frame, int start, int end)
{
	if (start < end)
		frame->spans[frame->nspans++] = (VexecWindowSpan)
	{
		start, end
	};
}

static int
clamped(int64 i, int count)
{
	return (int) Max(0, Min(i, count));
}

/* Find the first key on or beyond the frame head, or strictly past
 * the frame tail. NULL peer ordering is independent of direction. */
static int
range_boundary(FrameCache *cache, const NullableDatum *keys, int row, int n, bool head)
{
	WindowAggState *ws = cache->owner;
	bool sub = (cache->options & (head ? FRAMEOPTION_START_OFFSET_PRECEDING :
										FRAMEOPTION_END_OFFSET_PRECEDING)) != 0;
	bool less = !head;
	int lo = 0, hi = n;

	if (!ws->inRangeAsc)
	{
		sub = !sub;
		less = !less;
	}
	while (lo < hi)
	{
		int mid = lo + (hi-lo)/2;
		bool reached;

		if (keys[mid].isnull || keys[row].isnull)
		{
			if (keys[mid].isnull == keys[row].isnull)
				reached = head;
			else
				reached = keys[row].isnull == ws->inRangeNullsFirst;
		}
		else
		{
			bool in_range = DatumGetBool(FunctionCall5Coll(head ? &ws->startInRangeFunc : &ws->endInRangeFunc,
				ws->inRangeColl, keys[mid].value, keys[row].value,
				head ? ws->startOffsetValue : ws->endOffsetValue, BoolGetDatum(sub), BoolGetDatum(less)));
			reached = head ? in_range : !in_range;
		}
		if (reached)
			hi = mid;
		else
			lo = mid+1;
	}
	return lo;
}

/* For ROWS, units are rows. For RANGE CURRENT ROW and GROUPS they are
 * peer groups and bounds[] converts an exclusive unit offset to a row. */
static bool
make_frame(FrameCache *cache, VexecWindowFrame *frame, int row, int n,
		   int group, int ngroups, const int *bounds, const NullableDatum *keys, bool more)
{
	int			f = cache->options;
	bool		rows = (f & FRAMEOPTION_ROWS) != 0;
	int			unit = rows ? row : group;
	int			max = rows ? n : ngroups;
	int			start = f & FRAMEOPTION_START_UNBOUNDED_PRECEDING ? 0 :
		clamped((int64) unit + (f & FRAMEOPTION_START_OFFSET_PRECEDING ? -cache->startoff : cache->startoff), max);
	int			end = f & FRAMEOPTION_END_UNBOUNDED_FOLLOWING ? max :
		clamped((int64) unit + 1 + (f & FRAMEOPTION_END_OFFSET_PRECEDING ? -cache->endoff : cache->endoff), max);

	if (!rows)
	{
		start = bounds[start];
		end = bounds[end];
	}
	if (keys && (f & (FRAMEOPTION_START_OFFSET_FOLLOWING | FRAMEOPTION_START_OFFSET_PRECEDING)))
		start = range_boundary(cache, keys, row, n, true);
	if (keys && (f & (FRAMEOPTION_END_OFFSET_FOLLOWING | FRAMEOPTION_END_OFFSET_PRECEDING)))
		end = range_boundary(cache, keys, row, n, false);
	/* The final peer group might continue in the next chunk. A clipped
	 * exclusive end at n cannot prove that the frame ends here. */
	if (more && end == n)
		return false;
	frame->row = row;
	if (f & FRAMEOPTION_EXCLUDE_CURRENT_ROW)
	{
		add_span(frame, start, Min(end, row));
		add_span(frame, Max(start, row + 1), end);
	}
	else if (f & (FRAMEOPTION_EXCLUDE_GROUP | FRAMEOPTION_EXCLUDE_TIES))
	{
		add_span(frame, start, Min(end, bounds[group]));
		if ((f & FRAMEOPTION_EXCLUDE_TIES) && row >= start && row < end)
			add_span(frame, row, row + 1);
		add_span(frame, Max(start, bounds[group + 1]), end);
	}
	else
		add_span(frame, start, end);
	return true;
}

typedef struct ChunkBounds
{
	FrameCache *cache;
	VexecWindowFrame *frames;
	const int *peers;
	const NullableDatum *keys;
	int start, nrows, ngroups;
	bool more;
} ChunkBounds;

static void
build_frames(void *opaque)
{
	ChunkBounds *chunk = opaque;
	FrameCache *cache = chunk->cache;
	int group = 0;

	for (int i = 0; i < cache->count; i++)
	{
		int row = chunk->start + i;

		while (group+1 < chunk->ngroups && row >= chunk->peers[group+1])
			group++;
		if (!make_frame(cache, &chunk->frames[i], row, chunk->nrows, group, chunk->ngroups,
						chunk->peers, chunk->keys, chunk->more))
		{
			cache->count = i;
			break;
		}
	}
}

static bool
evaluate_chunk(FunctionCallInfo fcinfo, FrameCache *cache, VexecWindowEvaluate evaluate, int64 current)
{
	WindowObject win = PG_WINDOW_OBJECT();
	WindowFunc *fn = (WindowFunc *) fcinfo->flinfo->fn_expr;
	int			f = cache->options;
	bool		peers = !(f & FRAMEOPTION_ROWS) || (f & (FRAMEOPTION_EXCLUDE_GROUP | FRAMEOPTION_EXCLUDE_TIES));
	int			budget = cache->budget;
	int64		base = 0;
	int			n;
	int			start;
	int			ngroups = 0;
	ChunkBounds chunk;
	int		   *bounds;
	NullableDatum *keys;
	VexecWindowFrame *frames;
	VexecType  *types[FUNC_MAX_ARGS];
	VexecVec   *cols[FUNC_MAX_ARGS];
	VexecBatch *input;
	VexecVectorBatch batch = {0};
	VexecVectorOutput out = {0};
	VexecLayoutConfig layout = vexec_layout_config();
	VexecType  *rtype;
	VexecShape	shape;
	MemoryContext old;

	MemoryContextReset(cache->memory);
	old = MemoryContextSwitchTo(cache->memory);
	if (current > 0)
	{
		bool null, out;
		WinGetFuncArgInFrame(win, 0, 0, WINDOW_SEEK_HEAD, false, &null, &out);
		base = Min(current, cache->owner->frameheadpos);
	}
	if (current-base >= budget)
	{
		MemoryContextSwitchTo(old);
		return false;
	}
	start = (int) (current - base);
	n = (int) Min(cache->length - base, budget);
	keys = cache->range_key ? palloc_array(NullableDatum, n) : NULL;
	bounds = palloc_array(int, n + 1);
	for (int i = 0; i < PG_NARGS(); i++)
	{
		Node	   *arg = list_nth(fn->args, i);

		types[i] = vexec_type_make(exprType(arg), exprTypmod(arg), exprCollation(arg));
	}
	input = vexec_batch_create(cache->memory, PG_NARGS(), types);
	vexec_batch_begin_rows_limit(input, n);
	for (int i = 0; i < n; i++)
	{
		Datum		values[FUNC_MAX_ARGS];
		bool		nulls[FUNC_MAX_ARGS];
		bool		isout;

		CHECK_FOR_INTERRUPTS();
		for (int j = 0; j < PG_NARGS(); j++)
		{
			values[j] = WinGetFuncArgInPartition(win, j, i - start, WINDOW_SEEK_CURRENT, false,
												 &nulls[j], &isout);
			if (isout)
				break;
			if (!nulls[j] && !types[j]->typbyval)
				values[j] = datumCopy(values[j], false, types[j]->typlen);
		}
		if (isout)
		{
			n = i;
			cache->length = base + n;
			break;
		}
		if (keys)
		{
			/* The last partition fetch evaluated a simple Var/Const against
			 * this slot. The sort key need not be a function argument. */
			TupleTableSlot *slot = cache->owner->ss.ps.ps_ExprContext->ecxt_outertuple;
			keys[i].value = slot_getattr(slot, cache->range_key, &keys[i].isnull);
			if (!keys[i].isnull && !cache->key_byval)
				keys[i].value = datumCopy(keys[i].value, false, cache->key_len);
		}
		if (peers && (i == 0 || !WinRowsArePeers(win, base + i - 1, base + i)))
			bounds[ngroups++] = i;
		vexec_batch_add_values(input, values, nulls);
	}
	bounds[ngroups] = n;
	cache->first = current;
	cache->count = n - start;
	if (n == budget && base+n < cache->length)
	{
		bool null, out;
		WinGetFuncArgInPartition(win, 0, n-start, WINDOW_SEEK_CURRENT, false, &null, &out);
		if (out)
			cache->length = base+n;
	}
	frames = palloc0_array(VexecWindowFrame, cache->count);
	chunk = (ChunkBounds) {cache, frames, bounds, keys, start, n, ngroups, base+n < cache->length};
	if (cache->guard_bounds)
	{
		/* Calendar/numeric arithmetic may overflow for a later output.
		 * Replay on demand through WindowAgg's normal frame API. */
		if (!vexec_try_batch(build_frames, &chunk))
			cache->count = 0;
	}
	else
		build_frames(&chunk);
	if (!cache->count)
	{
		MemoryContextSwitchTo(old);
		return false;
	}
	for (int i = 0; i < PG_NARGS(); i++)
	{
		cols[i] = &input->cols[i];
		vexec_type_shape(types[i], &layout, &shape);
		vexec_vec_convert(input, cols[i], &shape);
	}
	batch.args = vexec_vector_inputs(input, cols, PG_NARGS());
	batch.function = fn->winfnoid;
	batch.collation = fn->inputcollid;
	batch.nargs = PG_NARGS();
	batch.count = batch.nrows = n;
	rtype = vexec_type_make(fn->wintype, -1, fn->wincollid);
	cache->output = vexec_batch_create(cache->memory, 1, &rtype);
	cache->output->nrows = cache->count;
	vexec_type_shape(rtype, &layout, &shape);
	vexec_vec_init(cache->output, &cache->output->cols[0], &shape, cache->count);
	vexec_vector_output(cache->output, &cache->output->cols[0], &out);
	evaluate(&batch, frames, cache->count, &out);
	vexec_batch_free(input);
	WinSetMarkPosition(win, base);
	MemoryContextSwitchTo(old);
	return true;
}

static bool
evaluate_frames(FunctionCallInfo fcinfo, VexecWindowEvaluate evaluate, Datum *result)
{
	WindowObject win = PG_WINDOW_OBJECT();
	FrameCache *cache;
	int64		row;

	if (!WindowObjectIsValid(win))
		return false;
	WinCheckAndInitializeNullTreatment(win, false, fcinfo);
	cache = WinGetPartitionLocalMemory(win, sizeof(FrameCache));
	if (!cache->checked)
	{
		cache->checked = true;
		cache->eligible = vexec_enable_window &&
			(vexec_mode == VEXEC_MODE_FORCE || vexec_mode == VEXEC_MODE_AUTO) &&
			WinGetCurrentPosition(win) == 0 && frame_cache_init(fcinfo, cache);
	}
	if (!cache->eligible)
		return false;
	row = WinGetCurrentPosition(win);
	if (!cache->count || row < cache->first || row >= cache->first + cache->count)
	{
		if (!evaluate_chunk(fcinfo, cache, evaluate, row))
		{
			cache->eligible = false;
			MemoryContextReset(cache->memory);
			return false;
		}
	}
	*result = vexec_vec_datum(cache->output, &cache->output->cols[0],
							  (int) (row - cache->first), &fcinfo->isnull);
	return true;
}

void
vexec_window_install(void)
{
	static const VexecWindowAPI api = {visit_frame, evaluate_frames};

	*(const VexecWindowAPI **) find_rendezvous_variable(VEXEC_WINDOW_RENDEZVOUS) = &api;
}

PG_FUNCTION_INFO_V1(vexec_window_count_distinct);
PG_FUNCTION_INFO_V1(vexec_window_array_by);
PG_FUNCTION_INFO_V1(vexec_window_array_distinct);

static void
count_values(const VexecWindowBatch *batch, void *state)
{
	int64	   *count = state;

	for (int i = 0; i < batch->input.count; i++)
		if (vexec_vector_slot(&batch->input.args[0], i) >= 0)
			(*count)++;
}

/* Change membership only on the portions of a frame that crossed a
 * boundary. Duplicates leaving the frame disappear on their last copy. */
static void
change_counts(const VexecWindowFrame *from, const VexecWindowFrame *other,
			  const int *slots, int *counts, int delta, int *distinct)
{
	for (int i = 0; i < from->nspans; i++)
	{
		int			pos = from->spans[i].start;
		int			end = from->spans[i].end;

		for (int j = 0; j <= other->nspans && pos < end; j++)
		{
			int			stop = j == other->nspans ? end : Min(end, other->spans[j].start);

			for (; pos < stop; pos++)
			{
				int			s = slots[pos];

				if (s < 0)
					continue;
				if (counts[s] == 0)
					(*distinct)++;
				counts[s] += delta;
				if (counts[s] == 0)
					(*distinct)--;
			}
			if (j < other->nspans)
				pos = Max(pos, other->spans[j].end);
		}
	}
}

static void
count_int_frames(const VexecVectorBatch *batch, const VexecWindowFrame *frames,
				 int count, VexecVectorOutput *out)
{
	const VexecVectorInput *x = &batch->args[0];
	const int32 *values = vexec_vector_values(x)->values;
	int			size = pg_nextpower2_32(2 * batch->nrows);
	int		   *slots = palloc_array(int, batch->nrows);
	int		   *keys = palloc_array(int32, size);
	int		   *counts = palloc0_array(int, size);
	bool	   *used = palloc0_array(bool, size);
	VexecWindowFrame empty = {0};
	const VexecWindowFrame *prev = &empty;
	int			distinct = 0;

	for (int i = 0; i < batch->nrows; i++)
	{
		int			pos = vexec_vector_slot(x, i);

		if (pos < 0)
			slots[i] = -1;
		else
		{
			int32		key = values[pos];
			int			slot = murmurhash32((uint32) key) & (size - 1);

			while (used[slot] && keys[slot] != key)
				slot = (slot + 1) & (size - 1);
			keys[slot] = key;
			used[slot] = true;
			slots[i] = slot;
		}
	}
	for (int i = 0; i < count; i++)
	{
		change_counts(prev, &frames[i], slots, counts, -1, &distinct);
		change_counts(&frames[i], prev, slots, counts, 1, &distinct);
		((int64 *) out->values)[i] = distinct;
		vexec_vector_valid(out, i);
		prev = &frames[i];
	}
}

Datum
vexec_window_count_distinct(PG_FUNCTION_ARGS)
{
	const VexecWindowSpec spec = {1, true, 0, NULL};
	int64		count = 0;
	Datum		result;

	if (get_fn_expr_argtype(fcinfo->flinfo, 0) == INT4OID &&
		evaluate_frames(fcinfo, count_int_frames, &result))
		return result;
	visit_frame(fcinfo, &spec, count_values, &count);
	PG_RETURN_INT64(count);
}

static void
collect_values(const VexecWindowBatch *batch, void *state)
{
	ArrayBuildState **array = state;
	Oid			type = batch->input.args[0].type;

	for (int i = 0; i < batch->input.count; i++)
	{
		bool		isnull;
		Datum		value = batch->datum(batch, 0, i, &isnull);

		*array = accumArrayResult(*array, value, isnull, type, CurrentMemoryContext);
	}
}

static Datum
window_array(FunctionCallInfo fcinfo, bool distinct)
{
	VexecWindowOrder key = {distinct ? 0 : 1, false, false};
	VexecWindowSpec spec = {1, distinct, 1, &key};
	ArrayBuildState *array = NULL;

	visit_frame(fcinfo, &spec, collect_values, &array);
	if (!array)
		PG_RETURN_NULL();
	return makeArrayResult(array, CurrentMemoryContext);
}

Datum
vexec_window_array_by(PG_FUNCTION_ARGS)
{
	return window_array(fcinfo, false);
}

Datum
vexec_window_array_distinct(PG_FUNCTION_ARGS)
{
	return window_array(fcinfo, true);
}
