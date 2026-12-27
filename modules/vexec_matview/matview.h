/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VEXEC_MATVIEW_H
#define VEXEC_MATVIEW_H

#include "nodes/parsenodes.h"
#include "utils/rel.h"

typedef struct ChangedKeys
{
	int64	   *values;
	int			count;
	bool		has_null;
} ChangedKeys;

extern int64 vexec_matview_replace_rows(Query *query, Relation base, Relation view,
										AttrNumber key, AttrNumber output, ChangedKeys *keys);
extern List *vexec_matview_sources(Query *q);
extern Query *vexec_matview_definition(Relation mv);
extern Query *vexec_matview_rewrite(Query *q, Relation mv);
extern List *vexec_matview_candidates(List *sources, Oid only_mv, Snapshot snapshot);

/* Kinds of records in the transactional change log. */
#define MV_STATEMENT 0
#define MV_KEY 1
#define MV_TRUNCATE 2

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
