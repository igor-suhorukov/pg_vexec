/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VEXEC_CLUSTER_H
#define VEXEC_CLUSTER_H

#include "funcapi.h"

typedef struct Source
{
	Oid			relid;
	char	   *qualified;
	const char *id;
	const char *embedding;
	char	   *sql;
} Source;

typedef void (*VisitPoint) (void *state, int64 id, int dim, const double *point);

extern Source vector_source(Oid relid, const char *id, const char *embedding);
extern void scan_vectors(const Source *source, bool ordered, VisitPoint visit, void *state);

typedef struct Dataset
{
	int			rows;
	int			capacity;
	int			dim;
	int64	   *ids;
	float	   *points32;
	double	   *points64;
} Dataset;

extern Dataset load_vectors(const Source *source, bool single_precision);

#endif
