/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * filter.c
 *	  Pruning: whether a unit -- a row group -- may hold a row a scan's
 *	  quals and keys keep, by its statistics.  A unit no row of which can
 *	  meet them is passed over unread; every row of a unit read is still
 *	  judged by the scan's own quals, so pruning only saves reading.
 *
 * What prunes: a column against a constant by an operator of its type's
 * default btree family (<, <=, =, >=, >, cross-type ones of the family
 * among them), = ANY of an array constant, IS NULL, IS NOT NULL, a boolean
 * column itself, and selected constant PostGIS predicates (PQ18, by a
 * unit's bounds, geo.c). Direct distance and intersection predicates
 * require validated geometry groups. AND and OR combine these tests.
 * Vexec's keys (the spec's, set_keys()'s, set_join_keys()'s) are btree scan
 * keys. Anything else prunes nothing.
 *
 * Kept least and greatest values are compared by the btree family's own
 * comparison, under the operator's collation; a string's and a binary's
 * are kept bytewise, and so prune a text column's equality under any
 * deterministic collation, its ranges under "C" alone, and a bytea's and a
 * uuid's always (both compare bytewise).  A float's statistics leave its
 * NaNs out, which PostgreSQL orders above every number: where a unit may
 * hold one, > and >= prune nothing, nor a NaN constant.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "access/nbtree.h"
#include "access/stratnum.h"
#include "catalog/pg_am.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "nodes/nodeFuncs.h"
#include "nodes/primnodes.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/memutils.h"
#include "utils/lsyscache.h"
#include "utils/pg_locale.h"
#include "utils/rls.h"
#include "utils/syscache.h"
#include "varatt.h"

#include "vexec_parquet.h"

#define ATOM_ISNULL		100
#define ATOM_NOTNULL	101
#define ATOM_GEO_OVERLAPS	102	/* PQ18: a geometry column && a constant: box its bounds */
#define ATOM_GEO_CHECKED	103	/* Only on a fully validated geometry group */

typedef struct Atom
{
	AttrNumber	attnum;
	int			strategy;		/* BT*StrategyNumber or ATOM_* */
	int			nvalues;
	Datum	   *values;
	bool		isnull;			/* a NULL constant: no row meets it */
	FmgrInfo	cmp;			/* the family's comparison of (column, constant) */
	Oid			collation;
	bool		bytes_range;	/* bytewise statistics answer its ranges */
	bool		bytes_equal;	/* and its equality */
	bool		is_float;
	bool		uuid;			/* a uuid's constant: its 16 bytes, no header */
	Oid			right_type;		/* the constant's type */
	double		box[4];			/* ATOM_GEO_OVERLAPS: xmin, xmax, ymin, ymax */
} Atom;

typedef enum NodeKind
{
	NODE_ATOM,
	NODE_AND,
	NODE_OR
} NodeKind;

typedef struct PNode
{
	NodeKind	kind;
	List	   *args;			/* PNode * */
	Atom	   *atom;
} PNode;

#define NKEYSETS 3

struct VpqPruner
{
	VpqTable   *t;
	MemoryContext cxt;
	PNode	   *quals;			/* AND of the quals' prunable parts, or NULL */
	bool		count_quals;	/* every original qual is a supported comparison */
	unsigned	keysets_present;	/* includes keys the pruner cannot compile */
	List	   *keysets[NKEYSETS];	/* Atom *: the spec's keys, set_keys()'s, set_join_keys()'s */
};

static Oid
column_family(VpqColumn *col)
{
	Oid			opclass = GetDefaultOpClass(col->basetype, BTREE_AM_OID);

	return OidIsValid(opclass) ? get_opclass_family(opclass) : InvalidOid;
}

static bool
collation_is_c(Oid collation)
{
	if (!OidIsValid(collation))
		return true;
	if (collation == C_COLLATION_OID)
		return true;
	return pg_newlocale_from_collation(collation)->collate_is_c;
}

static bool
collation_deterministic(Oid collation)
{
	if (!OidIsValid(collation))
		return true;
	return pg_newlocale_from_collation(collation)->deterministic;
}

