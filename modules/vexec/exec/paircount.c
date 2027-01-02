/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* A strict binary predicate fused with plain COUNT(*). Decode bounded build
 * blocks, compare 64 pairs at a time, and count masks without join tuples.
 * Rewind only a spillable key spool, never a potentially expensive input. */
#include "postgres.h"

#include <math.h>
#include "catalog/pg_class.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type_d.h"
#include "commands/explain.h"
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/restrictinfo.h"
#include "optimizer/tlist.h"
#include "port/pg_bitutils.h"
#include "utils/datum.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"
#include "varatt.h"

#include "vexec.h"
#include "vexec_kernels.h"
#include "pg_otel_probe_api.h"
#include "exec/exec.h"
#include "expr/kernel.h"
#include "plan/plan.h"

typedef struct PairCountState
{
	CustomScanState css;
	VexecDeclared binding;
	VexecDecodedPairs pairs;
	const VexecDecodedOps *decoded;
	const VexecDecodedBatchOps *batch_ops;
	FmgrInfo original;
	AttrNumber probe_key, build_key;
	int probe_arg;
	MemoryContext block;
	Tuplestorestate *probes;
	Tuplestorestate *builds;
	TupleTableSlot *build_slot;
	bool guarded, inputs_safe;
	TupleTableSlot *probe_slot;
	TupleTableSlot *pending_slot;
	int capacity;
	Size budget;
	bool pending, done;
	uint64 blocks, pairs_tested, rechecks, decoded_values;
	int64 total;
} PairCountState;

static VexecDecodedPairs
bound_pairs(const VexecDeclared *binding, bool *guarded)
{
	const VexecKernelPack *pack = binding->pack;
	VexecDecodedPairs pairs = NULL;

	*guarded = false;
	if (pack->minor >= 11 && VEXEC_KERNEL_PACK_HAS(pack, count_pairs) && pack->count_pairs)
		pairs = pack->count_pairs(binding->decl);
	if (!pairs && pack->minor >= 13 && VEXEC_KERNEL_PACK_HAS(pack, pair_safe) &&
		pack->guarded_count_pairs && pack->pair_safe)
	{
		pairs = pack->guarded_count_pairs(binding->decl);
		*guarded = pairs != NULL;
	}
	return pairs;
}

static Plan *
pair_count_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path,
				List *target, List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);
	List *info = path->custom_private;
	TargetEntry *probe = tlist_member(linitial(info), ((Plan *) linitial(children))->targetlist);
	TargetEntry *build = tlist_member(lsecond(info), ((Plan *) lsecond(children))->targetlist);
	Aggref *count = list_nth(info, 4);

	if (!probe || !build)
		elog(ERROR, "pair count key missing from input");
	scan->scan.plan.targetlist = target;
	/* The scan produces only the count. Core rewrites its Aggref in the
	 * final projection to INDEX_VAR; constants, volatile calls and other
	 * aggregate-result expressions execute once, after all pairs. */
	scan->custom_scan_tlist = list_make1(makeTargetEntry((Expr *) copyObject(count), 1, NULL, false));
	scan->custom_private = list_make4(makeInteger(probe->resno), makeInteger(build->resno),
									copyObject(lthird(info)), copyObject(lfourth(info)));
	scan->scan.plan.lefttree = linitial(children);
	scan->scan.plan.righttree = lsecond(children);
	scan->methods = vexec_pair_count_methods();
	return &scan->scan.plan;
}

static const CustomPathMethods pair_count_path = {
	.CustomName = "SpatialPairCount", .PlanCustomPath = pair_count_plan
};

static const VexecDecodedBatchOps *
packed_ops(const VexecDeclared *binding)
{
	const VexecKernelPack *pack = binding->pack;

	if (pack->minor >= 12 && VEXEC_KERNEL_PACK_HAS(pack, decoded_batch) &&
		pack->decoded_batch && pack->decoded_batch->supports(binding->decl))
		return pack->decoded_batch;
	return NULL;
}

static Size
decoded_row_size(const VexecDeclared *binding)
{
	const VexecDecodedBatchOps *batch = packed_ops(binding);

	return vexec_pack_decoded(binding->pack, binding->decl)->value_size + sizeof(Datum) +
		(batch ? (batch->size(64) + 63) / 64 : 0);
}

