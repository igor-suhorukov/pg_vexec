/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Transfer required integer predicates along an acyclic inner-join graph. */
#include "postgres.h"

#include "access/stratnum.h"
#include "access/htup_details.h"
#include "access/transam.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_opfamily_d.h"
#include "catalog/pg_type_d.h"
#include "catalog/pg_statistic.h"
#include "parser/analyze.h"
#include "parser/parser.h"
#include "utils/fmgroids.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/planmain.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"

#include "miscadmin.h"
#include "gp_core_api.h"
#include "motion/motion.h"
#include "plan/plan.h"

/* Range indexes include the join RTEs. Bound planning time on wide queries. */
#define GRAPH_LIMIT 24
typedef struct JoinGraph
{
	Query *query;
	bool base[GRAPH_LIMIT];
	int degree[GRAPH_LIMIT];
	OpExpr *edge[GRAPH_LIMIT][GRAPH_LIMIT];
	List *filters[GRAPH_LIMIT];
	double rows[GRAPH_LIMIT];
	int nrels;
	int nedges;
} JoinGraph;

static bool
base_var(JoinGraph *g, Node *node)
{
	Var *v;

	if (!IsA(node, Var))
		return false;
	v = (Var *) node;
	return v->varno > 0 && v->varno < GRAPH_LIMIT && g->base[v->varno] &&
		v->varattno > 0 && v->varlevelsup == 0 && !v->varnullingrels &&
		(v->vartype == INT2OID || v->vartype == INT4OID || v->vartype == INT8OID);
}

static bool
collect_qual(JoinGraph *g, Node *node)
{
	OpExpr *op;
	Node *l, *r;
	int strategy;

	if (!node)
		return true;
	if (is_andclause(node))
	{
		ListCell *lc;

		foreach(lc, ((BoolExpr *) node)->args)
			if (!collect_qual(g, lfirst(lc)))
				return false;
		return true;
	}
	if (!IsA(node, OpExpr))
		return false;
	op = (OpExpr *) node;
	if (list_length(op->args) != 2 || op->opresulttype != BOOLOID)
		return false;
	strategy = get_op_opfamily_strategy(op->opno, INTEGER_BTREE_FAM_OID);
	if (!strategy || op->opno >= FirstNormalObjectId)
		return false;
	l = linitial(op->args);
	r = lsecond(op->args);
	if (base_var(g, l) && base_var(g, r))
	{
		int a = ((Var *) l)->varno, b = ((Var *) r)->varno;

		if (strategy != BTEqualStrategyNumber || a == b || g->edge[a][b] ||
			((Var *) l)->vartype != ((Var *) r)->vartype)
			return false;
		g->edge[a][b] = g->edge[b][a] = op;
		g->degree[a]++;
		g->degree[b]++;
		g->nedges++;
		return true;
	}
	if (IsA(l, Const))
	{
		Node *tmp = r;
		r = l;
		l = tmp;
	}
	if (!base_var(g, l) || !IsA(r, Const) || ((Const *) r)->constisnull)
		return false;
	g->filters[((Var *) l)->varno] = lappend(g->filters[((Var *) l)->varno], op);
	return true;
}

static bool
collect_tree(JoinGraph *g, Node *n)
{
	if (IsA(n, RangeTblRef))
		return g->base[((RangeTblRef *) n)->rtindex];
	if (IsA(n, JoinExpr))
	{
		JoinExpr *j = (JoinExpr *) n;

		return j->jointype == JOIN_INNER && collect_tree(g, j->larg) &&
			collect_tree(g, j->rarg) && collect_qual(g, j->quals);
	}
	if (IsA(n, FromExpr))
	{
		FromExpr *f = (FromExpr *) n;
		ListCell *lc;

		foreach(lc, f->fromlist)
			if (!collect_tree(g, lfirst(lc)))
				return false;
		return collect_qual(g, f->quals);
	}
	return false;
}

