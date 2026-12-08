/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VEXEC_POSTGIS_DECODED_H
#define VEXEC_POSTGIS_DECODED_H
#include "vexec_kernels.h"
#include "reader.h"
extern const VexecDecodedOps gs_decoded_ops;
extern VexecDecodedPairs gs_count_pairs(const VexecKernelDecl *decl);
extern bool gs_nd_test(const GsInfo *a, const GsInfo *b, int op, bool *result);
extern Datum gs_nd_overlaps(PG_FUNCTION_ARGS);
extern Datum gs_nd_contains(PG_FUNCTION_ARGS);
extern Datum gs_nd_within(PG_FUNCTION_ARGS);
extern Datum gs_nd_same(PG_FUNCTION_ARGS);
#endif