/* Both children are plain, unparameterized base relations. Materializing
 * keys ahead of a pair test must not move an error or a side effect. */
static bool
safe_input(PlannerInfo *root, Path *path)
{
	RelOptInfo *rel = path->parent;
	RangeTblEntry *rte;
	ListCell *lc;

	if (rel->reloptkind != RELOPT_BASEREL || path->param_info || path->parallel_aware ||
		rel->lateral_relids || IS_GROUPED_REL(rel))
		return false;
	rte = root->simple_rte_array[rel->relid];
	if (!rte || rte->rtekind != RTE_RELATION || rte->relkind != RELKIND_RELATION ||
		rte->tablesample || rte->securityQuals)
		return false;
	foreach(lc, rel->baserestrictinfo)
	{
		RestrictInfo *ri = lfirst_node(RestrictInfo, lc);

		if (ri->security_level || contain_volatile_functions((Node *) ri->clause) ||
			contain_subplans((Node *) ri->clause) || vexec_expr_may_raise((Node *) ri->clause))
			return false;
	}
	foreach(lc, path->pathtarget->exprs)
		if (!IsA(lfirst(lc), Var))
			return false;
	return true;
}

/* One plain count, possibly referenced more than once or surrounded by
 * scalar expressions. No input Vars or other aggregates may escape it. */
static bool
count_target_walker(Node *node, Aggref **count)
{
	if (!node)
		return false;
	if (IsA(node, Aggref))
	{
		Aggref *a = (Aggref *) node;

		if (a->aggfnoid != F_COUNT_ || !a->aggstar || a->aggfilter || a->aggorder ||
			a->aggdistinct || a->agglevelsup || a->aggsplit != AGGSPLIT_SIMPLE ||
			(*count && !equal(*count, a)))
			return true;
		*count = a;
		return false;
	}
	if (IsA(node, Var) || IsA(node, GroupingFunc) || IsA(node, WindowFunc) ||
		IsA(node, SubLink) || IsA(node, SubPlan) || IsA(node, AlternativeSubPlan) ||
		(IsA(node, FuncExpr) && ((FuncExpr *) node)->funcretset))
		return true;
	return expression_tree_walker(node, count_target_walker, count);
}

