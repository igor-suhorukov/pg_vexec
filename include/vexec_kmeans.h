/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_KMEANS_H
#define VEXEC_KMEANS_H

#include "fmgr.h"
#include "utils/array.h"

/*
 * Optional, backend-local transport for vexec_cluster. Plan once per fit,
 * under the caller's privileges, and keep the same disjoint input for all
 * passes. The dispatcher must consume all replies before returning. Its
 * allocations and the borrowed centers expire at the end of each pass.
 */
typedef struct VexecKmeansPass
{
	const char *phase;			/* seed, update, assign, points */
	ArrayType  *centers;		/* empty or [k,dimensions] float8 */
	const char *backend;
	const char *device;
	const char *precision;
	bool		coopmat;
	/* One kmeans_step row, in SQL order, per synchronous call. */
	void		(*receive) (void *state, const Datum *values, const bool *nulls);
	void	   *state;
} VexecKmeansPass;

/* A diagonal (split = 0) or bipartite block of the reachability graph.
 * Arrays are in task order. The phase selects the worker output.
 * Dispatch fills replies in the caller's context, in request order. */
typedef struct VexecHdbscanBlock
{
	ArrayType  *vertices;		/* dense global int4 indices */
	/* Read at most chunk_rows points by global index, as a float4
	 * matrix in the current scratch context. Consume before reset. */
	int			chunk_rows;
	ArrayType  *(*read_points) (void *state, const int *ids, int rows);
	void	   *state;
	ArrayType  *core;			/* float4 [rows] or empty */
	int			split;
	const char *phase;			/* neighbors, farthest, tree, local */
	const char *options[9];		/* text parameters, in _hdbscan_block order */
	ArrayType  *edges;			/* global endpoints or local labels */
	ArrayType  *weights;		/* distances, weights or probabilities */
	int64		evaluations;
} VexecHdbscanBlock;

/* Independent whole-cell jobs. The provider calls prepare and finish
 * once per index, in the selected worker's per-job memory context. It
 * must finish all jobs before returning. Completion order is arbitrary. */
typedef struct VexecHdbscanQueue
{
	int			count;
	int			max_workers;	/* 0 selects as many as useful */
	int			nnames;			/* 0 allows automatic discovery */
	const char **names;
	void	   *state;
	void		(*prepare) (void *state, int index, VexecHdbscanBlock *job);
	void		(*finish) (void *state, int index, VexecHdbscanBlock *job,
						   const char *worker);
} VexecHdbscanQueue;

typedef struct VexecKmeansProvider
{
	void	   *(*plan) (Oid relation, const char *id, const char *embedding,
						   const char *embedding_cast, int *owners);
	void		(*dispatch) (void *plan, const VexecKmeansPass *pass);
	void		(*blocks) (void *plan, int count, VexecHdbscanBlock *blocks);
	void		(*local) (void *plan, const VexecHdbscanQueue *queue);
} VexecKmeansProvider;

static inline const VexecKmeansProvider **
vexec_kmeans_slot(void)
{
	return (const VexecKmeansProvider **) find_rendezvous_variable("vexec/kmeans_v4");
}

#endif