static bool
join_graph(Query *q, JoinGraph *g)
{
	int i = 0;
	ListCell *lc;

	if (q->commandType != CMD_SELECT || !q->jointree || q->cteList || q->setOperations ||
		q->hasSubLinks || q->hasRowSecurity || q->rowMarks || list_length(q->rtable) >= GRAPH_LIMIT)
		return false;
	g->query = q;
	foreach(lc, q->rtable)
	{
		RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);
		HeapTuple tuple;
		Form_pg_class rel;

		i++;
		if (rte->rtekind == RTE_JOIN)
			continue;
		if (rte->rtekind != RTE_RELATION || rte->relkind != RELKIND_RELATION ||
			rte->tablesample || rte->securityQuals || !rte->perminfoindex ||
			rte->lateral || (rte->inh && has_subclass(rte->relid)))
			return false;
		tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(rte->relid));
		if (!HeapTupleIsValid(tuple))
			return false;
		rel = (Form_pg_class) GETSTRUCT(tuple);
		g->base[i] = rel->relam == HEAP_TABLE_AM_OID && !rel->relrowsecurity;
		g->rows[i] = rel->reltuples;
		ReleaseSysCache(tuple);
		if (!g->base[i])
			return false;
		g->nrels++;
	}
	return g->nrels >= 2 && collect_tree(g, (Node *) q->jointree) && g->nedges == g->nrels-1;
}

/* Copy a base Var into the smaller range table of the semi-join. */
static Node *
map_vars(Node *n, int *map)
{
	if (n && IsA(n, Var))
	{
		Var *v = copyObject((Var *) n);

		v->varno = v->varnosyn = map[v->varno];
		v->varattnosyn = v->varattno;
		return (Node *) v;
	}
	return expression_tree_mutator(n, map_vars, map);
}

static Var *
edge_var(OpExpr *edge, int rel)
{
	Var *v = linitial_node(Var, edge->args);

	return v->varno == rel ? v : lsecond_node(Var, edge->args);
}

/*
 * For a directed tree edge, compute the keys which survive every branch
 * on the far side. Recursion always removes the edge just crossed. Keep
 * only membership, never multiply keys by matches on the other branches.
 * An IS TRUE wrapper keeps the uncorrelated ANY at its source scan even
 * when join_collapse_limit fixes a poor join order. Core can hash the
 * subplan once. Keep the original joins for projection and multiplicity.
 */
static Node *
transfer_branch(JoinGraph *g, int from, int to, int *outer_map)
{
	Query	   *sub = makeNode(Query);
	OpExpr	   *edge = g->edge[from][to];
	Var		   *key = edge_var(edge, from);
	Param	   *param = makeNode(Param);
	SubLink    *link = makeNode(SubLink);
	BooleanTest *test = makeNode(BooleanTest);
	RangeTblEntry *rte = copyObject(rt_fetch(to, g->query->rtable));
	RTEPermissionInfo *perm = getRTEPermissionInfo(g->query->rteperminfos, rte);
	RangeTblRef *ref = makeNode(RangeTblRef);
	int			map[GRAPH_LIMIT] = {0};
	Node	   *quals;

	sub->commandType = CMD_SELECT;
	sub->querySource = QSRC_ORIGINAL;
	sub->canSetTag = true;
	sub->rteperminfos = list_make1(copyObject(perm));
	rte->perminfoindex = 1;
	sub->rtable = list_make1(rte);
	ref->rtindex = map[to] = 1;
	quals = map_vars((Node *) make_ands_explicit(g->filters[to]), map);
	for (int i = 1; i < GRAPH_LIMIT; i++)
	{
		if (i == from || !g->edge[to][i])
			continue;
		quals = make_and_qual(quals, transfer_branch(g, to, i, map));
		sub->hasSubLinks = true;
	}
	sub->jointree = makeFromExpr(list_make1(ref), quals);
	sub->targetList = list_make1(makeTargetEntry(
		(Expr *) map_vars((Node *) edge_var(edge, to), map), 1, pstrdup("surviving_key"), false));
	param->paramkind = PARAM_SUBLINK;
	param->paramid = 1;
	param->paramtype = key->vartype;
	param->paramtypmod = -1;
	param->location = -1;
	link->subLinkType = ANY_SUBLINK;
	link->subselect = (Node *) sub;
	link->location = -1;
	link->testexpr = (Node *) make_opclause(edge->opno, BOOLOID, false,
		outer_map ? (Expr *) map_vars((Node *) key, outer_map) : (Expr *) copyObject(key),
		(Expr *) param, InvalidOid, InvalidOid);
	test->arg = (Expr *) link;
	test->booltesttype = IS_TRUE;
	test->location = -1;
	return (Node *) test;
}

