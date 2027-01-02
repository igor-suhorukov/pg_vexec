/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_MATVIEW_H
#define VEXEC_MATVIEW_H

#include "nodes/parsenodes.h"
#include "utils/rel.h"
#include "nodes/plannodes.h"
#include "utils/tuplestore.h"
#include "vexec_matview_destination.h"

extern const VexecMatviewDestination *vexec_matview_destination(Relation rel);

typedef struct ChangedKeys
{
	int64	   *values;
	int64	   *ends;			/* optional inclusive interval ends */
	int			count;
	bool		has_null;
	Oid			watch;			/* local change log, if available */
} ChangedKeys;

extern Tuplestorestate *vexec_matview_delta(Relation view, PlannedStmt *plan, const char *sql);
extern AttrNumber vexec_matview_range_key(Query *query, Oid source, const char *key,
										 AttrNumber *output);
extern bool vexec_matview_destination_current(Relation view, Snapshot snapshot);
extern void vexec_matview_record_destination(Relation view, const VexecMatviewDestination *d, int skipped);
extern int64 vexec_matview_refresh_target(Oid id, bool concurrent);
extern int64 vexec_matview_apply(Oid mv, bool immediate);
extern int64 vexec_matview_rebuild(Relation view, Query *query);
extern int64 vexec_matview_replace_rows(Query *query, Relation base, Relation view,
										AttrNumber key, AttrNumber output, ChangedKeys *keys);
extern List *vexec_matview_sources(Query *q);
extern Query *vexec_matview_definition(Relation mv);
extern Query *vexec_matview_rewrite(Query *q, Relation mv);
/* Each split is stored as ordinary nodes so cached plans own their keys. */
typedef struct ViewScope
{
	List	   *filters;
	List	   *splits;
	bool		collect;
} ViewScope;

extern List *vexec_matview_candidates(List *sources, Oid only_mv, Snapshot snapshot, ViewScope *scope);
extern Query *vexec_matview_split(Query *rw, Relation view, Oid source, List *split);
extern Expr *vexec_matview_predicate(Relation base, AttrNumber att, ChangedKeys *keys);

/* Kinds of records in the transactional change log. */
#define MV_STATEMENT 0
#define MV_KEY 1
#define MV_TRUNCATE 2
#define MV_COMPLETE 3

#define MV_REGISTRY_COLS 18
#define MV_CHANGE_COLS 11

typedef struct AggregateColumns
{
	AttrNumber measure;
	AttrNumber rows;
	AttrNumber count;
	AttrNumber sum;
	AttrNumber average;
	AttrNumber minimum;
	AttrNumber maximum;
	AttrNumber distinct_count;
} AggregateColumns;

extern bool vexec_matview_aggregate_columns(Query *query, AttrNumber key, AggregateColumns *cols);
extern char *vexec_matview_transition_sql(const char *key, const char *measure, bool distinct,
										 bool old_rows, bool new_rows);
extern Tuplestorestate *vexec_matview_merge(Query *query, Relation base, Relation view,
										   AttrNumber key, AttrNumber output, Oid watch);

extern bool vexec_matview_managed_storage(Relation rel);
extern bool vexec_matview_supported_source(Relation rel);
extern int64 vexec_matview_key(Datum value, Oid type);
extern AttrNumber vexec_matview_key_column(Query *query, Oid source, const char *key,
										  AttrNumber *output);
extern void vexec_matview_init_providers(void);
extern bool vexec_matview_checking;
extern Oid vexec_matview_catalog(const char *name);
extern List *vexec_matview_external_candidates(Relation base, Oid only_mv, Snapshot snapshot);
extern bool vexec_matview_external_remove(Oid mv);
#endif
