/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Exact, deferred maintenance for a single grouped integer measure. */
#include "postgres.h"

#include "catalog/pg_type_d.h"
#include "executor/spi.h"
#include "miscadmin.h"
#include "optimizer/optimizer.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"

#include "matview.h"

/* Use the exposed counts as sufficient state. In particular an all-NULL
 * group has a positive row count and a zero measure count. */
bool
vexec_matview_aggregate_columns(Query *query, AttrNumber key, AggregateColumns *cols)
{
	List	   *columns;

	if (!query->hasGroupRTE || list_length(query->groupClause) != 1 ||
		query->jointree->quals || list_length(vexec_matview_sources(query)) != 1)
		return false;
	columns = (List *) flatten_group_exprs(NULL, query, (Node *) query->targetList);
	foreach_ptr(TargetEntry, tle, columns)
	{
		Aggref	   *a;
		Var		   *v;
		AttrNumber *pos;

		if (tle->resjunk)
			return false;
		if (IsA(tle->expr, Var) && ((Var *) tle->expr)->varattno == key)
			continue;
		if (!IsA(tle->expr, Aggref))
			return false;
		a = (Aggref *) tle->expr;
		if (a->aggfilter || a->aggorder || (a->aggdistinct && a->aggfnoid != F_COUNT_ANY))
			return false;
		switch (a->aggfnoid)
		{
			case F_COUNT_: pos = &cols->rows; break;
			case F_COUNT_ANY: pos = a->aggdistinct ? &cols->distinct_count : &cols->count; break;
			case F_SUM_INT2: case F_SUM_INT4: case F_SUM_INT8: pos = &cols->sum; break;
			case F_AVG_INT2: case F_AVG_INT4: case F_AVG_INT8: pos = &cols->average; break;
			case F_MIN_INT2: case F_MIN_INT4: case F_MIN_INT8: pos = &cols->minimum; break;
			case F_MAX_INT2: case F_MAX_INT4: case F_MAX_INT8: pos = &cols->maximum; break;
			default: return false;
		}
		if (*pos)
			return false;
		*pos = tle->resno;
		if (a->aggstar)
			continue;
		if (list_length(a->args) != 1)
			return false;
		v = (Var *) linitial_node(TargetEntry, a->args)->expr;
		if (!IsA(v, Var) || v->varno != 1 || v->varattno <= 0 ||
			(v->vartype != INT2OID && v->vartype != INT4OID && v->vartype != INT8OID) ||
			(cols->measure && cols->measure != v->varattno))
			return false;
		cols->measure = v->varattno;
	}
	return cols->rows && cols->count && cols->sum && cols->measure;
}

/* The transition cursor projects the native key followed by the eight
 * payload attributes of changes. Only distinct counts need value detail. */
char *
vexec_matview_transition_sql(const char *key, const char *measure, bool distinct,
							 bool old_rows, bool new_rows)
{
	return psprintf(
		"WITH movement(k,x,dir) AS (%s%s%s), folded AS ("
		" SELECT k,sum(dir) AS n,vexec_matview.signed_totals(x,dir) AS s,"
		" min(x) FILTER (WHERE dir=1) AS lo,max(x) FILTER (WHERE dir=1) AS hi,"
		" min(x) FILTER (WHERE dir=-1) AS gone_lo,max(x) FILTER (WHERE dir=-1) AS gone_hi,"
		" %s AS item FROM movement GROUP BY k%s)"
		" SELECT k,n,(s).n,(s).total,lo,hi,gone_lo,gone_hi,item FROM folded",
		old_rows ? psprintf("SELECT %s,%s::bigint,-1 FROM vx_old", key, measure) : "",
		old_rows && new_rows ? " UNION ALL " : "",
		new_rows ? psprintf("SELECT %s,%s::bigint,1 FROM vx_new", key, measure) : "",
		distinct ? "x" : "NULL::bigint", distinct ? ",x" : "");
}

static const char *
column_name(Relation rel, AttrNumber att)
{
	return quote_identifier(NameStr(TupleDescAttr(RelationGetDescr(rel), att - 1)->attname));
}

static char *
relation_name(Relation rel)
{
	return quote_qualified_identifier(get_namespace_name(RelationGetNamespace(rel)),
									  RelationGetRelationName(rel));
}

