/* SPDX-License-Identifier: Apache-2.0 */
/* Per-backend feedback for severely underestimated, repeated index probes.
 * Only influence the next fresh plan. No executor restart, query replay or
 * plan-cache invalidation. A cold sample expires after eight uses. */
#include "postgres.h"

#include "catalog/pg_inherits.h"
#include "common/hashfn.h"
#include "executor/executor.h"
#include "executor/instrument.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "utils/memutils.h"

#include "gp_core_api.h"
#include "motion/motion.h"
#include "plan/plan.h"
#include "plan/shape.h"
#include "plan/feedback.h"

typedef struct ProbeHistory
{
	uint64 key;
	uint32 probes;
	int remaining;
} ProbeHistory;

static ProbeHistory history[32];

static bool
has_parameter(Node *n, void *context)
{
	if (!n)
		return false;
	return IsA(n, Param) || expression_tree_walker(n, has_parameter, context);
}

void
vexec_feedback_plan(Query *q, VexecPlanState *ps)
{
	const GpCoreApi *core;
	char *text;
	ProbeHistory *h;

	/* The plan's scanrelids must be the original query's. Include actual
	 * constants, aliases and relation OIDs, unlike a normalized query ID. */
	if (!q->hasAggs || list_length(q->rtable) < 3 || list_length(q->rtable) > 31 ||
		!shape_plain(q) || q->hasSubLinks || q->cteList || q->setOperations ||
		q->limitCount || q->limitOffset || q->windowClause || q->hasGroupRTE)
		return;
	foreach_ptr(RangeTblEntry, r, q->rtable)
		if (r->rtekind != RTE_JOIN &&
			(r->rtekind != RTE_RELATION || r->relkind != RELKIND_RELATION ||
			 r->securityQuals || r->tablesample || r->lateral || (r->inh && has_subclass(r->relid))))
			return;
	if (contain_volatile_functions((Node *) q) || query_tree_walker(q, has_parameter, NULL, 0))
		return;
	core = vexec_gp_core();
	if (core && !core->is_single_node())
		return;
	text = nodeToString(q);
	ps->feedback_key = hash_bytes_extended((unsigned char *) text, strlen(text), GetUserId());
	pfree(text);
	h = &history[ps->feedback_key % lengthof(history)];
	if (ps->feedback_key && h->key == ps->feedback_key && h->remaining > 0)
	{
		ps->avoid_probes = h->probes;
		h->remaining--;
	}
}

typedef struct Sample
{
	bool start;
	uint32 probes;
} Sample;

static bool
sample_probes(PlanState *node, Sample *sample)
{
	if (IsA(node, NestLoopState) && ((NestLoop *) node->plan)->join.jointype == JOIN_INNER &&
		(IsA(innerPlanState(node), IndexScanState) || IsA(innerPlanState(node), IndexOnlyScanState)))
	{
		PlanState *driver = outerPlanState(node);
		NodeInstrumentation *i = driver->instrument;
		Index id = ((Scan *) innerPlanState(node)->plan)->scanrelid;

		if (sample->start && !i)
			driver->instrument = InstrAllocNode(INSTRUMENT_ROWS, false);
		if (!sample->start && i && id < 32 && i->nloops == 0 &&
			i->tuplecount >= 65536 && i->tuplecount >= 32 * driver->plan->plan_rows)
			sample->probes |= 1U << id;
	}
	return planstate_tree_walker(node, sample_probes, sample);
}

void
vexec_feedback_sample(QueryDesc *query, bool start)
{
	PlannedStmt *stmt = query->plannedstmt;

	if (stmt->parallelModeNeeded || query->params || query->operation != CMD_SELECT)
		return;
	foreach_ptr(DefElem, d, stmt->extension_state)
	{
		Sample sample = {.start = start};
		MemoryContext old;

		if (!IsA(d, DefElem) || strcmp(d->defname, "vexec_feedback") != 0)
			continue;
		old = MemoryContextSwitchTo(query->estate->es_query_cxt);
		sample_probes(query->planstate, &sample);
		MemoryContextSwitchTo(old);
		if (sample.probes)
		{
			uint64 key = strtoull(strVal(d->arg), NULL, 10);
			ProbeHistory *h = &history[key % lengthof(history)];

			if (h->key == key && h->remaining > 0)
				h->probes |= sample.probes;
			else
				*h = (ProbeHistory) {key, sample.probes, 8};
		}
		return;
	}
}
