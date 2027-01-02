/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * Common checks for PostGIS predicates on planar storage bounds.
 * Inputs are PostgreSQL expressions and declared column types. Callers
 * keep the exact predicate and skip only provably disjoint data.
 */
#ifndef VEXEC_GEO_BOUNDS_H
#define VEXEC_GEO_BOUNDS_H

#include <float.h>
#include <math.h>

#include "access/detoast.h"
#include "access/htup_details.h"
#include "catalog/dependency.h"
#include "catalog/pg_language_d.h"
#include "catalog/pg_proc.h"
#include "commands/extension.h"
#include "parser/parse_func.h"
#include "port/pg_bswap.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"

/* PostGIS's function of a name and argument types, InvalidOid where it has none */
static inline Oid
vexec_geo_postgis_function(const char *name, int nargs, const Oid *argtypes)
{
	Oid			ext = get_extension_oid("postgis", true);
	char	   *nspname;
	Oid			f;

	if (!OidIsValid(ext))
		return InvalidOid;
	nspname = get_namespace_name(get_extension_schema(ext));
	if (nspname == NULL)
		return InvalidOid;
	f = LookupFuncName(list_make2(makeString(nspname), makeString(pstrdup(name))), nargs, argtypes, true);
	if (!OidIsValid(f) || getExtensionOfObject(ProcedureRelationId, f) != ext)
		return InvalidOid;
	return f;
}

/* The SRID of a PostGIS typmod, postgis_typmod_srid()'s: 0 none */
static inline int32
vexec_geo_typmod_srid(int32 typmod)
{
	Oid			argtype = INT4OID;
	Oid			f;

	if (typmod < 0)
		return 0;
	f = vexec_geo_postgis_function("postgis_typmod_srid", 1, &argtype);
	if (!OidIsValid(f))
		return 0;
	return DatumGetInt32(OidFunctionCall1(f, Int32GetDatum(typmod)));
}

/* A planar intersection whose SQL operands have the same known SRID. */
static inline bool
vexec_geo_intersects_literal(Oid funcid, Oid typid, int32 typmod, Datum literal)
{
	Oid types[2] = {typid, typid};
	Oid get_srid;
	int32 srid;

	if (typmod < 0 || funcid != vexec_geo_postgis_function("st_intersects", 2, types))
		return false;
	srid = vexec_geo_typmod_srid(typmod);
	get_srid = vexec_geo_postgis_function("st_srid", 1, types);
	return srid > 0 && OidIsValid(get_srid) &&
		DatumGetInt32(OidFunctionCall1(get_srid, literal)) == srid;
}

static inline double
vexec_geo_wkb_ordinate(const char *p)
{
	uint64 bits;
	double value;

	memcpy(&bits, p, sizeof(bits));
#ifdef WORDS_BIGENDIAN
	bits = pg_bswap64(bits);
#endif
	memcpy(&value, &bits, sizeof(value));
	return value;
}

/* Only XY points and closed, axis-aligned rectangles. These fit the
 * small-geometry path in PostGIS's point distance implementation. */
static inline bool
vexec_geo_small_distance_literal(Oid geomtype, Datum geom, double box[4])
{
	Oid types[] = {geomtype, TEXTOID};
	Oid binary = vexec_geo_postgis_function("st_asbinary", 2, types);
	bytea *encoded;
	const char *wkb;
	int length;
	double xy[5][2];
	bool rectangle;
	bool vertical = false;

	if (!OidIsValid(binary) || toast_raw_datum_size(geom) > 1024)
		return false;
	encoded = DatumGetByteaPP(OidFunctionCall2(binary, geom, CStringGetTextDatum("NDR")));
	wkb = VARDATA_ANY(encoded);
	length = VARSIZE_ANY_EXHDR(encoded);
	/* WKB byte order, type, ring count and point count, in little endian. */
	rectangle = length == 93 && memcmp(wkb, "\001\003\000\000\000\001\000\000\000\005\000\000\000", 13) == 0;
	if (!rectangle && (length != 21 || memcmp(wkb, "\001\001\000\000\000", 5) != 0))
		return false;
	wkb += rectangle ? 13 : 5;
	for (int i = 0; i < (rectangle ? 5 : 1); i++)
	{
		xy[i][0] = vexec_geo_wkb_ordinate(wkb + 16 * i);
		xy[i][1] = vexec_geo_wkb_ordinate(wkb + 16 * i + 8);
		if (!(fabs(xy[i][0]) < FLT_MAX && fabs(xy[i][1]) < FLT_MAX))
			return false;
	}
	box[0] = box[1] = xy[0][0];
	box[2] = box[3] = xy[0][1];
	if (!rectangle)
		return true;
	if (xy[4][0] != xy[0][0] || xy[4][1] != xy[0][1])
		return false;
	for (int i = 0; i < 4; i++)
	{
		bool same_x = xy[i][0] == xy[i + 1][0];
		bool same_y = xy[i][1] == xy[i + 1][1];

		if (same_x == same_y || (i > 0 && vertical == same_x))
			return false;
		vertical = same_x;
		box[0] = Min(box[0], xy[i][0]);
		box[1] = Max(box[1], xy[i][0]);
		box[2] = Min(box[2], xy[i][1]);
		box[3] = Max(box[3], xy[i][1]);
	}
	return box[1] - box[0] >= sqrt(DBL_MIN) && box[3] - box[2] >= sqrt(DBL_MIN);
}

