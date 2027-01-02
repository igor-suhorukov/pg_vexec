/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Per-backend feedback for severely underestimated, repeated index probes.
 * Only influence the next fresh plan. No executor restart, query replay or
 * plan-cache invalidation. A cold sample expires after eight uses. */
#include "postgres.h"

#include "access/table.h"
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
#include "utils/inval.h"
#include "utils/rel.h"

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

/*
 * Bridge feedback is independent of the optional join-order feedback above.
 * Only sample the leaf of an already proven duplicate-insensitive join.
 * An index on another input, even one doing millions of lookups, says
 * nothing about the cost of reaching this leaf.
 */
#define BRIDGE_MIN_SEARCHES 65536

typedef struct BridgeHistory
{
	uint64		key;
	uint64		searches;
	uint64		reduced_searches;
	bool		checked;
	int			remaining;
} BridgeHistory;

struct VexecBridgeSample
{
	uint64		key;
	Index		leaf;
	bool		trial;
	IndexScanInstrumentation *instrument;
};

static BridgeHistory bridges[32];

/* ANALYZE on another table (including autovacuum) must not erase a
 * measurement. Give each tracked heap and index its own generation.
 * Reusing a slot also gives it a fresh generation, so an old plan
 * finishing after invalidation cannot revive an obsolete decision. */
typedef struct BridgeInput
{
	Oid			relid;
	uint64		generation;
} BridgeInput;

static BridgeInput bridge_inputs[256];
static int	bridge_count;
static uint64 bridge_generation;

static void
bridge_invalidate(Datum arg, Oid relid)
{
	if (!OidIsValid(relid))
	{
		bridge_count = 0;
		return;
	}
	for (int i = 0; i < bridge_count; i++)
		if (bridge_inputs[i].relid == relid)
		{
			bridge_inputs[i] = bridge_inputs[--bridge_count];
			return;
		}
}

static uint64
bridge_version(Oid relid)
{
	static int	next;
	int			slot;

	for (int i = 0; i < bridge_count; i++)
		if (bridge_inputs[i].relid == relid)
			return bridge_inputs[i].generation;
	if (bridge_count < lengthof(bridge_inputs))
		slot = bridge_count++;
	else
	{
		slot = next;
		next = (next + 1) % lengthof(bridge_inputs);
	}
	bridge_inputs[slot] = (BridgeInput) {relid, ++bridge_generation};
	return bridge_generation;
}

bool
vexec_bridge_plan(Query *q, List *bindings, VexecPlanState *ps, Index leaf)
{
	static bool registered;
	BridgeHistory *h;
	char	   *text;
	uint64		key;

	if (!registered)
	{
		CacheRegisterRelcacheCallback(bridge_invalidate, (Datum) 0);
		registered = true;
	}
	/* Include constant bindings from custom plans. The shape checks
	 * reject any parameter that could not be folded to a constant. */
	text = nodeToString(list_make2(q, bindings));
	key = hash_bytes_extended((unsigned char *) text, strlen(text), GetUserId());
	pfree(text);
	foreach_ptr(RangeTblEntry, rte, q->rtable)
	{
		Relation	rel;
		List	   *indexes;

		if (rte->rtekind != RTE_RELATION)
			continue;
		rel = table_open(rte->relid, NoLock);
		indexes = RelationGetIndexList(rel);
		key = hash_combine64(key, bridge_version(rte->relid));
		foreach_oid(index, indexes)
			key = hash_combine64(key, bridge_version(index));
		list_free(indexes);
		table_close(rel, NoLock);
	}
	key = hash_combine64(key, work_mem);
	key = hash_combine64(key, get_hash_memory_limit());

	h = &bridges[key % lengthof(bridges)];
	if (key && key == h->key && h->remaining > 0)
	{
		h->remaining--;
		/* Two DISTINCTs cost more than a small reduction in lookups.
		 * The 80k-probe slice tests broke even around 20% savings. */
		if (h->checked && h->reduced_searches > h->searches - h->searches / 5)
		{
			ps->bridge_reason = "keep original join because reduction saved too few leaf searches";
			return false;
		}
		if (!h->checked)
		{
			ps->bridge_key = key;
			ps->bridge_leaf = leaf;
			ps->bridge_trial = true;
		}
		if (ps->record)
		{
			if (h->checked)
				ps->bridge_reason = psprintf("reduce keys after " UINT64_FORMAT
											 " leaf index searches fell to " UINT64_FORMAT,
											 h->searches, h->reduced_searches);
			else
				ps->bridge_reason = psprintf("reduce keys after " UINT64_FORMAT " leaf index searches",
											 h->searches);
		}
		return true;
	}
	ps->bridge_key = key;
	ps->bridge_leaf = leaf;
	ps->bridge_reason = "keep original join and observe leaf index searches";
	return false;
}