/* An atom of a column against values of right_type by a strategy, or NULL where none prunes */
static Atom *
make_atom(VpqPruner *p, AttrNumber attnum, int strategy, Oid right_type, Oid collation)
{
	VpqTable   *t = p->t;
	VpqColumn  *col;
	Oid			family;
	Oid			proc;
	Atom	   *a;

	if (attnum < 1 || attnum > t->natts)
		return NULL;
	col = &t->cols[attnum - 1];
	if ((col->kind == VPQ_K_DROPPED || col->kind == VPQ_K_BPCHAR || col->kind == VPQ_K_JSON ||
		 col->kind == VPQ_K_FIXED || col->kind == VPQ_K_VARLENA) && strategy < ATOM_ISNULL)
		return NULL;
	if (col->kind == VPQ_K_DROPPED)
		return NULL;
	a = MemoryContextAllocZero(p->cxt, sizeof(Atom));
	a->attnum = attnum;
	a->strategy = strategy;
	a->collation = collation;
	a->is_float = col->kind == VPQ_K_FLOAT4 || col->kind == VPQ_K_FLOAT8;
	a->uuid = col->kind == VPQ_K_UUID;
	a->right_type = OidIsValid(right_type) ? right_type : col->basetype;
	if (strategy >= ATOM_ISNULL)
		return a;
	if (col->kind == VPQ_K_TEXT)
	{
		a->bytes_equal = collation_deterministic(collation);
		a->bytes_range = collation_is_c(collation);
		if (!a->bytes_equal)
			return NULL;
	}
	else if (col->kind == VPQ_K_BYTEA || col->kind == VPQ_K_UUID)
	{
		a->bytes_equal = true;
		a->bytes_range = true;
	}
	family = column_family(col);
	if (!OidIsValid(family))
		return NULL;
	if (!OidIsValid(right_type))
		right_type = col->basetype;
	proc = get_opfamily_proc(family, col->basetype, right_type, BTORDER_PROC);
	if (!OidIsValid(proc))
		return NULL;
	fmgr_info_cxt(proc, &a->cmp, p->cxt);
	return a;
}

static PNode *
atom_node(VpqPruner *p, Atom *a)
{
	PNode	   *n;

	if (a == NULL)
		return NULL;
	n = MemoryContextAllocZero(p->cxt, sizeof(PNode));
	n->kind = NODE_ATOM;
	n->atom = a;
	return n;
}

/* The attribute a Var of the scanned relation names, or 0 */
static AttrNumber
var_attnum(Node *node)
{
	while (node && IsA(node, RelabelType))
		node = (Node *) ((RelabelType *) node)->arg;
	if (node && IsA(node, Var) && ((Var *) node)->varattno > 0 && ((Var *) node)->varlevelsup == 0)
		return ((Var *) node)->varattno;
	return 0;
}

static Const *
as_const(Node *node)
{
	while (node && IsA(node, RelabelType))
		node = (Node *) ((RelabelType *) node)->arg;
	return node && IsA(node, Const) ? (Const *) node : NULL;
}

static PNode *compile(VpqPruner *p, Node *node);

/* A geometry column and a literal whose XY bounds can reject a group. */
static PNode *
geo_box_atom(VpqPruner *p, AttrNumber attnum, int strategy, Const *c)
{
	Atom	   *a;

	a = MemoryContextAllocZero(p->cxt, sizeof(Atom));
	a->attnum = attnum;
	a->strategy = strategy;
	a->isnull = c->constisnull;
	if (!a->isnull && !vpq_geo_const_box(c->constvalue, c->consttype, a->box))
		return NULL;
	return atom_node(p, a);
}

static PNode *
compile_spatial(VpqPruner *p, FuncExpr *fn)
{
	AttrNumber att;
	Const *c;
	VpqColumn *col;
	int nargs = list_length(fn->args);
	Const *radius;
	double box[4];
	Atom *a;

	if (nargs != 2 && nargs != 3)
		return NULL;
	att = var_attnum(linitial(fn->args));
	c = as_const(lsecond(fn->args));
	if (!att || !c)
	{
		att = var_attnum(lsecond(fn->args));
		c = as_const(linitial(fn->args));
	}
	if (!att || att > p->t->natts || !c || c->constisnull)
		return NULL;
	col = &p->t->cols[att - 1];
	if (col->geo != VPQ_GEO_GEOMETRY || col->typid != c->consttype)
		return NULL;
	if (nargs == 2)
		return vpq_geo_intersects_literal(fn->funcid, col, c->constvalue) ?
			geo_box_atom(p, att, ATOM_GEO_CHECKED, c) : NULL;
	radius = as_const(lthird(fn->args));
	if (!radius || radius->constisnull || radius->consttype != FLOAT8OID ||
		check_enable_rls(p->t->relid, InvalidOid, true) != RLS_NONE ||
		!vpq_geo_dwithin_box(fn->funcid, col, c->constvalue, DatumGetFloat8(radius->constvalue), box))
		return NULL;
	a = MemoryContextAllocZero(p->cxt, sizeof(Atom));
	a->attnum = att;
	a->strategy = ATOM_GEO_CHECKED;
	memcpy(a->box, box, sizeof(box));
	return atom_node(p, a);
}

