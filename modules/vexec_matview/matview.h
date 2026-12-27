/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VEXEC_MATVIEW_H
#define VEXEC_MATVIEW_H

#include "nodes/parsenodes.h"
#include "utils/rel.h"

extern Oid	vexec_matview_source(Query *q);
extern Query *vexec_matview_definition(Relation mv);
extern Query *vexec_matview_rewrite(Query *q, Relation mv);
extern List *vexec_matview_candidates(Oid source, Oid only_mv, Snapshot snapshot);

#endif
