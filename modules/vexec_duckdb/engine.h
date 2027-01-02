/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_DUCKDB_ENGINE_H
#define VEXEC_DUCKDB_ENGINE_H

#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define VD_VECTOR 2048
#define VD_GROUP (60 * VD_VECTOR)

typedef enum VDType
{
	VD_BOOL, VD_INT2, VD_INT4, VD_INT8, VD_FLOAT4, VD_FLOAT8,
	VD_DATE, VD_TIMESTAMP, VD_TIMESTAMPTZ, VD_TEXT, VD_BLOB,
	VD_GEOMETRY, VD_GEOGRAPHY, VD_NUMERIC, VD_JSONB
} VDType;

/* Fixed-width values or signed 32-bit offsets into bytes. Epochs are
 * PostgreSQL's on the C side. Both PostGIS types are written as EWKB.
 * Reads of VD_GEOMETRY return a VDGeometry array instead of offsets.
 * The validity bitmap may be absent. */
typedef struct VDColumn
{
	const void *data;
	const uint64_t *valid;
	const char *bytes;
	bool missing;
} VDColumn;

/* Borrowed from the reader's current flattened chunk. A nonzero SRID
 * must be restored on the native WKB. Fallback values are already EWKB. */
typedef struct VDGeometry
{
	const char *data;
	int32_t		length;
	int32_t		srid;
} VDGeometry;

typedef struct VDReader VDReader;
typedef struct VDWriter VDWriter;

typedef struct VDExtent
{
	double		box[4];			/* xmin, xmax, ymin, ymax */
	uint8_t		known;
} VDExtent;

/* A non-NULL return is an error owned by the engine. No PostgreSQL
 * callbacks or longjmps while C++ objects are on the stack. */
const char *vd_create(VDWriter **out, const char *path, int n, const VDType *types);
const char *vd_append(VDWriter *writer, int nrows, const VDColumn *columns);
const char *vd_finish(VDWriter *writer);
void vd_destroy(VDWriter *writer);
const char *vd_open(VDReader **out, const char *path, int64_t rows, int n,
					const int16_t *attnums, const VDType *types);
const char *vd_read(VDReader *reader, int64_t start, int nrows, VDColumn *out);
const char *vd_point(VDReader *reader, int64_t row, VDColumn *out);
const char *vd_extents(const char *path, int64_t rows, int16_t att, VDExtent *bounds);
void vd_close(VDReader *reader);
void vd_forget(const char *path);

#ifdef __cplusplus
}
#endif
#endif