static PNode *
compile_opexpr(VpqPruner *p, OpExpr *op)
{
	Node	   *l;
	Node	   *r;
	AttrNumber	attnum;
	Const	   *c;
	Oid			opno = op->opno;
	VpqColumn  *col;
	Oid			family;
	int			strategy;
	Oid			lefttype;
	Oid			righttype;
	Atom	   *a;

	if (list_length(op->args) != 2)
		return NULL;
	l = linitial(op->args);
	r = lsecond(op->args);
	attnum = var_attnum(l);
	c = as_const(r);
	if (attnum == 0 || c == NULL)
	{
		attnum = var_attnum(r);
		c = as_const(l);
		if (attnum == 0 || c == NULL)
			return NULL;
		opno = get_commutator(opno);
		if (!OidIsValid(opno))
			return NULL;
	}
	if (attnum > p->t->natts)
		return NULL;
	col = &p->t->cols[attnum - 1];
	if (col->kind == VPQ_K_DROPPED)
		return NULL;
	if (col->geo == VPQ_GEO_GEOMETRY)
	{
		if (vpq_geo_overlaps_func(get_opcode(opno)) && vpq_geo_type(c->consttype) == VPQ_GEO_GEOMETRY)
			return geo_box_atom(p, attnum, ATOM_GEO_OVERLAPS, c);
		return NULL;
	}
	family = column_family(col);
	if (!OidIsValid(family) || !op_in_opfamily(opno, family))
		return NULL;
	get_op_opfamily_properties(opno, family, false, &strategy, &lefttype, &righttype);
	if (lefttype != col->basetype || strategy == 0)
		return NULL;
	a = make_atom(p, attnum, strategy, righttype, op->inputcollid);
	if (a == NULL)
		return NULL;
	a->nvalues = 1;
	a->values = MemoryContextAlloc(p->cxt, sizeof(Datum));
	a->isnull = c->constisnull;
	a->values[0] = c->constisnull ? (Datum) 0 : c->constvalue;
	return atom_node(p, a);
}

static PNode *
compile_saop(VpqPruner *p, ScalarArrayOpExpr *op)
{
	AttrNumber	attnum;
	Const	   *c;
	VpqColumn  *col;
	Oid			family;
	int			strategy;
	Oid			lefttype;
	Oid			righttype;
	Atom	   *a;
	ArrayType  *arr;
	int16		elmlen;
	bool		elmbyval;
	char		elmalign;
	Datum	   *elems;
	bool	   *nulls;
	int			n;

	if (!op->useOr || list_length(op->args) != 2)
		return NULL;
	attnum = var_attnum(linitial(op->args));
	c = as_const(lsecond(op->args));
	if (attnum == 0 || c == NULL || attnum > p->t->natts)
		return NULL;
	col = &p->t->cols[attnum - 1];
	family = column_family(col);
	if (!OidIsValid(family) || !op_in_opfamily(op->opno, family))
		return NULL;
	get_op_opfamily_properties(op->opno, family, false, &strategy, &lefttype, &righttype);
	if (strategy != BTEqualStrategyNumber || lefttype != col->basetype)
		return NULL;
	a = make_atom(p, attnum, strategy, righttype, op->inputcollid);
	if (a == NULL)
		return NULL;
	if (c->constisnull)
	{
		a->isnull = true;
		return atom_node(p, a);
	}
	arr = DatumGetArrayTypeP(c->constvalue);
	get_typlenbyvalalign(ARR_ELEMTYPE(arr), &elmlen, &elmbyval, &elmalign);
	deconstruct_array(arr, ARR_ELEMTYPE(arr), elmlen, elmbyval, elmalign, &elems, &nulls, &n);
	a->values = MemoryContextAlloc(p->cxt, sizeof(Datum) * Max(n, 1));
	for (int i = 0; i < n; i++)
		if (!nulls[i])
			a->values[a->nvalues++] = elems[i];
	return atom_node(p, a);
}