void
vexec_bridge_finish_plan(PlannedStmt *stmt, VexecPlanState *ps)
{
	List	   *info;

	if (stmt->parallelModeNeeded)
		return;
	info = list_make3(makeString(psprintf(UINT64_FORMAT, ps->bridge_key)),
					  makeInteger(ps->bridge_leaf), makeBoolean(ps->bridge_trial));
	stmt->extension_state = lappend(stmt->extension_state,
								   makeDefElem("vexec_bridge", (Node *) info, -1));
}

static bool
find_leaf_index(PlanState *node, VexecBridgeSample *sample)
{
	if (IsA(node, NestLoopState) && ((NestLoop *) node->plan)->join.jointype == JOIN_INNER)
	{
		PlanState  *inner = innerPlanState(node);
		IndexScanInstrumentation **counter = NULL;

		if (IsA(inner, IndexScanState))
			counter = &((IndexScanState *) inner)->iss_Instrument;
		else if (IsA(inner, IndexOnlyScanState))
			counter = &((IndexOnlyScanState *) inner)->ioss_Instrument;
		if (counter && ((Scan *) inner->plan)->scanrelid == sample->leaf)
		{
			/* The serial scan takes this pointer on first access. Use
			 * PostgreSQL's existing counter under EXPLAIN ANALYZE. */
			if (!*counter)
				*counter = palloc0_object(IndexScanInstrumentation);
			sample->instrument = *counter;
			return true;
		}
	}
	return planstate_tree_walker(node, find_leaf_index, sample);
}

VexecBridgeSample *
vexec_bridge_begin(QueryDesc *query)
{
	PlannedStmt *stmt = query->plannedstmt;

	if (stmt->parallelModeNeeded)
		return NULL;
	foreach_ptr(DefElem, d, stmt->extension_state)
	{
		VexecBridgeSample *sample;
		MemoryContext old;
		List	   *info;

		if (!IsA(d, DefElem) || strcmp(d->defname, "vexec_bridge") != 0)
			continue;
		info = castNode(List, d->arg);
		old = MemoryContextSwitchTo(query->estate->es_query_cxt);
		sample = palloc0_object(VexecBridgeSample);
		sample->key = strtoull(strVal(linitial(info)), NULL, 10);
		sample->leaf = intVal(lsecond(info));
		sample->trial = boolVal(lthird(info));
		find_leaf_index(query->planstate, sample);
		MemoryContextSwitchTo(old);
		return sample->instrument ? sample : NULL;
	}
	return NULL;
}

void
vexec_bridge_end(VexecBridgeSample *sample)
{
	uint64		n = sample->instrument->nsearches;
	BridgeHistory *h = &bridges[sample->key % lengthof(bridges)];

	/* Global ndistinct can hide a locally unique slice. Compare the first
	 * reduced execution with the original lookup count. A negative decision
	 * has the same finite lifetime as a positive one. */
	if (sample->trial)
	{
		if (h->key == sample->key && !h->checked)
		{
			h->reduced_searches = n;
			h->checked = true;
		}
	}
	else if (n >= BRIDGE_MIN_SEARCHES)
		*h = (BridgeHistory) {.key = sample->key, .searches = n, .remaining = 8};
}