/* With free join order, pushing the two filtered leaves down is normally
 * cheaper. Require a forced, many-to-many pair before copying branches. */
static bool
fixed_pair(JoinGraph *g, Node *node)
{
	JoinExpr   *join;
	int			a;
	int			b;
	OpExpr	   *edge;

	if (!IsA(node, JoinExpr))
		return false;
	join = (JoinExpr *) node;
	if (!IsA(join->larg, RangeTblRef) || !IsA(join->rarg, RangeTblRef))
		return fixed_pair(g, join->larg) || fixed_pair(g, join->rarg);
	a = ((RangeTblRef *) join->larg)->rtindex;
	b = ((RangeTblRef *) join->rarg)->rtindex;
	edge = g->edge[a][b];
	return edge && !g->filters[a] && !g->filters[b] &&
		vexec_repeated_key(g->query, edge_var(edge, a), g->rows[a], 1024) &&
		vexec_repeated_key(g->query, edge_var(edge, b), g->rows[b], 1024);
}

/* Each base relation appears once per other target. Bound the combined
 * estimated key storage as well as the number of copied range entries. */
static bool
transfer_tree(JoinGraph *g)
{
	const GpCoreApi *core = vexec_gp_core();
	double		rows = 0;
	int			restricted = 0;
	Query	   *q = g->query;

	if (join_collapse_limit != 1 || g->nrels > 5 ||
		list_length(q->jointree->fromlist) != 1 ||
		!fixed_pair(g, linitial(q->jointree->fromlist)) || (core && !core->is_single_node()) ||
		contain_volatile_functions((Node *) q))
		return false;
	for (int v = 1; v < GRAPH_LIMIT; v++)
	{
		if (!g->base[v])
			continue;
		if (g->rows[v] <= 0)
			return false;
		rows += g->rows[v];
		if (g->filters[v])
			restricted++;
	}
	if (restricted < 2 || rows * (g->nrels - 1) * 64 > get_hash_memory_limit())
		return false;
	for (int v = 1; v < GRAPH_LIMIT; v++)
		for (int n = 1; n < GRAPH_LIMIT; n++)
			if (g->edge[v][n])
				q->jointree->quals = make_and_qual(q->jointree->quals,
												   transfer_branch(g, v, n, NULL));
	q->hasSubLinks = true;
	return true;
}

/* Project all candidate keys along the path from the leaf to its nearest
 * restriction. ANY retains duplicate semantics of the original joins. */
