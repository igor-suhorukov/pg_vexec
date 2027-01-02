/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Keep PostgreSQL's WindowAgg and route opted-in aggregate transitions
 * through the batch frame reducer. Preserve the aggregate plan dependency. */
#include "postgres.h"
#include "access/transam.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_proc.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/clauses.h"
#include "optimizer/optimizer.h"
#include "optimizer/planmain.h"
#include "parser/parse_func.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/syscache.h"

#include "exec/aggtrans.h"
#include "plan/plan.h"

extern Datum vexec_window_aggregate(PG_FUNCTION_ARGS);

static void
route_window(WindowFunc *fn, PlannerInfo *root)
{
	HeapTuple at, proc;
	Form_pg_aggregate form;
	bool eligible, moving;
	int frame = FRAMEOPTION_DEFAULTS;
	Oid forward, inverse, state;
	Aggref *agg;
	ListCell *lc;
	List *prefix;
	Oid helper;
	FmgrInfo info;
	Oid signature[] = {ANYELEMENTOID, REGPROCEDUREOID, BOOLOID, INT4ARRAYOID, BOOLOID, ANYOID};

	if (!fn->winagg || fn->winfnoid < FirstNormalObjectId || fn->winstar ||
		!fn->args || list_length(fn->args) > FUNC_MAX_ARGS - 5 ||
		contain_volatile_functions((Node *) fn->args) || contain_volatile_functions((Node *) fn->aggfilter) ||
		contain_subplans((Node *) fn->args) || contain_subplans((Node *) fn->aggfilter))
		return;
	foreach(lc, root->parse->windowClause)
	{
		WindowClause *w = lfirst_node(WindowClause, lc);
		if (w->winref == fn->winref)
		{
			frame = w->frameOptions;
			break;
		}
	}
	proc = SearchSysCache1(PROCOID, ObjectIdGetDatum(fn->winfnoid));
	at = SearchSysCache1(AGGFNOID, ObjectIdGetDatum(fn->winfnoid));
	if (!HeapTupleIsValid(at) || !HeapTupleIsValid(proc))
		elog(ERROR, "cache lookup failed for aggregate %u", fn->winfnoid);
	form = (Form_pg_aggregate) GETSTRUCT(at);
	moving = !(frame & FRAMEOPTION_EXCLUSION) && OidIsValid(form->aggminvtransfn) &&
		form->aggmfinalmodify == AGGMODIFY_READ_ONLY &&
		(!(frame & FRAMEOPTION_START_UNBOUNDED_PRECEDING) || form->aggfinalmodify != AGGMODIFY_READ_ONLY);
	eligible = form->aggkind == AGGKIND_NORMAL && (moving || form->aggfinalmodify == AGGMODIFY_READ_ONLY) &&
		!((Form_pg_proc) GETSTRUCT(proc))->provariadic;
	forward = moving ? form->aggmtransfn : form->aggtransfn;
	inverse = moving ? form->aggminvtransfn : InvalidOid;
	state = moving ? form->aggmtranstype : form->aggtranstype;
	ReleaseSysCache(at);
	ReleaseSysCache(proc);
	if (!eligible)
		return;
	agg = makeNode(Aggref);
	agg->aggfnoid = fn->winfnoid;
	agg->aggtype = fn->wintype;
	agg->aggkind = AGGKIND_NORMAL;
	agg->inputcollid = fn->inputcollid;
	foreach(lc, fn->args)
	{
		Expr *arg = lfirst(lc);
		agg->args = lappend(agg->args, makeTargetEntry(arg, list_length(agg->args)+1, NULL, false));
		agg->aggargtypes = lappend_oid(agg->aggargtypes, exprType((Node *) arg));
	}
	if (!vexec_window_batch_possible(agg, forward, state) &&
		!(OidIsValid(inverse) && vexec_window_batch_possible(agg, inverse, state)))
		return;
	helper = LookupFuncName(list_make2(makeString("vexec"), makeString("window_aggregate")),
							lengthof(signature), signature, true);
	if (!OidIsValid(helper) || object_aclcheck(ProcedureRelationId, helper, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
		return;
	fmgr_info(helper, &info);
	if (info.fn_addr != vexec_window_aggregate)
		return;
	record_plan_function_dependency(root, fn->winfnoid);
	prefix = list_make5(makeNullConst(fn->wintype, -1, fn->wincollid),
						makeConst(REGPROCEDUREOID, -1, InvalidOid, sizeof(Oid),
								  ObjectIdGetDatum(fn->winfnoid), false, true),
						makeBoolConst(false, false),
						makeConst(INT4ARRAYOID, -1, InvalidOid, -1,
								  PointerGetDatum(construct_empty_array(INT4OID)), false, false),
						fn->aggfilter ? (Node *) fn->aggfilter : makeBoolConst(true, false));
	fn->args = list_concat(prefix, fn->args);
	fn->aggfilter = NULL;
	fn->winfnoid = helper;
	fn->winagg = false;
}

static bool
route_windows(Node *node, PlannerInfo *root)
{
	if (!node)
		return false;
	if (IsA(node, Query))
		{
		Query *saved = root->parse;
		bool done;

		root->parse = (Query *) node;
		done = query_tree_walker(root->parse, route_windows, root, 0);
		root->parse = saved;
		return done;
	}
	if (IsA(node, WindowFunc))
		route_window((WindowFunc *) node, root);
	return expression_tree_walker(node, route_windows, root);
}

void
vexec_route_window_udfs(Query *query, PlannerGlobal *glob)
{
	PlannerInfo root = {.type = T_PlannerInfo, .glob = glob};

	route_windows((Node *) query, &root);
}
