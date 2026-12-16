/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VEXEC_CLUSTER_KMEANS_H
#define VEXEC_CLUSTER_KMEANS_H

#include "cluster.h"

typedef enum Phase
{
	SEED,
	UPDATE,
	ASSIGN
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
	bool		legacy;
	int			k;				/* number of centers available so far */
	int			dim;
	double	   *centers;
	/* SEED returns one candidate, UPDATE returns k sums and counts. */
	double	   *seed;
	int64		seed_id;
	double		seed_distance;
	double	   *sums;
	int64	   *counts;
	/* Only the last pass emits assignments. */
	ReturnSetInfo *rs;
	int			segment;		/* -1 for local or coordinator */
} Step;

extern void kmeans_options(Step *step, text *backend, text *device, text *precision);
extern void scan_step(const Source *source, Step *step);
extern void visit_point(void *state, int64 id, int dim, const double *point);
extern void consider_seed(Step *step, int64 id, int dim, const double *point, double distance);
extern void add_partial(Step *step, int cluster, int64 count, const double *point);
extern void emit_assignment(Step *step, int64 id, int cluster, double distance);
extern void check_distribution(Oid relid);
extern void dispatch_step(const Source *source, Step *step);

#endif
