/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * Stock PostGIS 2-D BRIN summaries can lose empty geometries, and a
 * summary starting with an empty bounding box can lose subsequent
 * nonempty geometries. Do not trust their geometric pruning conditions
 * for DuckDB tables. Keep the original restrictions for bitmap recheck
 * and costing, while leaving other columns' index conditions intact.
 *
 * Inspect the operator family's support functions, not search_path or
 * a type name. A corrected PostGIS family with its own consistent
 * support function needs no workaround.
 */
#include "postgres.h"

#include "access/brin_internal.h"
#include "catalog/dependency.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_opfamily.h"
#include "catalog/pg_proc.h"
#include "commands/extension.h"
#include "optimizer/pathnode.h"
#include "utils/index_selfuncs.h"
#include "utils/lsyscache.h"

#include "vd.h"

static build_simple_rel_hook_type previous_build_rel;

static bool
unsafe_family(IndexOptInfo *index, int col, Oid postgis)
{
	Oid			family = index->opfamily[col];
	Oid			type = index->opcintype[col];
	Oid			add;
	Oid			consistent;
	char	   *name;

	if (!OidIsValid(postgis) ||
		getExtensionOfObject(OperatorFamilyRelationId, family) != postgis)
		return false;
	add = get_opfamily_proc(family, type, type, BRIN_PROCNUM_ADDVALUE);
	if (!OidIsValid(add) ||
		getExtensionOfObject(ProcedureRelationId, add) != postgis)
		return false;
	name = get_func_name(add);
	if (!name || strcmp(name, "geom2d_brin_inclusion_add_value") != 0)
		return false;
	consistent = get_opfamily_proc(family, type, type, BRIN_PROCNUM_CONSISTENT);
	name = get_func_name(consistent);
	return name && strcmp(name, "brin_inclusion_consistent") == 0;
}

static void
safe_brin_cost(PlannerInfo *root, IndexPath *path, double loops,
			   Cost *startup, Cost *total, Selectivity *selectivity,
			   double *correlation, double *pages)
{
	IndexOptInfo *index = path->indexinfo;
	Oid			postgis = get_extension_oid("postgis", true);
	List	   *clauses = NIL;
	ListCell   *lc;

	foreach(lc, path->indexclauses)
	{
		IndexClause *clause = lfirst_node(IndexClause, lc);

		if (unsafe_family(index, clause->indexcol, postgis))
		{
			List	   *safe = NIL;
			ListCell   *qc;

			foreach(qc, clause->indexquals)
			{
				RestrictInfo *qual = lfirst_node(RestrictInfo, qc);

				/* NULL tests do not consult the geometric summary. */
				if (IsA(qual->clause, NullTest))
					safe = lappend(safe, qual);
			}
			if (list_length(safe) != list_length(clause->indexquals))
			{
				IndexClause *replacement = makeNode(IndexClause);

				/* IndexClauses are shared by paths. Preserve the original
				 * RestrictInfo so create_bitmap_subplan retains the filter,
				 * including at the appropriate branch of a BitmapOr. */
				*replacement = *clause;
				replacement->indexquals = safe;
				replacement->lossy = true;
				clause = replacement;
			}
		}
		clauses = lappend(clauses, clause);
	}
	path->indexclauses = clauses;
	brincostestimate(root, path, loops, startup, total, selectivity,
					 correlation, pages);
}

static void
on_build_rel(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte)
{
	Relation	table;
	Oid			postgis;
	ListCell   *lc;
	bool		duckdb;

	if (previous_build_rel)
		previous_build_rel(root, rel, rte);
	if (rte->rtekind != RTE_RELATION || !rel->indexlist ||
		!(postgis = get_extension_oid("postgis", true)))
		return;
	table = RelationIdGetRelation(rte->relid);
	if (!RelationIsValid(table))
		return;
	duckdb = table->rd_tableam == &vd_am;
	RelationClose(table);
	if (!duckdb)
		return;

	foreach(lc, rel->indexlist)
	{
		IndexOptInfo *index = lfirst_node(IndexOptInfo, lc);

		if (index->relam != BRIN_AM_OID ||
			index->amcostestimate != brincostestimate)
			continue;
		for (int col = 0; col < index->nkeycolumns; col++)
			if (unsafe_family(index, col, postgis))
			{
				index->amcostestimate = safe_brin_cost;
				break;
			}
	}
}

void
vd_brin_init(void)
{
	previous_build_rel = build_simple_rel_hook;
	build_simple_rel_hook = on_build_rel;
}
