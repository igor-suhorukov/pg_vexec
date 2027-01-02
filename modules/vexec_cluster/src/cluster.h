/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_CLUSTER_H
#define VEXEC_CLUSTER_H

#include "funcapi.h"
#include "hdbscan.h"

typedef struct Source
{
	Oid			relid;
	char	   *qualified;
	const char *id;
	const char *embedding;
	char	   *sql;
	const char *cast;
	const char *cursor;
	bool		null_id_is_noise;
} Source;

typedef void (*VisitPoint) (void *state, int32 partition, int64 id, int dim, const double *point);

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
	MemoryContext matrix;		/* tracked table input, replaced on growth */
} Dataset;

extern Dataset load_vectors(const Source *source, bool single_precision);

extern void hdbscan_point(float *dst, const double *point, int dim);
extern void append_point(void *state, int32 partition, int64 id, int dim, const double *point);
extern const char *embedding_cast(Oid type);
extern const char *device_selector(text *value);
extern VxcBackend parse_backend(text *value);
extern VxcOptions vxc_options(Datum *args);
extern void fit_vectors(const Dataset *data, const VxcOptions *opts,
						int64_t *labels, float *probabilities, char *medoids, double *validity);

#endif
