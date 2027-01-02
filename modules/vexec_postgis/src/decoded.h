/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_POSTGIS_DECODED_H
#define VEXEC_POSTGIS_DECODED_H
#include "vexec_kernels.h"
#include "reader.h"
typedef enum GsOp
{
	UNKNOWN, OVERLAP, SAME, CONTAINS, WITHIN, LEFT, OVERLEFT, BELOW,
	OVERBELOW, OVERRIGHT, RIGHT, OVERABOVE, ABOVE, SRID, X, Y,
	ND_OVERLAP, ND_CONTAINS, ND_WITHIN, ND_SAME,
	INTERSECTS, TOUCHES, OVERLAPS, CROSSES, DISJOINT,
	ST_CONTAINS, CONTAINSPROPERLY, COVERS, ST_WITHIN, COVEREDBY, EQUALS
} GsOp;

extern GsOp gs_operation(const VexecKernelDecl *decl);
extern const VexecDecodedBatchOps gs_decoded_batch_ops;
extern const VexecDecodedOps gs_decoded_ops;
extern const VexecDecodedOps gs_box3d_ops;
extern const VexecDecodedOps gs_metrics_ops;
extern const VexecDecodedOps gs_length_ops;
extern Datum gs_length_prefilter(PG_FUNCTION_ARGS);
extern const VexecDecodedFieldOps gs_metrics_fields;
extern Datum gs_metrics_safe(PG_FUNCTION_ARGS);
extern const VexecDecodedOps *gs_decoded_for(const VexecKernelDecl *decl);
extern VexecDecodedPairs gs_box3d_pairs(const VexecKernelDecl *decl);
extern bool gs_box3d_safe(const VexecKernelDecl *decl, const void *value);
extern Datum gs_box3d_overlap(PG_FUNCTION_ARGS);
extern Datum gs_box3d_contains(PG_FUNCTION_ARGS);
extern Datum gs_box3d_within(PG_FUNCTION_ARGS);
extern Datum gs_box3d_same(PG_FUNCTION_ARGS);
extern const VexecSetProjection gs_point_dump;
extern VexecDecodedPairs gs_count_pairs(const VexecKernelDecl *decl);
extern bool gs_nd_test(const GsInfo *a, const GsInfo *b, int op, bool *result);
extern Datum gs_nd_overlaps(PG_FUNCTION_ARGS);
extern Datum gs_nd_contains(PG_FUNCTION_ARGS);
extern Datum gs_nd_within(PG_FUNCTION_ARGS);
extern Datum gs_nd_same(PG_FUNCTION_ARGS);
#endif