static char *
merge_sql(Relation base, Relation view, AttrNumber key, AttrNumber output, AggregateColumns *c)
{
	StringInfoData sql;
	StringInfoData projection;
	const char *source = relation_name(base);
	const char *target = relation_name(view);
	const char *k = column_name(base, key);
	const char *x = column_name(base, c->measure);
	const char *out = column_name(view, output);
	Oid			keytype = TupleDescAttr(RelationGetDescr(base), key - 1)->atttypid;
	const char *bucket = keytype == DATEOID ?
		"CASE bucket WHEN -2147483648 THEN '-infinity'::date WHEN 2147483647 THEN 'infinity'::date"
		" ELSE date '2000-01-01'+bucket::integer END" :
		psprintf("bucket::%s", format_type_be(keytype));
	const char *match = psprintf("(b.%s=d.k OR (d.k IS NULL AND b.%s IS NULL))", k, k);

	initStringInfo(&sql);
	appendStringInfo(&sql,
					 "WITH movements AS (SELECT %s AS k,sum(row_delta) AS nr,"
					 " sum(count_delta) AS nc,sum(sum_delta) AS dx,min(added_min) AS lo,"
					 " max(added_max) AS hi,min(removed_min) AS gone_lo,max(removed_max) AS gone_hi,"
					 " distinct_value AS item FROM vexec_matview.changes WHERE watch=$1 AND kind=1"
					 " GROUP BY bucket,distinct_value),", bucket);
	if (c->distinct_count)
	{
		/* Current multiplicity minus the signed change is the previous
		 * multiplicity. Count first additions and last removals only. */
		appendStringInfo(&sql,
						 " grouped AS (SELECT d.k,sum(d.nr) AS nr,sum(d.nc) AS nc,sum(d.dx) AS dx,"
						 " min(d.lo) AS lo,max(d.hi) AS hi,min(d.gone_lo) AS gone_lo,max(d.gone_hi) AS gone_hi,"
						 " sum(CASE WHEN d.item IS NULL OR d.nc=0 THEN 0"
						 " WHEN copies=0 THEN -1 WHEN copies=d.nc THEN 1 ELSE 0 END) AS nd"
						 " FROM (SELECT m.k,m.item,m.nr,m.nc,m.dx,m.lo,m.hi,m.gone_lo,m.gone_hi,"
						 " count(b.%s) AS copies FROM movements m LEFT JOIN %s b"
						 " ON b.%s=m.item AND (b.%s=m.k OR (m.k IS NULL AND b.%s IS NULL))"
						 " GROUP BY m.k,m.item,m.nr,m.nc,m.dx,m.lo,m.hi,m.gone_lo,m.gone_hi) d"
						 " GROUP BY d.k),", x, source, x, k, k);
	}
	/* Keep the ordinary join hashable for large batches. A separate
	 * branch handles the single NULL group without a sentinel value. */
	initStringInfo(&projection);
	appendStringInfo(&projection,
					 "SELECT d.*,coalesce(v.%s,0)+d.nr AS rows_now,"
					 " coalesce(v.%s,0)+d.nc AS count_now,coalesce(v.%s,0)+d.dx AS sum_now",
					 column_name(view, c->rows), column_name(view, c->count), column_name(view, c->sum));
	if (c->distinct_count)
		appendStringInfo(&projection, ",coalesce(v.%s,0)+d.nd AS distinct_now", column_name(view, c->distinct_count));
	if (c->minimum)
		appendStringInfo(&projection, ",v.%s AS old_min", column_name(view, c->minimum));
	if (c->maximum)
		appendStringInfo(&projection, ",v.%s AS old_max", column_name(view, c->maximum));
	appendStringInfo(&sql,
					 " merged AS (%s FROM %s d LEFT JOIN %s v ON v.%s=d.k WHERE d.k IS NOT NULL"
					 " UNION ALL %s FROM %s d LEFT JOIN %s v ON v.%s IS NULL WHERE d.k IS NULL) SELECT ",
					 projection.data, c->distinct_count ? "grouped" : "movements", target, out,
					 projection.data, c->distinct_count ? "grouped" : "movements", target, out);
	for (int i = 1; i <= RelationGetDescr(view)->natts; i++)
	{
		const char *expr;
		Oid			oid = TupleDescAttr(RelationGetDescr(view), i - 1)->atttypid;

		if (i == c->rows)
			expr = "rows_now";
		else if (i == c->count)
			expr = "count_now";
		else if (i == c->sum)
			expr = "CASE WHEN count_now>0 THEN sum_now END";
		else if (i == c->average)
			expr = "sum_now/nullif(count_now,0)";
		else if (i == c->distinct_count)
			expr = "distinct_now";
		else if (i == c->minimum)
			expr = psprintf("CASE WHEN least(old_min,lo)>=gone_lo THEN (SELECT min(b.%s) FROM %s b WHERE %s)"
							" ELSE least(old_min,lo) END", x, source, match);
		else if (i == c->maximum)
			expr = psprintf("CASE WHEN greatest(old_max,hi)<=gone_hi THEN (SELECT max(b.%s) FROM %s b WHERE %s)"
							" ELSE greatest(old_max,hi) END", x, source, match);
		else
			expr = "d.k";
		appendStringInfo(&sql, "%s(%s)::%s", i == 1 ? "" : ",", expr, format_type_be(oid));
	}
	appendStringInfoString(&sql, " FROM merged d WHERE rows_now>0");
	return sql.data;
}

/* Materialize replacements before deleting the old rows. Older triggers
 * have no payload, so they keep using the stored definition. */
Tuplestorestate *
vexec_matview_merge(Query *query, Relation base, Relation view, AttrNumber key,
					AttrNumber output, Oid watch)
{
	AggregateColumns cols = {0};
	Oid			type = OIDOID;
	Datum		arg = ObjectIdGetDatum(watch);
	Tuplestorestate *store;
	Portal		cursor;
	char	   *sql;

	if (!vexec_matview_aggregate_columns(query, key, &cols))
		return NULL;
	if (SPI_execute_with_args("SELECT FROM vexec_matview.changes WHERE watch=$1"
							  " AND kind=1 AND row_delta IS NULL LIMIT 1",
							  1, &type, &arg, NULL, true, 1) != SPI_OK_SELECT)
		elog(ERROR, "could not check aggregate payload");
	if (SPI_processed)
		return NULL;
	sql = merge_sql(base, view, key, output, &cols);
	store = tuplestore_begin_heap(false, false, work_mem);
	cursor = SPI_cursor_open_with_args(NULL, sql, 1, &type, &arg, NULL, true, CURSOR_OPT_NO_SCROLL);
	for (;;)
	{
		uint64		n;

		SPI_cursor_fetch(cursor, true, 256);
		n = SPI_processed;
		for (uint64 i = 0; i < n; i++)
			tuplestore_puttuple(store, SPI_tuptable->vals[i]);
		SPI_freetuptable(SPI_tuptable);
		if (!n)
			break;
	}
	SPI_cursor_close(cursor);
	return store;
}
