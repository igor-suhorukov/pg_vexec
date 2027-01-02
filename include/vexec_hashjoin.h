/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_HASHJOIN_H
#define VEXEC_HASHJOIN_H

#include "fmgr.h"
#include "nodes/nodes.h"

/* Costing only. A remote planner still chooses and validates its own
 * paths. Use local OIDs and the collation of the actual worker clause.
 * The caller prices placement, extra quals, conversion and spill I/O. */
#define VEXEC_HASHJOIN_COST_API 1

typedef struct VexecHashKey
{
	Oid			opno;
	Oid			collation;
} VexecHashKey;

typedef struct VexecHashRates
{
	Cost		setup;			/* once per join */
	Cost		hash;			/* all keys, once per input row */
	Cost		tuple;			/* once per build row and per result row */
	int			kernels;
} VexecHashRates;

typedef struct VexecHashModel
{
	uint32		size;
	bool		(*rates) (JoinType type, int nkeys, const VexecHashKey *keys, VexecHashRates *rates);
	double		(*build_bytes) (double rows, int width, int ncols, int nkeys);
} VexecHashModel;

static inline const VexecHashModel **
vexec_hash_model_slot(void)
{
	return (const VexecHashModel **) find_rendezvous_variable("vexec/hashjoin_cost_v1");
}

static inline const VexecHashModel *
vexec_hash_model(void)
{
	const VexecHashModel *model = *vexec_hash_model_slot();

	return model && model->size >= sizeof(*model) && model->rates && model->build_bytes ? model : NULL;
}
#endif