void
vexec_consider_pair_count(PlannerInfo *root, RelOptInfo *input, RelOptInfo *output,
						 GroupPathExtraData *extra, VexecPlanState *ps)
{
	Aggref *count = NULL;
	ListCell *lc;

	if ((ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE) ||
		root->parse->groupClause || root->parse->groupingSets || extra->havingQual ||
		root->parse->hasRowSecurity || root->join_info_list || input->lateral_relids ||
		bms_num_members(input->relids) != 2)
		return;
	if (count_target_walker((Node *) output->reltarget->exprs, &count) || !count)
		return;
	foreach(lc, input->pathlist)
	{
		NestPath *join = lfirst(lc);
		RestrictInfo *ri;
		OpExpr *op;
		Var *a, *b;
		Path *probe, *build;
		VexecDeclared bound;
		CustomPath *path;
		Oid fn;
		int probe_arg = 0;
		bool guarded;
		const VexecDecodedOps *decoded;
		double blocks, pages;

		if (!IsA(join, NestPath) || join->jpath.jointype != JOIN_INNER ||
			join->jpath.path.param_info || join->jpath.outerjoinpath->param_info ||
			join->jpath.innerjoinpath->param_info || list_length(join->jpath.joinrestrictinfo) != 1)
			continue;
		ri = linitial_node(RestrictInfo, join->jpath.joinrestrictinfo);
		if (ri->pseudoconstant || ri->security_level || !IsA(ri->clause, OpExpr))
			continue;
		op = (OpExpr *) ri->clause;
		if (op->opresulttype != BOOLOID || list_length(op->args) != 2 ||
			!IsA(linitial(op->args), Var) || !IsA(lsecond(op->args), Var))
			continue;
		a = linitial(op->args);
		b = lsecond(op->args);
		if (!bms_is_member(a->varno, input->relids) || !bms_is_member(b->varno, input->relids) ||
			get_typlen(a->vartype) != -1 || get_typlen(b->vartype) != -1)
			continue;
		fn = get_opcode(op->opno);
		if (!func_strict(fn) || func_volatile(fn) != PROVOLATILE_IMMUTABLE ||
			!vexec_declared_find(fn, &bound) || !bound_pairs(&bound, &guarded) ||
			!(decoded = vexec_pack_decoded(bound.pack, bound.decl)) ||
			!decoded->supports(bound.decl))
			continue;
		/* Use base paths, not a Material path belonging to the native loop. */
		probe = root->simple_rel_array[a->varno]->cheapest_total_path;
		build = root->simple_rel_array[b->varno]->cheapest_total_path;
		if (a->varno == b->varno || a->varlevelsup || b->varlevelsup ||
			a->varattno <= 0 || b->varattno <= 0 ||
			!safe_input(root, probe) || !safe_input(root, build) ||
			!list_member(probe->pathtarget->exprs, a) || !list_member(build->pathtarget->exprs, b))
			continue;
		if ((guarded && bms_is_member(b->varno, join->jpath.outerjoinpath->parent->relids)) ||
			(!guarded && build->rows > probe->rows))
		{
			Path *tmp = probe;
			Var *v = a;

			probe = build; build = tmp;
			a = b; b = v;
			probe_arg = 1;
		}
		if (ps->mode == VEXEC_MODE_AUTO && probe->rows * build->rows < vexec_min_rows)
			continue;
		blocks = Max(1, ceil(build->rows / Max(1, Min(vexec_batch_rows,
			(double) work_mem * 256 / decoded_row_size(&bound)))));
		pages = Max(0, probe->rows * (probe->pathtarget->width + 32) - work_mem * 512.0) / BLCKSZ;
		path = makeNode(CustomPath);
		path->path.pathtype = T_CustomScan;
		path->path.parent = output;
		path->path.pathtarget = output->reltarget;
		path->path.rows = 1;
		path->path.disabled_nodes = probe->disabled_nodes + build->disabled_nodes;
		path->path.total_cost = probe->total_cost + build->total_cost +
			cpu_tuple_cost * (probe->rows * blocks + build->rows) +
			cpu_operator_cost * 10 * (probe->rows * blocks + build->rows) +
			cpu_operator_cost * 0.5 * probe->rows * build->rows +
			seq_page_cost * pages * (1 + blocks);
		path->path.total_cost += output->reltarget->cost.startup + output->reltarget->cost.per_tuple;
		path->path.startup_cost = path->path.total_cost;
		path->custom_paths = list_make2(probe, build);
		path->custom_private = list_make5(a, b, makeInteger(fn), makeInteger(probe_arg), count);
		path->methods = &pair_count_path;
		add_path(output, &path->path);
		return;
	}
}

static void
pair_count_begin(CustomScanState *css, EState *estate, int flags)
{
	PairCountState *s = (PairCountState *) css;
	List *info = ((CustomScan *) css->ss.ps.plan)->custom_private;
	Oid fn = (Oid) intVal(lthird(info));
	TupleDesc desc;
	TupleDesc input;

	s->probe_key = intVal(linitial(info));
	s->build_key = intVal(lsecond(info));
	s->probe_arg = intVal(lfourth(info));
	if (!vexec_declared_find(fn, &s->binding) ||
		!(s->pairs = bound_pairs(&s->binding, &s->guarded)))
		elog(ERROR, "pair count lost its kernel pack binding");
	s->decoded = vexec_pack_decoded(s->binding.pack, s->binding.decl);
	s->batch_ops = packed_ops(&s->binding);
	fmgr_info(fn, &s->original);
	outerPlanState(css) = ExecInitNode(outerPlan(css->ss.ps.plan), estate, flags);
	innerPlanState(css) = ExecInitNode(innerPlan(css->ss.ps.plan), estate, flags);
	input = ExecGetResultType(outerPlanState(css));
	desc = CreateTemplateTupleDesc(1);
	TupleDescInitEntry(desc, 1, NULL, TupleDescAttr(input, s->probe_key - 1)->atttypid,
					   TupleDescAttr(input, s->probe_key - 1)->atttypmod, 0);
	TupleDescFinalize(desc);
	s->probe_slot = ExecInitExtraTupleSlot(estate, desc, &TTSOpsMinimalTuple);
	if (s->guarded)
	{
		input = ExecGetResultType(innerPlanState(css));
		desc = CreateTemplateTupleDesc(1);
		TupleDescInitEntry(desc, 1, NULL, TupleDescAttr(input, s->build_key-1)->atttypid,
						   TupleDescAttr(input, s->build_key-1)->atttypmod, 0);
		TupleDescFinalize(desc);
		s->build_slot = ExecInitExtraTupleSlot(estate, desc, &TTSOpsMinimalTuple);
	}
	s->capacity = Max(1, Min(vexec_batch_rows,
		(int64) work_mem * 256 / decoded_row_size(&s->binding)));
	s->budget = (Size) work_mem * 256;
	s->block = AllocSetContextCreate(estate->es_query_cxt, "pair count block", ALLOCSET_DEFAULT_SIZES);
}