static inline bool
vexec_geo_dwithin_box(Oid funcid, Oid typid, int32 typmod, Datum literal, double radius, double box[4])
{
	Oid types[] = {typid, typid, FLOAT8OID};
	Oid get_srid;
	int32 srid;
	HeapTuple tuple;
	Form_pg_proc proc;
	bool native;
	double scale;
	double expand;

	/* PostGIS typmods encode the geometry type above the Z and M flags. */
	if (typmod < 0 || (typmod & 255) != (1 << 2) ||
		!(radius >= 0 && radius < FLT_MAX) ||
		funcid != vexec_geo_postgis_function("st_dwithin", 3, types))
		return false;
	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcid));
	if (!HeapTupleIsValid(tuple))
		return false;
	proc = (Form_pg_proc) GETSTRUCT(tuple);
	native = proc->prolang == ClanguageId && proc->proisstrict &&
		strcmp(TextDatumGetCString(SysCacheGetAttrNotNull(PROCOID, tuple, Anum_pg_proc_prosrc)),
			   "LWGEOM_dwithin") == 0;
	ReleaseSysCache(tuple);
	if (!native)
		return false;
	srid = vexec_geo_typmod_srid(typmod);
	get_srid = vexec_geo_postgis_function("st_srid", 1, types);
	if (srid <= 0 || !OidIsValid(get_srid) ||
		DatumGetInt32(OidFunctionCall1(get_srid, literal)) != srid ||
		!vexec_geo_small_distance_literal(typid, literal, box))
		return false;

	/* Leave room for the native distance calculation's rounding, including
	 * underflow when it squares the differences near zero. */
	scale = Max(Max(fabs(box[0]), fabs(box[1])), Max(fabs(box[2]), fabs(box[3])));
	expand = nextafter(radius + Max(Max(scale, radius) * 8 * DBL_EPSILON, sqrt(DBL_MIN)), INFINITY);
	for (int i = 0; i < 4; i += 2)
	{
		box[i] = nextafter(box[i] - expand, -INFINITY);
		box[i + 1] = nextafter(box[i + 1] + expand, INFINITY);
	}
	return true;
}

/*
 * A constant geometry's bounds, as box3d() and ST_XMin() and the others make
 * them: false for an empty one, which has none
 */
static inline bool
vexec_geo_const_box(Datum geom, Oid geomtype, double box[4])
{
	static const char *const names[4] = {"st_xmin", "st_xmax", "st_ymin", "st_ymax"};
	Oid			to_box = vexec_geo_postgis_function("box3d", 1, &geomtype);
	Oid			boxtype;
	FmgrInfo	flinfo;
	Datum		b;
	LOCAL_FCINFO(fcinfo, 1);

	if (!OidIsValid(to_box))
		return false;
	fmgr_info(to_box, &flinfo);
	InitFunctionCallInfoData(*fcinfo, &flinfo, 1, InvalidOid, NULL, NULL);
	fcinfo->args[0].value = geom;
	fcinfo->args[0].isnull = false;
	b = FunctionCallInvoke(fcinfo);
	if (fcinfo->isnull)
		return false;
	boxtype = get_func_rettype(to_box);
	for (int i = 0; i < 4; i++)
	{
		Oid			f = vexec_geo_postgis_function(names[i], 1, &boxtype);

		if (!OidIsValid(f))
			return false;
		box[i] = DatumGetFloat8(OidFunctionCall1(f, b));
	}
	return isfinite(box[0]) && isfinite(box[1]) && isfinite(box[2]) && isfinite(box[3]) &&
		box[0] <= box[1] && box[2] <= box[3];
}

/* A double as the float PostGIS's bounding boxes round it to: next_float_down(), next_float_up() (lwgeom_api.c) */
static inline double
vexec_geo_float_down(double d)
{
	float		f;

	if (d > (double) FLT_MAX)
		return FLT_MAX;
	if (d <= (double) -FLT_MAX)
		return -FLT_MAX;
	f = (float) d;
	if ((double) f <= d)
		return f;
	return nextafterf(f, -FLT_MAX);
}

static inline double
vexec_geo_float_up(double d)
{
	float		f;

	if (d >= (double) FLT_MAX)
		return FLT_MAX;
	if (d < (double) -FLT_MAX)
		return -FLT_MAX;
	f = (float) d;
	if ((double) f >= d)
		return f;
	return nextafterf(f, FLT_MAX);
}

/*
 * Whether two bounds -- xmin, xmax, ymin, ymax -- overlap as && takes them:
 * each rounded outward to floats, as PostGIS's boxes of values within them
 * are, box2df_overlaps()'s test
 */
static inline bool
vexec_geo_boxes_overlap(const double a[4], const double b[4])
{
	return !(vexec_geo_float_down(a[0]) > vexec_geo_float_up(b[1]) || vexec_geo_float_down(b[0]) > vexec_geo_float_up(a[1]) ||
			 vexec_geo_float_down(a[2]) > vexec_geo_float_up(b[3]) || vexec_geo_float_down(b[2]) > vexec_geo_float_up(a[3]));
}

#endif
