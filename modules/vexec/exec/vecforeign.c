/* SPDX-License-Identifier: Apache-2.0 */
/* The FDW owns the remote cursor for both the column and slot interfaces. */
#include "postgres.h"

#include "commands/explain_format.h"
#include "executor/executor.h"
#include "executor/instrument.h"
#include "miscadmin.h"

#include "vexec.h"
#include "vexec_fdw.h"
#include "batch/batch.h"
#include "exec/exec.h"

typedef struct ForeignBatchState
{
	VexecNode	node;
	PlanState  *child;
	const VexecFdwRoutine *reader;
	bool		started;
	bool		done;
} ForeignBatchState;

static bool
read_columns(ForeignBatchState *s, VexecBatch *in)
{
	PlanState  *child = s->child;
	VexecFdwColumn *cols;
	MemoryContext old;
	int			count;
	int			index = 0;

	if (child->chgParam)
		ExecReScan(child);
	CHECK_FOR_INTERRUPTS();
	if (child->instrument)
		InstrStartNode(child->instrument);
	old = MemoryContextSwitchTo(in->mcxt);
	cols = palloc0_array(VexecFdwColumn, Max(1, in->ncols));
	foreach_ptr(TargetEntry, tle, child->plan->targetlist)
	{
		VexecFdwColumn *col = &cols[index++];

		col->attnum = castNode(Var, tle->expr)->varattno;
		col->values = palloc_array(Datum, in->room);
		col->nulls = palloc0_array(bool, in->room);
	}
	count = s->reader->next((ForeignScanState *) child, in->room, in->ncols, cols);
	MemoryContextSwitchTo(old);
	if (child->instrument)
		InstrStopNode(child->instrument, Max(count, 0));
	if (count == -1 && !s->started)
	{
		s->reader = NULL;
		return false;
	}
	if (count < 0 || count > in->room)
		elog(ERROR, "invalid foreign batch size %d", count);
	for (int j = 0; j < in->ncols; ++j)
	{
		VexecVec   *v = &in->cols[j];

		for (int i = 0; i < count; ++i)
			vexec_vec_write_build(in, v, i, &cols[j].values[i], cols[j].nulls[i]);
		v->nvalues = count;
	}
	in->nrows = count;
	return true;
}

static bool
foreign_fetch(VexecNode *node)
{
	ForeignBatchState *s = (ForeignBatchState *) node;
	VexecBatch *in = node->in;

	if (s->done)
		return false;
	vexec_batch_reset(in);
	vexec_batch_begin_rows(in);
	if (!s->reader || !read_columns(s, in))
	{
		while (in->nrows < in->room)
		{
			TupleTableSlot *slot = ExecProcNode(s->child);

			if (TupIsNull(slot))
			{
				s->done = true;
				break;
			}
			slot_getallattrs(slot);
			vexec_batch_add_values(in, slot->tts_values, slot->tts_isnull);
		}
	}
	s->started = true;
	if (!in->nrows)
	{
		s->done = true;
		return false;
	}
	vexec_batch_apply_config(in, &node->layout);
	return true;
}

static void
foreign_begin(CustomScanState *css, EState *estate, int eflags)
{
	ForeignBatchState *s = (ForeignBatchState *) css;
	VexecNode  *node = &s->node;
	Plan	   *plan = css->ss.ps.plan;
	TupleDesc	desc = css->ss.ss_ScanTupleSlot->tts_tupleDescriptor;
	VexecType **types = palloc_array(VexecType *, Max(1, desc->natts));

	vexec_node_begin(node, estate);
	s->child = ExecInitNode(outerPlan(plan), estate, eflags);
	outerPlanState(css) = s->child;
	if (!s->child->plan->qual)
		s->reader = vexec_fdw_lookup(castNode(ForeignScanState, s->child)->fdwroutine);
	node->label = "Vec Foreign Scan";
	node->fetch = foreign_fetch;
	node->input_varno = INDEX_VAR;
	node->ninput = desc->natts;
	node->input_attnos = palloc_array(AttrNumber, Max(1, desc->natts));
	for (int i = 0; i < desc->natts; ++i)
	{
		Form_pg_attribute att = TupleDescAttr(desc, i);

		types[i] = vexec_type_make(att->atttypid, att->atttypmod, att->attcollation);
		node->input_attnos[i] = i + 1;
	}
	node->input_slot = css->ss.ss_ScanTupleSlot;
	node->in = vexec_batch_create(node->mcxt, desc->natts, types);
	vexec_node_compile(node, plan->qual, plan->targetlist);
}

static TupleTableSlot *
foreign_exec(CustomScanState *css)
{
	return vexec_node_exec(&((ForeignBatchState *) css)->node);
}

static void
foreign_rescan(CustomScanState *css)
{
	ForeignBatchState *s = (ForeignBatchState *) css;

	if (!s->child->chgParam)
		ExecReScan(s->child);
	s->done = s->started = false;
	vexec_node_rescan(&s->node);
}

static void
foreign_end(CustomScanState *css)
{
	ForeignBatchState *s = (ForeignBatchState *) css;

	ExecEndNode(s->child);
	vexec_node_end(&s->node);
}

static void
foreign_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	ForeignBatchState *s = (ForeignBatchState *) css;

	vexec_node_explain(&s->node, ancestors, es);
	ExplainPropertyText("Foreign Input", s->reader ? "FDW columns" : "FDW slots", es);
}

const CustomExecMethods *
vexec_foreign_exec_methods(void)
{
	static const CustomExecMethods methods = {
		.CustomName = VEXEC_FOREIGN_NAME,
		.BeginCustomScan = foreign_begin,
		.ExecCustomScan = foreign_exec,
		.ReScanCustomScan = foreign_rescan,
		.EndCustomScan = foreign_end,
		.ExplainCustomScan = foreign_explain,
	};

	return &methods;
}

static Node *
create_foreign_state(CustomScan *scan)
{
	ForeignBatchState *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->node.kind = VEXEC_NODE_INGEST;
	s->node.css.methods = vexec_foreign_exec_methods();
	return (Node *) s;
}

const CustomScanMethods *
vexec_foreign_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = VEXEC_FOREIGN_NAME,
		.CreateCustomScanState = create_foreign_state,
	};

	return &methods;
}