static void
decode_key(PairCountState *s, Datum value, void *out)
{
	MemoryContext old;

	if (s->batch_ops && s->batch_ops->decode_inline && s->batch_ops->decode_inline(value, out))
	{
		s->decoded_values++;
		return;
	}
	old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);

	s->decoded->decode(value, out);
	MemoryContextSwitchTo(old);
	ResetExprContext(s->css.ss.ps.ps_ExprContext);
	s->decoded_values++;
}

static bool
recheck_pair(PairCountState *s, Datum probe, Datum build)
{
	LOCAL_FCINFO(call, 2);
	ExprContext *ctx = s->css.ss.ps.ps_ExprContext;
	MemoryContext old = MemoryContextSwitchTo(ctx->ecxt_per_tuple_memory);
	Datum answer;
	bool result;

	InitFunctionCallInfoData(*call, &s->original, 2, InvalidOid, NULL, NULL);
	call->args[s->probe_arg] = (NullableDatum) {probe, false};
	call->args[1 - s->probe_arg] = (NullableDatum) {build, false};
	answer = FunctionCallInvoke(call);
	result = !call->isnull && DatumGetBool(answer);
	MemoryContextSwitchTo(old);
	ResetExprContext(ctx);
	s->rechecks++;
	return result;
}

static void
count_block(PairCountState *s, const void *decoded, const Datum *raw, int n)
{
	void *probe = palloc(s->decoded->value_size);
	void *packed = NULL, *packed_probe = NULL;
	uint64 one = 1;

	if (s->batch_ops)
	{
		uint64 *active = palloc0(sizeof(uint64) * ((n + 63) / 64));

		for (int i = 0; i < n; i++)
			active[i >> 6] |= UINT64CONST(1) << (i & 63);
		packed = palloc0(s->batch_ops->size(n));
		packed_probe = palloc0(s->batch_ops->size(1));
		s->batch_ops->pack(n, decoded, active, packed);
		pfree(active);
	}

	tuplestore_rescan(s->probes);
	while (tuplestore_gettupleslot(s->probes, true, false, s->probe_slot))
	{
		bool isnull;
		Datum value = slot_getattr(s->probe_slot, 1, &isnull);

		CHECK_FOR_INTERRUPTS();
		Assert(!isnull);
		decode_key(s, value, probe);
		if (packed_probe)
			s->batch_ops->pack(1, probe, &one, packed_probe);
		for (int at = 0; at < n; at += 64)
		{
			int len = Min(64, n - at);
			uint64 matches, known;
			uint64 all = len == 64 ? UINT64_MAX : (UINT64CONST(1) << len) - 1;
			uint64 redo;

			if (packed)
			{
				VexecDecodedBatchView args[2];

				args[s->probe_arg] = (VexecDecodedBatchView) {packed_probe, 0, true};
				args[1-s->probe_arg] = (VexecDecodedBatchView) {packed, at, false};
				matches = known = 0;
				s->batch_ops->evaluate_mask(s->binding.decl, len, args, &all, &matches, &known);
			}
			else
				s->pairs(s->binding.decl, probe,
					(const char *) decoded + at * s->decoded->value_size, len,
					s->probe_arg == 1, &matches, &known);
			if (unlikely(s->total > PG_INT64_MAX - pg_popcount64(matches & known & all)))
				ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("bigint out of range")));
			s->total += pg_popcount64(matches & known & all);
			s->pairs_tested += len;
			redo = all & ~known;
			while (redo)
			{
				int i = pg_rightmost_one_pos64(redo);

				if (recheck_pair(s, value, raw[at + i]))
				{
					if (unlikely(s->total == PG_INT64_MAX))
						ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("bigint out of range")));
					s->total++;
				}
				redo &= redo - 1;
			}
		}
		ExecClearTuple(s->probe_slot);
	}
	pfree(probe);
	if (packed)
	{
		pfree(packed);
		pfree(packed_probe);
	}
	s->blocks++;
}

