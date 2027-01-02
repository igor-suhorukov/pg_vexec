/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VPQ_YEAR_H
#define VPQ_YEAR_H

#include "vexec_source.h"
#include "vexec_parquet.h"

typedef struct VpqYear VpqYear;

extern VpqYear *vpq_year_begin(VexecSourceYear *request, Relation rel, VpqFileEntry *file,
							  vpq_file *handle, int rg, int col, bool *skip);
extern void vpq_year_observe(VpqYear *year, const vpq_array *array, int64 offset, int n);
extern void vpq_year_read(VpqYear *year, MemoryContext cxt, VexecColumn *out, int pos, int n);
extern void vpq_year_finish(VpqYear *year);
#endif
