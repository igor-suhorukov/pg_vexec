/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VEXEC_POSTGIS_PIP_H
#define VEXEC_POSTGIS_PIP_H

#include "reader.h"

#define GS_PREPARED_LIMIT (1024 * 1024)

typedef struct GsPolygon GsPolygon;

/* Prepare bounded, planar 2-D polygons with finite, closed rings. */
extern GsPolygon *gs_prepare_polygon(Datum literal, const GsInfo *info);
extern bool gs_point_xy(Datum value, const uint8 srid[3], double *x, double *y);
extern bool gs_point_inside(const GsPolygon *poly, double x, double y, bool *inside);

#endif
