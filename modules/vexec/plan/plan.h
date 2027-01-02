/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026-2027 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * plan.h
 *	  The vectorized planner's shared core (pg_vector_executor.md §3.3.2):
 *	  the capability oracle, the vector cost model, the reasons, and the
 *	  plan check, with the state they keep while a statement is planned.
 *
 * For every scan, hash join, aggregation and sort a planner considers, the
 * vectorized planner settles whether a vector alternative exists (the
 * oracle), what it costs (the cost model), and whether it wins (the
 * planner's own search).  Every alternative not taken keeps its reason, for
 * EXPLAIN's vexec option.
 *
 * In V1 the scan is vectorized: VecScan, and ORCA's Results over it as
 * VecResult; in V2 aggregation, VecAgg; in V3 hash joins, VecHashJoin; in
 * V4 sorts, VecSort, and scans in parallel; in V5 ORCA's hashed window,
 * VecWindowHashAgg, and ORCA's search priced with vexec's nodes (§5).
 *
 *-------------------------------------------------------------------------
 */
#ifndef VEXEC_PLAN_H
#define VEXEC_PLAN_H

#include "nodes/pathnodes.h"
#include "nodes/plannodes.h"
#include "utils/relcache.h"

#include "vexec_source.h"

#include "vexec.h"
#include "batch/batch.h"

typedef struct VexecWitness
{
	Var *key;
	Var *value;
	Var *outerkey;
	Var *outervalue;
	Oid eqop;
	OpExpr *condition;
} VexecWitness;

extern bool vexec_match_witness(Query *root, Node *qual, bool conditional, VexecWitness *w);
extern void vexec_pivot_groups(Query *q);
extern void vexec_route_window_udfs(Query *, PlannerGlobal *);
extern void vexec_adjacent_ranks(Query *q);
extern void vexec_share_dimensions(Query *q);
extern void vexec_share_fact_measures(Query *q);
extern void vexec_share_aggregate_input(Query *q, PlannerGlobal *glob);
extern void vexec_count_membership(Query *q);
extern void vexec_cascade_rollups(Query *q);
extern void vexec_filter_shared_cte(Query *q);
extern bool vexec_missing_execute(Node *n, void *context);
extern bool vexec_unsafe_merge_predicate(Node *n, void *context);
extern void vexec_route_aggregates(Query *q);
extern void vexec_merge_counts(Query *q, bool use_filter);
extern bool vexec_repeated_key(Query *q, Var *key, double rows, int repeats);
extern bool vexec_inner_from(Node *n, JoinExpr *removed, List **from, List **quals);
extern void vexec_split_fact_join(Query *root);
extern void vexec_rewrite_correlated(Query *root);
extern void vexec_rewrite_scalar_aggregates(Query *root);
extern void vexec_batch_membership(Query *q);
extern bool vexec_lookup_index(Oid relid, AttrNumber first, Oid equality, Oid coll,
								   AttrNumber second, Oid range_op);
extern void vexec_rewrite_membership(Query *root);
extern void vexec_transfer_predicates(Query *query);
extern void vexec_hoist_invariants(Query *query);
extern void vexec_defer_group_casts(Query *query);
extern void vexec_fold_filter_casts(Query *query, PlannerGlobal *glob);
extern Path *vexec_index_reuse_path(PlannerInfo *root, RelOptInfo *rel, IndexPath *index);

/*
 * What the oracle makes of an expression (§3.3.2): its kernel steps, its
 * fallback steps -- PostgreSQL's evaluator, row by row, inside the vector
 * node -- its calls bound to kernel packs' declarations (§3.17), or that it
 * cannot be in a vector node at all.  The costs are per row, at
 * PostgreSQL's own prices (cost_qual_eval_node); the cost model applies the
 * vector factor to the kernels' share only: a declared call is the
 * extension's own function through fmgr, whose work is all its own, and is
 * priced as PostgreSQL prices the call -- a prefiltered one as the whole
 * function, until the share of rows its prefilter decides is known.
 */
typedef struct VexecSteps
{
	int			kernel;
	int			fallback;
	int			declared;
	int			lazy;			/* whole expressions evaluated in row order */
	Cost		kernel_cost;
	Cost		fallback_cost;
	Cost		startup;
	const char *refusal;		/* not in a vector node: why; NULL if it can
								 * be */
} VexecSteps;

/* The cost of a vector alternative, beside its row counterpart's (§3.3.2). */
typedef struct VexecCost
{
	Cost		row_startup;	/* PostgreSQL's own, from its cost functions */
	Cost		row_total;
	Cost		startup;		/* the vector alternative's */
	Cost		total;			/* rowout included */
	Cost		convert_in;		/* transposing row inputs, included */
	Cost		rowout;			/* handing rows to a row parent, included */
	double		rows;
} VexecCost;

/* One vector alternative a planner considered, and what became of it. */
typedef struct VexecAlt
{
	const char *node;			/* VecScan, VecHashJoin, VecAgg, VecSort */
	char	   *target;			/* the relations, or the stage */
	const void *root;			/* joins: the query level, whose range table
								 * relids index */
	Relids		relids;			/* joins: one record per join relation */
	bool		possible;		/* the oracle accepted it */
	const char *status;			/* possible: "added", "built", "not chosen",
								 * "not built" */
	char	   *reason;			/* why not possible, or what became of it */
	char	   *detail;			/* source, steps, layouts */
	VexecCost	cost;
} VexecAlt;

/*
 * A source's planning figures as a statement's planning began
 * (pg_vector_executor.md §3.41, OT5): what grew by its end is the
 * statement's (reasons.c, vexec_summary_node()).
 */
typedef struct VexecPlanningMark
{
	const VexecSourceRoutine *src;
	int			n;
	VexecSourceFigure figures[VEXEC_SOURCE_FIGURES_MAX];
} VexecPlanningMark;

/* What a statement's planning keeps (PlannerGlobal's extension state). */
typedef struct VexecPlanState
{
	MemoryContext mcxt;			/* planning's: GEQO's join contexts are
								 * shorter */
	int			mode;			/* vexec.mode when planning began */
	bool		gate_open;		/* the statement's gates (§3.3.3) */
	const char *gate_reason;
	Oid			count_update_target; /* only independent read-only count InitPlans */
	bool		record;			/* keep the alternatives for EXPLAIN */
	VexecLayoutConfig layout;	/* the format the conversions are priced in */
	List	   *alts;			/* VexecAlt */
	int			nalts;
	int			dropped;		/* past the record's cap */
	int			npossible;		/* vector nodes the oracle accepted, built or
								 * added as paths: what
								 * vexec.debug_require_vector asks of a plan */
	bool		joins_built;	/* a VecHashJoin's plan was made */
	bool		sorts_built;	/* a sort or window path needs scan tuple fixup */
	List	   *kept_scans;		/* base relations' VecScan paths, kept aside
								 * for an ORDER BY's late columns
								 * (plan/sort.c, vexec_sort_keep_scan()) */
	List	   *kept_aggs;		/* W7: grouped relations' device VecAgg paths,
								 * kept aside for a bounded VecSort's rank
								 * (plan/agg.c, keep_device_path()) */
	Query	   *parse;			/* ORCA's: the statement, while it is planned */
	bool		orca_costed;	/* ORCA's search priced vexec's nodes
								 * (CCostModelVec): translation builds them
								 * where it priced them */
	List	   *relation_oids;	/* ORCA's: relations its plan depends on
								 * beyond its range table, a VecInsert's
								 * partitions (plan/insert.c) */
	bool		insert_inputs;	/* ORCA's: a VecInsert made a ModifyTable's
								 * input, numbered once its plan is made */
	int			cursor_options; /* ORCA's: the statement's */
	int			motions_framed; /* ORCA's Motions given frames (motion.c),
								 * whose nodes are numbered at its end */
	uint64		statement;		/* W20: the token its asks of the device
								 * carry (exec/devasked.c) */

	/*
	 * pg_vector_executor.md §3.41, OT6: the oracle's refusals, in every
	 * mode, as the planner met them -- a join relation's each time its hook
	 * fired -- and the first one's reason; and OT5's sources' planning
	 * figures as the planning began
	 */
	int			nrefused;
	char	   *first_refusal;
	int			nmarks;
	VexecPlanningMark *marks;
	uint64		feedback_key;
	uint32		avoid_probes;
	uint64		bridge_key;
	Index		bridge_leaf;
	bool		bridge_trial;
	const char *bridge_reason;
} VexecPlanState;

extern void vexec_filter_bridge(Query *q, VexecPlanState *ps, PlannerGlobal *glob);
extern Path *vexec_set_project_path(PlannerInfo *root, Path *input, VexecPlanState *ps);

/* The most alternatives one statement records. */
#define VEXEC_MAX_ALTS		256

/* oracle.c */
extern void vexec_oracle_expr(PlannerInfo *root, Node *expr, VexecSteps *steps);
extern void vexec_oracle_exprs(PlannerInfo *root, List *exprs, VexecSteps *steps);
extern bool vexec_kernel_bound(Oid funcid, Oid inputtype, Oid collation);

/* cost.c */
extern double vexec_parallel_divisor(Path *path);
extern void vexec_cost_scan(PlannerInfo *root, RelOptInfo *rel, Path *rowpath,
							const VexecSteps *quals, const VexecSteps *target,
							int ncols_in, int ncols_out, double source_rows, double source_bytes,
							VexecCost *cost);
extern void vexec_cost_scan_device(PlannerInfo *root, RelOptInfo *rel, double bytes, double rows,
								   int ncols_out, double width_out, VexecCost *cost);
extern void vexec_hash_model_install(void);
extern void vexec_cost_hashjoin(PlannerInfo *root, Path *rowpath,
								Path *outer, Path *inner, int nclauses,
								int nclauses_kernel, bool outer_vector,
								bool inner_vector, const JoinPathExtraData *extra,
								VexecCost *cost);
extern void vexec_cost_plan_hashjoin(Plan *join, Plan *outer, Plan *inner, int nclauses,
									 int nclauses_kernel, VexecCost *cost);
extern bool vexec_join_device(JoinType jointype, List *hashclauses, double outer_rows,
							  double inner_rows);
extern Cost vexec_cost_agg_device(Cost cpu, double bytes, double group_bytes);
extern void vexec_cost_agg(PlannerInfo *root, Path *rowpath, Path *input,
						   bool input_vector, int ngroupcols, int ngroupcols_kernel,
						   int naggs_kernel, double numgroups, VexecCost *cost);
extern void vexec_cost_plan_agg(Plan *agg, int ngroupcols, int naggs, int naggs_kernel,
								bool input_vector, VexecCost *cost);
extern void vexec_cost_sort(PlannerInfo *root, Path *rowpath, Path *input, bool input_vector,
							VexecCost *cost);
extern void vexec_cost_hash_window(SortPath *sort, WindowClause *wc, double groups, VexecCost *cost);
extern Cost vexec_cost_rowout(Path *path);
extern void vexec_cost_plan_sort(Plan *sort, bool input_vector, VexecCost *cost);
extern void vexec_cost_topn(PlannerInfo *root, VexecCost *cost, Path *input,
						   List *keys, int64 bound);
extern void vexec_cost_bitmapscan(PlannerInfo *root, RelOptInfo *rel, Path *rowpath,
								  const VexecSteps *quals, const VexecSteps *target,
								  VexecCost *cost);
extern void vexec_cost_plan_scan(Relation rel, const VexecSteps *quals,
								 const VexecSteps *target, int ncols_in, int ncols_out,
								 double rows, VexecCost *cost);

/* reasons.c */
extern VexecAlt *vexec_alt_record(VexecPlanState *ps, const char *node, const char *target,
								  const void *root, Relids relids);
extern void vexec_alt_refuse(VexecPlanState *ps, VexecAlt *alt, const char *reason);
extern void vexec_alt_costed(VexecPlanState *ps, VexecAlt *alt, const VexecCost *cost,
							 const char *detail);
extern char *vexec_relids_names(PlannerInfo *root, Relids relids);
extern Node *vexec_reasons_node(VexecPlanState *ps);
extern void vexec_planning_mark(VexecPlanState *ps);
extern Node *vexec_summary_node(VexecPlanState *ps);

/* paths.c */
extern int	vexec_planner_extension_id(void);
extern VexecPlanState *vexec_plan_state(PlannerInfo *root);
extern const char *vexec_statement_gate(Query *parse, int cursorOptions);
extern Cost vexec_index_fetch_cost(PlannerInfo *root, RelOptInfo *rel, Bitmapset *attrs);
extern Cost vexec_branch_decode_cost(PlannerInfo *root, Path *scan, PathTarget *left, PathTarget *right);
extern Path *vexec_branch_scan(PlannerInfo *root, Path *path, PathTarget *branch);
extern bool vexec_late_scan_cost(PlannerInfo *root, Path *path, List *keys, VexecCost *cost,
								 Cost *fetch, double *threads);
extern int	vexec_scan_path_ordering(PlannerInfo *root, Path *path, int max, AttrNumber *attnums);

/* orca.c: ORCA's front end, through gp_orca's API */
extern void vexec_orca_install(void);

/* agg.c */
extern void vexec_consider_agg(PlannerInfo *root, RelOptInfo *input_rel,
							   RelOptInfo *output_rel, GroupPathExtraData *extra,
							   VexecPlanState *ps, const char *target_name);
extern const char *vexec_orca_agg_refusal(Agg *agg);
extern Plan *vexec_build_agg_from_agg(Agg *agg);
extern Agg *vexec_agg_describe(CustomScan *cscan);
extern Plan *vexec_build_repart(Plan *child, int nkeys, const AttrNumber *keycols,
								const Oid *eqops, const Oid *collations);
extern bool vexec_agg_path_ranks(Path *path);
extern bool vexec_agg_path_device(Path *path);
extern Path *vexec_agg_kept_device(VexecPlanState *ps, RelOptInfo *rel);

/* join.c */
extern bool vexec_is_vector_path(Path *path);
extern void vexec_consider_udf_window(PlannerInfo *, RelOptInfo *, VexecPlanState *);
extern void vexec_udf_window_finish(CustomScan *);
extern void vexec_stream_window_finish(CustomScan *scan);
extern Path *vexec_stream_window_path(PlannerInfo *root, WindowAggPath *wp, bool packed_only);
extern Path *vexec_text_window_sort(PlannerInfo *root, WindowAggPath *wp);
extern Path *vexec_packed_sort_path(PlannerInfo *root, Path *path);
extern void vexec_consider_spatial_count(PlannerInfo *root, RelOptInfo *input, RelOptInfo *output,
										 GroupPathExtraData *extra);
extern void vexec_consider_pair_count(PlannerInfo *root, RelOptInfo *input, RelOptInfo *output,
									 GroupPathExtraData *extra, VexecPlanState *ps);
extern void vexec_spatial_join_columns(RelOptInfo *rel, CustomScan *scan);
extern void vexec_consider_spatial(PlannerInfo *root, RelOptInfo *join, RelOptInfo *outer,
								   RelOptInfo *inner, JoinType type, JoinPathExtraData *extra,
								   VexecPlanState *ps);
extern void vexec_consider_interval(PlannerInfo *root, RelOptInfo *join, RelOptInfo *outer,
									RelOptInfo *inner, JoinType type, JoinPathExtraData *extra, VexecPlanState *ps);
extern List *vexec_hash_path_clauses(Path *path);
extern void vexec_consider_hashjoin(PlannerInfo *root, RelOptInfo *joinrel,
									RelOptInfo *outerrel, RelOptInfo *innerrel,
									JoinType jointype, JoinPathExtraData *extra,
									VexecPlanState *ps);
extern const char *vexec_orca_hashjoin_refusal(HashJoin *hj);
extern void vexec_asof_finish_plan(PlannerGlobal *glob, Query *parse, PlannedStmt *pstmt);
extern void vexec_adaptive_finish_plan(Query *parse, PlannedStmt *stmt);
extern void vexec_trajectory_finish_plan(PlannerGlobal *glob, Query *parse, PlannedStmt *pstmt);
extern void vexec_infer_temporal_index_qual(Query *parse, PlannerGlobal *glob);
extern Oid vexec_mobility_extension(void);
extern bool vexec_mobility_function(Oid fn, const char *name, const char *symbol);
extern void vexec_join_finish_plan(PlannedStmt *pstmt);
extern Plan *vexec_build_hashjoin_from_hashjoin(HashJoin *hj);

/* sort.c */
extern void vexec_foreign_finish_plan(PlannerGlobal *glob, Query *query,
									   PlannedStmt *stmt, VexecPlanState *ps);
extern Plan *vexec_foreign_input(PlannerInfo *root, Plan *child);
extern bool vexec_custom_batch_path(PlannerInfo *root, Path *path);
extern bool vexec_batch_probe_allowed(PlannerInfo *root);
extern bool vexec_expr_may_raise(Node *node);
extern int64 vexec_query_bound(PlannerInfo *root);
extern void vexec_consider_sort(PlannerInfo *root, RelOptInfo *input_rel,
								RelOptInfo *output_rel, VexecPlanState *ps,
								const char *target_name);
extern void vexec_sort_keep_scan(VexecPlanState *ps, Path *path, double unsampled_rows);
extern Path *vexec_sort_kept_scan(VexecPlanState *ps, RelOptInfo *rel, bool partial);
extern const char *vexec_orca_sort_refusal(Sort *sort);
extern Plan *vexec_build_sort_from_sort(Sort *sort);
extern Plan *vexec_unbuild_sort(CustomScan *cscan);
extern Sort *vexec_sort_describe(CustomScan *cscan);
extern void vexec_orca_limit_bound(Limit *limit);

/* ingest.c */
extern void vexec_consider_ingest(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte,
								  VexecPlanState *ps);
extern void vexec_consider_table(PlannerInfo *, RelOptInfo *, RangeTblEntry *, VexecPlanState *);
extern void vexec_consider_series(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte,
								 VexecPlanState *ps);
extern void vexec_share_filter_expressions(Query *query);

/* insert.c */
extern void vexec_consider_insert(PlannerInfo *root, RelOptInfo *final_rel,
								  VexecPlanState *ps);
extern void vexec_insert_finish_plan(PlannedStmt *pstmt);
extern bool vexec_on_coordinator(void);
extern int	vexec_max_plan_node_id(PlannedStmt *pstmt);
extern void vexec_number_insert_inputs(PlannedStmt *pstmt);
extern Plan *vexec_build_insert_from_modifytable(ModifyTable *mt, List *rtable,
												 const char **refusal,
												 List **relation_oids);
extern Plan *vexec_build_ingest_from_functionscan(FunctionScan *fs, List *rtable,
												  const char **refusal);

/* window.c */
extern void vexec_consider_windows(PlannerInfo *root, RelOptInfo *rel, VexecPlanState *ps);
extern Plan *vexec_build_window(VexecPlanState *ps, WindowAgg *window, List *rtable);

/* build.c */
extern double vexec_scan_unit_distinct(PlannerInfo *root, RelOptInfo *rel, AttrNumber attno);
extern bool vexec_is_scan_path(Path *path);
extern Path *vexec_scan_device_path(Path *scan, const VexecCost *cost, double rows);
extern bool vexec_is_device_scan_path(Path *path);
extern Path *vexec_scan_device_variant(PlannerInfo *root, Path *scan, Bitmapset *attrs, double rows,
										 int ncols_out, double width_out);
extern bool vexec_units_bytes(PlannerInfo *root, RelOptInfo *rel, Bitmapset *attrs, double *bytes,
							  double *per_byte);
extern void vexec_scan_path_set_answers(Path *path, double units, bool counts_only);
extern bool vexec_scan_path_counts_only(Path *path);
extern bool vexec_scan_path_answers(Path *path, double *units);
extern Path *vexec_scan_path(PlannerInfo *root, RelOptInfo *rel, Path *rowpath,
							 const VexecCost *cost, bool row_quals);
extern bool vexec_scan_path_row_output(Path *path);
extern Path *vexec_bitmapscan_path(PlannerInfo *root, RelOptInfo *rel, BitmapHeapPath *bp,
								   const VexecSteps *quals, const VexecSteps *target);
extern List *vexec_flat_quals(List *quals);
extern Plan *vexec_build_bitmapscan_from_bitmapscan(BitmapHeapScan *bhs);
extern Plan *vexec_build_scan_from_seqscan(SeqScan *seqscan);
extern Plan *vexec_build_result_from_result(Result *result);
extern Plan *vexec_build_append_from_append(Append *append);

/* explain.c */
extern bool vexec_explain_requested(void *es);

/* check.c */
extern int	vexec_check_plan(PlannedStmt *pstmt, int mode);

#endif							/* VEXEC_PLAN_H */