static PNode *
compile(VpqPruner *p, Node *node)
{
	if (node == NULL)
		return NULL;
	if (IsA(node, OpExpr))
		return compile_opexpr(p, (OpExpr *) node);
	if (IsA(node, FuncExpr))
		return compile_spatial(p, (FuncExpr *) node);
	if (IsA(node, ScalarArrayOpExpr))
		return compile_saop(p, (ScalarArrayOpExpr *) node);
	if (IsA(node, NullTest))
	{
		NullTest   *nt = (NullTest *) node;
		AttrNumber	attnum = var_attnum((Node *) nt->arg);

		if (attnum == 0 || nt->argisrow)
			return NULL;
		return atom_node(p, make_atom(p, attnum, nt->nulltesttype == IS_NULL ? ATOM_ISNULL : ATOM_NOTNULL,
									  InvalidOid, InvalidOid));
	}
	if (IsA(node, Var) && exprType(node) == BOOLOID)
	{
		AttrNumber	attnum = var_attnum(node);
		Atom	   *a;

		if (attnum == 0)
			return NULL;
		a = make_atom(p, attnum, BTEqualStrategyNumber, BOOLOID, InvalidOid);
		if (a == NULL)
			return NULL;
		a->nvalues = 1;
		a->values = MemoryContextAlloc(p->cxt, sizeof(Datum));
		a->values[0] = BoolGetDatum(true);
		return atom_node(p, a);
	}
	if (IsA(node, BoolExpr))
	{
		BoolExpr   *b = (BoolExpr *) node;
		PNode	   *n;
		ListCell   *lc;

		if (b->boolop == NOT_EXPR)
		{
			Node	   *arg = linitial(b->args);
			AttrNumber	attnum = var_attnum(arg);
			Atom	   *a;

			if (attnum == 0 || exprType(arg) != BOOLOID)
				return NULL;
			a = make_atom(p, attnum, BTEqualStrategyNumber, BOOLOID, InvalidOid);
			if (a == NULL)
				return NULL;
			a->nvalues = 1;
			a->values = MemoryContextAlloc(p->cxt, sizeof(Datum));
			a->values[0] = BoolGetDatum(false);
			return atom_node(p, a);
		}
		n = MemoryContextAllocZero(p->cxt, sizeof(PNode));
		n->kind = b->boolop == AND_EXPR ? NODE_AND : NODE_OR;
		foreach(lc, b->args)
		{
			PNode	   *arg = compile(p, lfirst(lc));

			if (arg == NULL)
			{
				/* an OR with an arm that prunes nothing prunes nothing */
				if (n->kind == NODE_OR)
					return NULL;
				continue;
			}
			n->args = lappend(n->args, arg);
		}
		if (n->args == NIL)
			return NULL;
		return n;
	}
	return NULL;
}

/* A btree scan key as an atom: =, ranges, = ANY, IS [NOT] NULL */
static Atom *
key_atom(VpqPruner *p, const ScanKeyData *k)
{
	Atom	   *a;

	if (k->sk_flags & SK_SEARCHNULL)
		return make_atom(p, k->sk_attno, ATOM_ISNULL, InvalidOid, InvalidOid);
	if (k->sk_flags & SK_SEARCHNOTNULL)
		return make_atom(p, k->sk_attno, ATOM_NOTNULL, InvalidOid, InvalidOid);
	if (k->sk_strategy < BTLessStrategyNumber || k->sk_strategy > BTGreaterStrategyNumber)
		return NULL;
	a = make_atom(p, k->sk_attno, k->sk_strategy, k->sk_subtype, k->sk_collation);
	if (a == NULL)
		return NULL;
	if (k->sk_flags & SK_ISNULL)
	{
		a->isnull = true;
		return a;
	}
	if (k->sk_flags & SK_SEARCHARRAY)
	{
		ArrayType  *arr = DatumGetArrayTypeP(k->sk_argument);
		int16		elmlen;
		bool		elmbyval;
		char		elmalign;
		Datum	   *elems;
		bool	   *nulls;
		int			n;

		if (k->sk_strategy != BTEqualStrategyNumber)
			return NULL;
		get_typlenbyvalalign(ARR_ELEMTYPE(arr), &elmlen, &elmbyval, &elmalign);
		deconstruct_array(arr, ARR_ELEMTYPE(arr), elmlen, elmbyval, elmalign, &elems, &nulls, &n);
		a->values = MemoryContextAlloc(p->cxt, sizeof(Datum) * Max(n, 1));
		for (int i = 0; i < n; i++)
			if (!nulls[i])
			{
				a->values[a->nvalues++] = elmbyval ? elems[i] :
					datumCopy(elems[i], false, elmlen);
			}
		return a;
	}
	a->nvalues = 1;
	a->values = MemoryContextAlloc(p->cxt, sizeof(Datum));
	{
		VpqColumn  *col = &p->t->cols[k->sk_attno - 1];
		Oid			rtype = OidIsValid(k->sk_subtype) ? k->sk_subtype : col->basetype;
		int16		len;
		bool		byval;

		get_typlenbyval(rtype, &len, &byval);
		a->values[0] = datumCopy(k->sk_argument, byval, len);
	}
	return a;
}

