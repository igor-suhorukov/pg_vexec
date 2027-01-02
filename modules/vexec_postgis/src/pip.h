/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_POSTGIS_PIP_H
#define VEXEC_POSTGIS_PIP_H

#include "reader.h"

#define GS_PREPARED_LIMIT (1024 * 1024)

typedef struct GsPolygon GsPolygon;

/* Prepare bounded polygons with finite, closed XY rings. Z/M are ignored
 * by these planar predicates, as PostGIS's point-in-polygon path does. */
extern GsPolygon *gs_prepare_polygon(Datum literal, const GsInfo *info);
extern bool gs_point_xy(Datum value, const uint8 srid[3], double *x, double *y);
extern bool gs_point_inside(const GsPolygon *poly, double x, double y, bool *inside);

/* Additional bounds for proving disjoint line segments. */
typedef struct GsShell GsShell;
extern GsShell *gs_prepare_shell(Datum polygon);
extern GsShell *gs_index_shell(GsPolygon *poly, const GsInfo *box);
extern bool gs_line_intersects_shell(const GsShell *shell, Datum value, bool *answer);

typedef enum GsPointPredicate
{
	GS_PIP_INTERSECTS, GS_PIP_DISJOINT, GS_PIP_CONTAINS, GS_PIP_COVERS
} GsPointPredicate;

/* Point/MultiPoint and recursively point-only GeometryCollections. Empty
 * sets, nonfinite XY and mixed collections decline. Uncertain memberships
 * remain undecided unless another member proves the predicate's answer. */
extern bool gs_points_predicate(Datum value, const uint8 srid[3], const GsPolygon *poly,
								GsPointPredicate predicate, bool collections, bool *answer);

#endif