static void
transfer_to_leaf(JoinGraph *g, int leaf, int anchor, int *parent)
{
	Query *sub = makeNode(Query);
	int map[GRAPH_LIMIT] = {0};
	List *from = NIL, *quals = NIL;
	int first = parent[leaf];
	OpExpr *edge = g->edge[leaf][first];
	Var *key = edge_var(edge, leaf);
	Param *param = makeNode(Param);
	SubLink *link = makeNode(SubLink);

	/* An indexed leaf already has a direct membership probe. Copying the
	 * path to it can introduce a quadratic nested-loop semi join when
	 * the filtered anchor's keys are skewed. Keep FORCE for coverage. */
	if (vexec_mode == VEXEC_MODE_AUTO &&
		vexec_lookup_index(rt_fetch(leaf, g->query->rtable)->relid, key->varattno,
						   edge->opno, InvalidOid, InvalidAttrNumber, InvalidOid))
		return;

	sub->commandType = CMD_SELECT;
	sub->querySource = QSRC_ORIGINAL;
	sub->canSetTag = true;
	for (int v = first;; v = parent[v])
	{
		RangeTblRef *ref = makeNode(RangeTblRef);
		RangeTblEntry *rte = copyObject(rt_fetch(v, g->query->rtable));
		RTEPermissionInfo *perm = getRTEPermissionInfo(g->query->rteperminfos, rte);

		sub->rteperminfos = lappend(sub->rteperminfos, copyObject(perm));
		rte->perminfoindex = list_length(sub->rteperminfos);
		sub->rtable = lappend(sub->rtable, rte);
		ref->rtindex = map[v] = list_length(sub->rtable);
		from = lappend(from, ref);
		quals = list_concat_copy(quals, g->filters[v]);
		if (v == anchor)
			break;
		quals = lappend(quals, g->edge[v][parent[v]]);
	}
	sub->targetList = list_make1(makeTargetEntry((Expr *) map_vars((Node *) edge_var(edge, first), map),
												1, pstrdup("transfer_key"), false));
	sub->jointree = makeFromExpr(from, map_vars((Node *) make_ands_explicit(quals), map));
	param->paramkind = PARAM_SUBLINK;
	param->paramid = 1;
	param->paramtype = key->vartype;
	param->paramtypmod = -1;
	param->location = -1;
	link->subLinkType = ANY_SUBLINK;
	link->testexpr = (Node *) make_opclause(edge->opno, BOOLOID, false, (Expr *) copyObject(key),
											(Expr *) param, InvalidOid, InvalidOid);
	link->subselect = (Node *) sub;
	link->location = -1;
	g->query->jointree->quals = make_and_qual(g->query->jointree->quals, (Node *) link);
	g->query->hasSubLinks = true;
}

bool
vexec_repeated_key(Query *q, Var *key, double rows, int repeats)
{
	RangeTblEntry *rte = rt_fetch(key->varno, q->rtable);
	HeapTuple tuple = SearchSysCache3(STATRELATTINH, ObjectIdGetDatum(rte->relid),
									 Int16GetDatum(key->varattno), BoolGetDatum(false));
	double distinct;
	double nonnull;

	if (!HeapTupleIsValid(tuple))
		return false;
	distinct = ((Form_pg_statistic) GETSTRUCT(tuple))->stadistinct;
	nonnull = rows * (1.0 - ((Form_pg_statistic) GETSTRUCT(tuple))->stanullfrac);
	ReleaseSysCache(tuple);
	if (distinct < 0)
		distinct *= -rows;
	return rows >= 256 && distinct > 0 && nonnull >= repeats * distinct;
}

/* The parser supplies the server version's grouping Vars, coercions and
 * aggregate metadata. Both placeholder inputs are replaced by copies of the
 * original range entries, including their permission checks and filters.
 * The template contains only built-in types, operators and aggregates. */
static Query *
frequency_input(JoinGraph *g, Var *key)
{
	Query *input = makeNode(Query);
	RangeTblRef *ref = makeNode(RangeTblRef);
	RangeTblEntry *rte = copyObject(rt_fetch(key->varno, g->query->rtable));
	RTEPermissionInfo *perm = getRTEPermissionInfo(g->query->rteperminfos, rte);
	int map[GRAPH_LIMIT] = {0};

	map[key->varno] = ref->rtindex = rte->perminfoindex = 1;
	input->commandType = CMD_SELECT;
	input->querySource = QSRC_ORIGINAL;
	input->canSetTag = true;
	input->rtable = list_make1(rte);
	input->rteperminfos = list_make1(copyObject(perm));
	input->jointree = makeFromExpr(list_make1(ref),
		map_vars((Node *) make_ands_explicit(g->filters[key->varno]), map));
	input->targetList = list_make1(makeTargetEntry((Expr *) map_vars((Node *) key, map), 1, pstrdup("k"), false));
	return input;
}