/* Only built-in comparisons whose order agrees with the statistics.
 * In particular, exclude timestamp/timestamptz cross-type operators,
 * whose conversion depends on the session time zone. */
static bool
count_comparison(VpqTable *t, Node *qual, PNode *n)
{
	Atom	   *a;
	Oid			type;

	if (!IsA(qual, OpExpr) || ((OpExpr *) qual)->opno >= FirstNormalObjectId ||
		n == NULL || n->kind != NODE_ATOM)
		return false;
	a = n->atom;
	type = t->cols[a->attnum - 1].typid;
	if (type == TIMESTAMPOID || type == TIMESTAMPTZOID)
		return a->right_type == type;
	return (type == INT2OID || type == INT4OID || type == INT8OID) &&
		(a->right_type == INT2OID || a->right_type == INT4OID || a->right_type == INT8OID);
}

VpqPruner *
vpq_pruner_make(VpqTable *t, List *quals, int nkeys, const ScanKeyData *keys)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext, "vexec_parquet pruner",
											  ALLOCSET_SMALL_SIZES);
	MemoryContext old = MemoryContextSwitchTo(cxt);
	VpqPruner  *p = palloc0(sizeof(VpqPruner));
	ListCell   *lc;
	PNode	   *and;

	p->t = t;
	p->cxt = cxt;
	and = palloc0(sizeof(PNode));
	and->kind = NODE_AND;
	p->count_quals = quals != NIL;
	foreach(lc, quals)
	{
		PNode	   *n = compile(p, lfirst(lc));

		/* Partial compilation is sufficient for pruning, never for counting. */
		if (p->count_quals && !count_comparison(t, lfirst(lc), n))
			p->count_quals = false;
		if (n)
			and->args = lappend(and->args, n);
	}
	p->quals = and->args != NIL ? and : NULL;
	MemoryContextSwitchTo(old);
	vpq_pruner_set_keys(p, 0, nkeys, keys);
	return p;
}

void
vpq_pruner_set_keys(VpqPruner *p, int which, int nkeys, const ScanKeyData *keys)
{
	MemoryContext old = MemoryContextSwitchTo(p->cxt);

	if (nkeys)
		p->keysets_present |= 1U << which;
	else
		p->keysets_present &= ~(1U << which);
	p->keysets[which] = NIL;
	for (int i = 0; i < nkeys; i++)
	{
		Atom	   *a = key_atom(p, &keys[i]);

		if (a)
			p->keysets[which] = lappend(p->keysets[which], a);
	}
	MemoryContextSwitchTo(old);
}

bool
vpq_pruner_active(VpqPruner *p)
{
	if (p == NULL || !vpq_enable_pruning)
		return false;
	if (p->quals != NULL)
		return true;
	for (int i = 0; i < NKEYSETS; i++)
		if (p->keysets[i] != NIL)
			return true;
	return false;
}

static bool
uses_column(PNode *n, AttrNumber attnum)
{
	ListCell   *lc;

	if (!n)
		return false;
	if (n->kind == NODE_ATOM)
		return n->atom->attnum == attnum;
	foreach(lc, n->args)
		if (uses_column(lfirst(lc), attnum))
			return true;
	return false;
}