static TupleTableSlot *
pair_count_exec(CustomScanState *css)
{
	PairCountState *s = (PairCountState *) css;
	TupleTableSlot *slot = css->ss.ss_ScanTupleSlot;
	TupleTableSlot *child;

	if (s->done)
		return NULL;
	s->inputs_safe = true;
	s->probes = tuplestore_begin_heap(true, false, Max(1, work_mem / 2));
	for (;;)
	{
		bool isnull;
		Datum value;

		child = ExecProcNode(outerPlanState(css));
		if (TupIsNull(child))
			break;
		value = slot_getattr(child, s->probe_key, &isnull);
		if (!isnull)
		{
			if (s->guarded)
			{
				void *decoded = palloc(s->decoded->value_size);

				decode_key(s, value, decoded);
				s->inputs_safe &= s->binding.pack->pair_safe(s->binding.decl, decoded);
				pfree(decoded);
			}
			tuplestore_putvalues(s->probes, s->probe_slot->tts_tupleDescriptor, &value, &isnull);
		}
	}
	/* Validate before the first pair. Input evaluation is certified safe by
	 * the planner; spools bound memory and retain raw values for native redo.
	 * On a failed guard, visit every pair in the original nested-loop order,
	 * rather than rechecking a reordered series of build blocks. */
	if (s->guarded)
	{
		void *decoded = palloc(s->decoded->value_size);

		s->builds = tuplestore_begin_heap(true, false, Max(1, work_mem / 2));
		for (;;)
		{
			bool isnull;
			Datum value;

			child = ExecProcNode(innerPlanState(css));
			if (TupIsNull(child))
				break;
			value = slot_getattr(child, s->build_key, &isnull);

			if (isnull)
				continue;
			decode_key(s, value, decoded);
			s->inputs_safe &= s->binding.pack->pair_safe(s->binding.decl, decoded);
			tuplestore_putvalues(s->builds, s->build_slot->tts_tupleDescriptor, &value, &isnull);
		}
		pfree(decoded);
		tuplestore_rescan(s->builds);
		if (!s->inputs_safe)
		{
			tuplestore_rescan(s->probes);
			while (tuplestore_gettupleslot(s->probes, true, false, s->probe_slot))
			{
				bool isnull;
				Datum probe = slot_getattr(s->probe_slot, 1, &isnull);

				tuplestore_rescan(s->builds);
				while (tuplestore_gettupleslot(s->builds, true, false, s->build_slot))
				{
					Datum build = slot_getattr(s->build_slot, 1, &isnull);

					CHECK_FOR_INTERRUPTS();
					if (recheck_pair(s, probe, build))
					{
						if (unlikely(s->total == PG_INT64_MAX))
							ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("bigint out of range")));
						s->total++;
					}
					s->pairs_tested++;
				}
			}
			goto finished;
		}
	}
	for (;;)
	{
		MemoryContext old;
		void *decoded;
		Datum *raw;
		Size used = 0;
		int n = 0;

		MemoryContextReset(s->block);
		old = MemoryContextSwitchTo(s->block);
		decoded = palloc(s->capacity * s->decoded->value_size);
		raw = palloc(sizeof(Datum) * s->capacity);
		MemoryContextSwitchTo(old);
		while (n < s->capacity)
		{
			bool isnull;
			Datum value;
			Size size;

			if (s->pending)
				child = s->pending_slot;
			else if (s->builds)
				child = tuplestore_gettupleslot(s->builds, true, false, s->build_slot) ?
					s->build_slot : NULL;
			else
				child = ExecProcNode(innerPlanState(css));
			s->pending = false;
			if (TupIsNull(child))
				break;
			value = slot_getattr(child, s->builds ? 1 : s->build_key, &isnull);
			if (isnull)
				continue;
			size = VARSIZE_ANY(DatumGetPointer(value));
			if (n > 0 && used + size > s->budget)
			{
				s->pending = true;
				s->pending_slot = child;
				break;
			}
			/* Copy the stored representation, including toast pointers; the
			 * decoder retains only fixed-size values, never this Datum.
			 * Execute children outside the resettable block: lazy table-scan
			 * initialization allocates state in CurrentMemoryContext. */
			old = MemoryContextSwitchTo(s->block);
			raw[n] = datumCopy(value, false, -1);
			MemoryContextSwitchTo(old);
			decode_key(s, value, (char *) decoded + n * s->decoded->value_size);
			used += size;
			n++;
		}
		if (n == 0)
			break;
		count_block(s, decoded, raw, n);
	}