static void
frequency_count(Query *q, JoinGraph *g)
{
	TargetEntry *target;
	Aggref *count;
	OpExpr *edge = NULL;
	Var *keys[2];
	const char *type;
	char *sql;
	RawStmt *raw;
	ParseState *state;
	Query *replacement;

	if (!q->hasAggs || list_length(q->targetList) != 1 || q->groupClause || q->groupingSets ||
		q->havingQual || q->windowClause || q->distinctClause || q->sortClause || q->limitCount ||
		q->limitOffset || q->hasTargetSRFs || q->hasGroupRTE || q->constraintDeps)
		return;
	target = linitial_node(TargetEntry, q->targetList);
	if (target->resjunk || !IsA(target->expr, Aggref))
		return;
	count = (Aggref *) target->expr;
	if (count->aggfnoid != F_COUNT_ || !count->aggstar || count->aggfilter ||
		count->aggdistinct || count->aggorder || count->aggargtypes)
		return;
	for (int a = 1; !edge && a < GRAPH_LIMIT; a++)
		for (int b = a+1; !edge && b < GRAPH_LIMIT; b++)
			edge = g->edge[a][b];
	if (!edge)
		return;
	keys[0] = linitial_node(Var, edge->args);
	keys[1] = lsecond_node(Var, edge->args);
	if (!vexec_repeated_key(q, keys[0], g->rows[keys[0]->varno], 4) ||
		!vexec_repeated_key(q, keys[1], g->rows[keys[1]->varno], 4))
		return;
	type = keys[0]->vartype == INT2OID ? "int2" : keys[0]->vartype == INT4OID ? "int4" : "int8";
	sql = psprintf("SELECT COALESCE(pg_catalog.sum(l.n::pg_catalog.numeric OPERATOR(pg_catalog.*) "
				   "r.n::pg_catalog.numeric),0)::pg_catalog.int8 "
				   "FROM (SELECT k,pg_catalog.count(*) AS n FROM (SELECT 0::pg_catalog.%s AS k) inp GROUP BY k) l "
				   "JOIN (SELECT k,pg_catalog.count(*) AS n FROM (SELECT 0::pg_catalog.%s AS k) inp GROUP BY k) r "
				   "ON l.k OPERATOR(pg_catalog.=) r.k", type, type);
	raw = linitial_node(RawStmt, raw_parser(sql, RAW_PARSE_DEFAULT));
	state = make_parsestate(NULL);
	state->p_sourcetext = sql;
	replacement = transformStmt(state, raw->stmt);
	free_parsestate(state);
	for (int i = 0; i < 2; i++)
	{
		Query *grouped = rt_fetch(i+1, replacement->rtable)->subquery;

		rt_fetch(1, grouped->rtable)->subquery = frequency_input(g, keys[i]);
	}
	target->expr = linitial_node(TargetEntry, replacement->targetList)->expr;
	q->rtable = replacement->rtable;
	q->rteperminfos = replacement->rteperminfos;
	q->jointree = replacement->jointree;
}

void
vexec_transfer_predicates(Query *q)
{
	JoinGraph g = {0};
	int queue[GRAPH_LIMIT], parent[GRAPH_LIMIT] = {0}, depth[GRAPH_LIMIT] = {0};
	int tail = 0;
	int anchor = 0;

	if (list_length(q->rtable) < 2 || !join_graph(q, &g))
		return;
	if (g.nrels == 2)
	{
		frequency_count(q, &g);
		return;
	}
	for (int i = 1; i < GRAPH_LIMIT; i++)
		if (g.filters[i] && (!anchor || g.rows[i] < g.rows[anchor]))
			anchor = i;
	if (!anchor)
		return;
	queue[tail++] = anchor;
	parent[anchor] = anchor;
	for (int head = 0; head < tail; head++)
	{
		int v = queue[head];

		for (int n = 1; n < GRAPH_LIMIT; n++)
			if (g.edge[v][n] && !parent[n])
			{
				parent[n] = v;
				depth[n] = depth[v]+1;
				queue[tail++] = n;
			}
	}
	/* A cycle and a disconnected component can also have n-1 edges. */
	if (tail != g.nrels)
		return;
	if (vexec_enable_robust_transfer && vexec_mode == VEXEC_MODE_AUTO && transfer_tree(&g))
		return;
	for (int i = 0; i < tail; i++)
	{
		int v = queue[i];

		if (depth[v] >= 2 && g.degree[v] == 1 &&
			(vexec_mode == VEXEC_MODE_FORCE || (g.rows[anchor] > 0 && g.rows[v] >= 4*g.rows[anchor])))
			transfer_to_leaf(&g, v, anchor, parent);
	}
}