bool
vpq_pruner_uses_column(VpqPruner *p, AttrNumber attnum)
{
	ListCell   *lc;

	if (uses_column(p->quals, attnum))
		return true;
	for (int i = 0; i < NKEYSETS; i++)
		foreach(lc, p->keysets[i])
			if (((Atom *) lfirst(lc))->attnum == attnum)
				return true;
	return false;
}

/* The stat's value against the atom's constant: <0, 0, >0 */
static int
compare(Atom *a, const VpqStat *s, Datum stat, Datum value)
{
	if (s->bytewise)
	{
		bytea	   *sb = DatumGetByteaPP(stat);

		if (a->uuid)
			return vpq_bytes_cmp(VARDATA_ANY(sb), VARSIZE_ANY_EXHDR(sb), DatumGetPointer(value), 16);
		else
		{
			struct varlena *vb = (struct varlena *) PG_DETOAST_DATUM_PACKED(value);

			return vpq_bytes_cmp(VARDATA_ANY(sb), VARSIZE_ANY_EXHDR(sb), VARDATA_ANY(vb),
								 VARSIZE_ANY_EXHDR(vb));
		}
	}
	return DatumGetInt32(FunctionCall2Coll(&a->cmp, a->collation, stat, value));
}

static bool
value_is_nan(Atom *a, Datum v)
{
	if (!a->is_float)
		return false;
	if (a->right_type == FLOAT4OID)
		return isnan((double) DatumGetFloat4(v));
	if (a->right_type == FLOAT8OID)
		return isnan(DatumGetFloat8(v));
	return true;
}

static bool
one_may_match(Atom *a, const VpqStat *s, Datum v)
{
	int			strategy = a->strategy;
	bool		range = strategy != BTEqualStrategyNumber;

	if (s->bytewise && ((range && !a->bytes_range) || (!range && !a->bytes_equal)))
		return true;
	if (s->may_nan && (strategy == BTGreaterStrategyNumber || strategy == BTGreaterEqualStrategyNumber ||
					   value_is_nan(a, v)))
		return true;
	switch (strategy)
	{
		case BTLessStrategyNumber:
			return compare(a, s, s->min, v) < 0;
		case BTLessEqualStrategyNumber:
			return compare(a, s, s->min, v) <= 0;
		case BTEqualStrategyNumber:
			return compare(a, s, s->min, v) <= 0 && compare(a, s, s->max, v) >= 0;
		case BTGreaterEqualStrategyNumber:
			return compare(a, s, s->max, v) >= 0;
		case BTGreaterStrategyNumber:
			return compare(a, s, s->max, v) > 0;
	}
	return true;
}

bool
vpq_pruner_can_count(VpqPruner *p)
{
	return vpq_enable_pruning && p->count_quals && p->keysets_present == 0;
}

/* Every physical row satisfies the comparison, hence every visible row does. */
static bool
comparison_covers_group(Atom *a, const VpqStat *s)
{
	Datum		v = a->values[0];

	if (a->isnull || s == NULL || s->nulls != 0 || !s->has_minmax || !s->exact || s->integer_conversion)
		return false;
	switch (a->strategy)
	{
		case BTLessStrategyNumber:
			return compare(a, s, s->max, v) < 0;
		case BTLessEqualStrategyNumber:
			return compare(a, s, s->max, v) <= 0;
		case BTEqualStrategyNumber:
			return compare(a, s, s->min, v) == 0 && compare(a, s, s->max, v) == 0;
		case BTGreaterEqualStrategyNumber:
			return compare(a, s, s->min, v) >= 0;
		case BTGreaterStrategyNumber:
			return compare(a, s, s->min, v) > 0;
	}
	return false;
}

bool
vpq_pruner_all_match(VpqPruner *p, VpqFileEntry *file, int rg)
{
	ListCell   *lc;

	if (!vpq_pruner_can_count(p))
		return false;
	foreach(lc, p->quals->args)
	{
		PNode	   *n = lfirst(lc);

		if (!comparison_covers_group(n->atom, vpq_unit_stat(p->t, file, rg, n->atom->attnum)))
			return false;
	}
	return true;
}

/* The column is used only by these filters. Its real minimum can stand
 * for every row only when all comparisons on it hold for every row. */
