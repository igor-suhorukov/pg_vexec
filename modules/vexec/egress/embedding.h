/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_EGRESS_EMBEDDING_H
#define VEXEC_EGRESS_EMBEDDING_H

#include "batch/arrow_abi.h"
#include "batch/batch.h"

typedef struct VexecEmbedding VexecEmbedding;

/* The descriptor lives with the result schema. Its buffers live for one batch. */
extern VexecEmbedding *vexec_embedding_type(VexecType *type, char *format, Size size,
											const char **extension, const char **metadata);
extern int vexec_embedding_max_bytes(VexecEmbedding *e);
extern void vexec_embedding_schema(VexecEmbedding *e, struct ArrowSchema *s);
extern void vexec_embedding_begin(VexecEmbedding *e, int room);
extern int64 vexec_embedding_append(VexecEmbedding *e, int row, Datum d, bool isnull);
extern void vexec_embedding_array(VexecEmbedding *e, struct ArrowArray *a);

#endif
