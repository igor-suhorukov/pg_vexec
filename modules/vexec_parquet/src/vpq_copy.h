/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VPQ_COPY_H
#define VPQ_COPY_H

#include "tcop/utility.h"
#include "vexec_parquet.h"

typedef struct VpqCopyOptions
{
	VpqOptions	table;
	const char *partition;
	int64		group_bytes;
	int64		file_bytes;
	bool		dictionary;
	List	   *bloom;
} VpqCopyOptions;

extern void vpq_check_codec(const char *value);
extern ResTarget *vpq_column_target(const char *name);
extern bool vpq_handles_copy(const CopyStmt *stmt);
extern void vpq_copy(PlannedStmt *pstmt, const char *sql, QueryEnvironment *env, QueryCompletion *qc);

typedef struct WriteBuffer WriteBuffer;
extern WriteBuffer *vpq_export_begin(TupleDesc desc, VpqCopyOptions *opts);
extern void vpq_export_row(WriteBuffer *b, TupleTableSlot *slot);
extern void vpq_export_end(WriteBuffer *b);
extern void vpq_copy_send(vpq_writer *writer);

#endif