bool
vpq_pruner_filter_value(VpqPruner *p, VpqFileEntry *file, int rg, AttrNumber attnum, Datum *value)
{
	const VpqStat *s = NULL;
	ListCell   *lc;

	if (!vpq_pruner_can_count(p))
		return false;
	foreach(lc, p->quals->args)
	{
		PNode	   *n = lfirst(lc);

		if (n->atom->attnum != attnum)
			continue;
		if (!s)
			s = vpq_unit_stat(p->t, file, rg, attnum);
		if (!comparison_covers_group(n->atom, s))
			return false;
	}
	if (!s)
		return false;
	*value = s->min;
	return true;
}

static bool
atom_may_match(Atom *a, VpqStatFn stat, VpqBloomFn bloom, void *arg, int64 rows)
{
	const VpqStat *s = stat(arg, a->attnum);
	int64		integers[32];
	int			n = 0;
	bool		probe = bloom && a->strategy == BTEqualStrategyNumber &&
		a->nvalues <= lengthof(integers) &&
		(a->right_type == INT2OID || a->right_type == INT4OID || a->right_type == INT8OID);

	if (a->strategy == ATOM_ISNULL)
		return s == NULL || s->nulls != 0;
	if (a->strategy == ATOM_NOTNULL)
		return s == NULL || s->nulls < 0 || s->nulls < rows;
	if (a->strategy == ATOM_GEO_CHECKED && (!s || !s->geo_checked))
		return true;
	if (a->isnull || (s && s->nulls >= rows))
		return false;
	if (a->strategy == ATOM_GEO_OVERLAPS || a->strategy == ATOM_GEO_CHECKED)
		return s == NULL || !s->has_box || vpq_geo_boxes_overlap(s->box, a->box);
	for (int i = 0; i < a->nvalues; i++)
	{
		Datum		v = a->values[i];

		if (s && s->has_minmax && !one_may_match(a, s, v))
			continue;
		if (!probe)
			return true;
		switch (a->right_type)
		{
			case INT2OID:
				integers[n++] = DatumGetInt16(v);
				break;
			case INT4OID:
				integers[n++] = DatumGetInt32(v);
				break;
			case INT8OID:
				integers[n++] = DatumGetInt64(v);
				break;
		}
	}
	return n > 0 && bloom(arg, a->attnum, integers, n);
}

static bool
node_may_match(PNode *n, VpqStatFn stat, VpqBloomFn bloom, void *arg, int64 rows)
{
	ListCell   *lc;

	switch (n->kind)
	{
		case NODE_ATOM:
			return atom_may_match(n->atom, stat, bloom, arg, rows);
		case NODE_AND:
			foreach(lc, n->args)
				if (!node_may_match(lfirst(lc), stat, bloom, arg, rows))
					return false;
			return true;
		case NODE_OR:
			foreach(lc, n->args)
				if (node_may_match(lfirst(lc), stat, bloom, arg, rows))
					return true;
			return false;
	}
	return true;
}

/* Whether a unit of rows rows, its statistics by stat(), may hold a row the quals and keys keep */
bool
vpq_pruner_may_match(VpqPruner *p, VpqStatFn stat, VpqBloomFn bloom, void *arg, int64 rows)
{
	if (!vpq_pruner_active(p))
		return true;
	if (p->quals != NULL && !node_may_match(p->quals, stat, bloom, arg, rows))
		return false;
	for (int i = 0; i < NKEYSETS; i++)
	{
		ListCell   *lc;

		foreach(lc, p->keysets[i])
			if (!atom_may_match(lfirst(lc), stat, bloom, arg, rows))
				return false;
	}
	return true;
}

/* Only a required conjunct can eliminate rows by itself. */
static const double *
required_box(PNode *n, AttrNumber att, bool geo_checked)
{
	ListCell *lc;

	if (!n || n->kind == NODE_OR)
		return NULL;
	if (n->kind == NODE_ATOM)
		return n->atom->attnum == att && !n->atom->isnull &&
			(n->atom->strategy == ATOM_GEO_OVERLAPS ||
			 (geo_checked && n->atom->strategy == ATOM_GEO_CHECKED)) ? n->atom->box : NULL;
	foreach(lc, n->args)
	{
		const double *box = required_box(lfirst(lc), att, geo_checked);

		if (box)
			return box;
	}
	return NULL;
}

const double *
vpq_pruner_box(VpqPruner *p, AttrNumber att, const VpqStat *stat)
{
	return p ? required_box(p->quals, att, stat && stat->geo_checked) : NULL;
}