finished:
	if (s->builds)
		tuplestore_end(s->builds);
	s->builds = NULL;
	tuplestore_end(s->probes);
	s->probes = NULL;
	MemoryContextReset(s->block);
	ExecClearTuple(slot);
	slot->tts_values[0] = Int64GetDatum(s->total);
	slot->tts_isnull[0] = false;
	ExecStoreVirtualTuple(slot);
	s->done = true;
	css->ss.ps.ps_ExprContext->ecxt_scantuple = slot;
	return css->ss.ps.ps_ProjInfo ? ExecProject(css->ss.ps.ps_ProjInfo) : slot;
}

static void
pair_count_rescan(CustomScanState *css)
{
	PairCountState *s = (PairCountState *) css;

	if (s->probes)
		tuplestore_end(s->probes);
	if (s->builds)
		tuplestore_end(s->builds);
	s->builds = NULL;
	s->probes = NULL;
	ExecClearTuple(s->probe_slot);
	MemoryContextReset(s->block);
	s->done = s->pending = false;
	s->total = 0;
	if (!outerPlanState(css)->chgParam)
		ExecReScan(outerPlanState(css));
	if (!innerPlanState(css)->chgParam)
		ExecReScan(innerPlanState(css));
}

static void
pair_count_end(CustomScanState *css)
{
	PairCountState *s = (PairCountState *) css;

	if (s->probes)
		tuplestore_end(s->probes);
	if (s->builds)
		tuplestore_end(s->builds);
	ExecClearTuple(s->probe_slot);
	MemoryContextDelete(s->block);
	ExecEndNode(outerPlanState(css));
	ExecEndNode(innerPlanState(css));
}

static void
pair_count_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	PairCountState *s = (PairCountState *) css;

	ExplainPropertyText("Predicate", get_func_name(s->original.fn_oid), es);
	ExplainPropertyText("Pair Evaluation", s->batch_ops ? "packed masks" : "decoded pairs", es);
	if (s->guarded)
		ExplainPropertyBool("Guarded Inputs", true, es);
	if (es->analyze)
	{
		ExplainPropertyInteger("Build Blocks", NULL, s->blocks, es);
		ExplainPropertyInteger("Pairs Tested", NULL, s->pairs_tested, es);
		ExplainPropertyInteger("Pairs Rechecked", NULL, s->rechecks, es);
		ExplainPropertyInteger("Values Decoded", NULL, s->decoded_values, es);
	}
}

static void
pair_count_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	const PairCountState *s = (const PairCountState *) ps;

	attrs->add_bool(attrs, "vexec.spatial.pair_count.packed_masks", s->batch_ops != NULL);
	attrs->add_int(attrs, "vexec.spatial.pair_count.build_blocks", s->blocks);
	attrs->add_int(attrs, "vexec.spatial.pair_count.pairs_tested", s->pairs_tested);
	attrs->add_int(attrs, "vexec.spatial.pair_count.pairs_rechecked", s->rechecks);
	attrs->add_int(attrs, "vexec.spatial.pair_count.values_decoded", s->decoded_values);
}

static const CustomExecMethods pair_count_exec_methods = {
	.CustomName = "SpatialPairCount", .BeginCustomScan = pair_count_begin,
	.ExecCustomScan = pair_count_exec, .ReScanCustomScan = pair_count_rescan,
	.EndCustomScan = pair_count_end, .ExplainCustomScan = pair_count_explain
};

void
vexec_pair_count_report_install(void)
{
	pg_otel_probe_register_node_reporter(&pair_count_exec_methods, pair_count_report,
										 PG_OTEL_PROBE_ABORT_SAFE);
}

static Node *
pair_count_create(CustomScan *scan)
{
	PairCountState *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->css.methods = &pair_count_exec_methods;
	return (Node *) s;
}

const CustomScanMethods *
vexec_pair_count_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "SpatialPairCount", .CreateCustomScanState = pair_count_create
	};
	return &methods;
}
