/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_CLUSTER_KMEANS_H
#define VEXEC_CLUSTER_KMEANS_H

#include "cluster.h"
#include "vexec_kmeans.h"

typedef enum Phase
{
	SEED,
	UPDATE,
	ASSIGN,
	POINTS
} Phase;

typedef struct Step
{
	Phase		phase;
	bool		fp64;
	VxcBackend	backend;
	const char *device;
	bool		traced;
	bool		coopmat;
	bool		reuse_input;
	bool		worker;
	bool		keyed;
	const VexecKmeansProvider *provider;
	void	   *plan;
	int			owners;
	void		(*point) (void *, int32, int64, int, int, const double *);
	void	   *state;
	int			k;				/* number of centers available so far */
	int			dim;
	double	   *centers;
	/* SEED returns one candidate, UPDATE returns k sums and counts. */
	double	   *seed;
	int64		seed_id;
	int32		seed_partition;
	double		seed_distance;
	double	   *sums;
	int64	   *counts;
	/* Only the last pass emits assignments. */
	ReturnSetInfo *rs;
} Step;

extern ArrayType *pack_points(const double *points, int rows, int dim, int ndims);
extern void plan_distributed(Step *step, const Source *source);
extern void fit_kmeans(Step *fit, const Dataset *local, int k, int iterations, double tolerance);
extern void kmeans_options(Step *step, text *backend, text *device, text *precision);
extern void scan_step(const Source *source, Step *step);
extern void consider_seed(Step *step, int32 partition, int64 id, int dim, const double *point, double distance);
extern void add_partial(Step *step, int cluster, int64 count, const double *point);
extern void emit_assignment(Step *step, int32 partition, int64 id, int cluster, double distance);
extern void dispatch_step(Step *step);

#endif
