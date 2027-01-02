/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * vexec_postgis.c
 *	  vexec's kernel pack for PostGIS (pg_vector_executor.md §3.17, VK).
 *
 * It declares, of PostGIS 3.7.0's geometry functions, read in its code
 * (postgis/gserialized_gist_2d.c, postgis/lwgeom_ogc.c,
 * postgis/lwgeom_geos_predicates.c, and the liblwgeom functions they call):
 *
 *	never raises	&& and the other eleven 2-D box operators -- their
 *					functions geometry_overlaps, _same, _contains, _within,
 *					_left, _overleft, _below, _overbelow, _overright,
 *					_right, _overabove and _above -- which compare two boxes
 *					taken by gserialized_datum_get_box2df_p(): the cached
 *					one, read from a slice of a toasted value; or one
 *					computed from the coordinates, by liblwgeom functions
 *					whose errors are a malformed value's, which PostGIS
 *					never stores; or an empty box for an empty geometry.
 *					And ST_SRID(geometry), which reads the header alone.
 *	check			ST_X and ST_Y, which raise on a geometry that is not a
 *					point and give NULL for an empty point: their check is
 *					that the value is a point, by the pack's reader.
 *	prefilter		ST_Intersects, ST_Touches, ST_Overlaps, ST_Crosses,
 *					ST_Disjoint, ST_Contains, ST_ContainsProperly,
 *					ST_Covers, ST_Within, ST_CoveredBy and ST_Equals, which
 *					each raise on geometries of different SRIDs, answer for
 *					an empty one, and then short-circuit on their two boxes
 *					before GEOS is called.  The scalar prefilter gives those
 *					answers alone, and reports every other row undecided --
 *					different SRIDs, so that PostGIS raises its error; an
 *					empty geometry; boxes that do not decide; and a value
 *					its reader does not know -- which vexec then sends to
 *					PostGIS's own function.
 *
 *	  The short-circuits, as PostGIS 3.7.0 has them:
 *
 *	  | ST_Intersects, _Touches, _Overlaps, _Crosses | boxes do not overlap | false |
 *	  | ST_Disjoint                                  | boxes do not overlap | true  |
 *	  | ST_Contains, _ContainsProperly, _Covers      | 2nd box not in 1st   | false |
 *	  | ST_Within, _CoveredBy                        | 1st box not in 2nd   | false |
 *	  | ST_Equals                                    | boxes differ (below) | false |
 *
 *	  ST_Equals compares its boxes through gbox_same_2d_float(), whose
 *	  minimums' tests compare one box's value with itself (liblwgeom/gbox.c:
 *	  195-203): only the maximums decide, and the prefilter compares only
 *	  them, so as to give the answers PostGIS gives and no other.
 *
 * The boxes are what the predicates' gserialized_get_gbox_p() gives, from
 * the reader (reader.c): floats, cached or rounded outward.  Every answer
 * outside a prefilter's is the function's own, called through fmgr: by vexec
 * for the box operators, ST_SRID, and ST_X and ST_Y where the check passes;
 * by PostgreSQL's evaluator for the rows the prefilters leave undecided.
 *
 * For a polygon literal, the prepared prefilter also tests finite XY
 * coordinates of points and multipoints, ignoring optional Z/M ordinates,
 * using the edge index in pip.c. In 3.7.0 it also handles point-only
 * collections, as that version's native PIP path does. ST_Intersects
 * can reuse the index for XY lines when the polygon is a simple shell.
 * Ambiguous rows use the original predicate in the ordered evaluator.
 *
 * The serialized geometry format, the declared functions and their box
 * short-circuits on PostgreSQL 19 are the same in 3.7.0rc2 and 3.7.0.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <float.h>
#include <math.h>
#include "access/detoast.h"
#include "access/htup_details.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_language_d.h"
#include "catalog/pg_type.h"
#include "catalog/dependency.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_extension.h"
#include "parser/parse_func.h"
#include "utils/acl.h"
#include "utils/lsyscache.h"
#include "commands/extension.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/miscnodes.h"
#include "nodes/nodeFuncs.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/tuplestore.h"
#include "utils/syscache.h"

#include "vexec_kernels.h"

#include "reader.h"
#include "decoded.h"
#include "pip.h"

PG_MODULE_MAGIC_EXT(
					.name = "vexec_postgis",
					.version = "1.0"
);

PG_FUNCTION_INFO_V1(vexec_postgis_is_point);
PG_FUNCTION_INFO_V1(vexec_postgis_prefilter);
PG_FUNCTION_INFO_V1(vexec_postgis_reader);
PG_FUNCTION_INFO_V1(vexec_postgis_declarations);

/* ---- the boxes' tests, PostGIS's short-circuits ---- */

static bool
boxes_overlap(const GsInfo *a, const GsInfo *b)
{
	return !(a->xmax < b->xmin || a->ymax < b->ymin || a->xmin > b->xmax || a->ymin > b->ymax);
}

/* inner's box within outer's */
static bool
box_inside(const GsInfo *inner, const GsInfo *outer)
{
	return !(inner->xmin < outer->xmin || inner->xmax > outer->xmax ||
			 inner->ymin < outer->ymin || inner->ymax > outer->ymax);
}

/* ST_Equals's comparison, which only the maximums decide (above) */
static bool
boxes_same(const GsInfo *a, const GsInfo *b)
{
	return a->xmax == b->xmax && a->ymax == b->ymax;
}

typedef enum Shortcut
{
	SC_NO_OVERLAP_FALSE,		/* intersects, touches, overlaps, crosses */
	SC_NO_OVERLAP_TRUE,			/* disjoint */
	SC_CONTAINS,				/* contains, containsproperly, covers */
	SC_WITHIN,					/* within, coveredby */
	SC_EQUALS
} Shortcut;

/*
 * A predicate's answer where its boxes decide it; undecided, by a soft
 * error, everywhere else.
 */
static Datum
prefilter(FunctionCallInfo fcinfo, Shortcut sc)
{
	GsInfo		a;
	GsInfo		b;

	gs_read(PG_GETARG_DATUM(0), &a);
	gs_read(PG_GETARG_DATUM(1), &b);
	if (a.known && b.known && !a.empty && !b.empty && a.has_box && b.has_box &&
		memcmp(a.srid, b.srid, sizeof(a.srid)) == 0)
	{
		switch (sc)
		{
			case SC_NO_OVERLAP_FALSE:
				if (!boxes_overlap(&a, &b))
					PG_RETURN_BOOL(false);
				break;
			case SC_NO_OVERLAP_TRUE:
				if (!boxes_overlap(&a, &b))
					PG_RETURN_BOOL(true);
				break;
			case SC_CONTAINS:
				if (!box_inside(&b, &a))
					PG_RETURN_BOOL(false);
				break;
			case SC_WITHIN:
				if (!box_inside(&a, &b))
					PG_RETURN_BOOL(false);
				break;
			case SC_EQUALS:
				if (!boxes_same(&a, &b))
					PG_RETURN_BOOL(false);
				break;
		}
	}
	ereturn(fcinfo->context, (Datum) 0,
			errcode(ERRCODE_DATA_EXCEPTION),
			errmsg("vexec_postgis: the boxes do not decide"));
}

#define PREFILTER(fn, sc) \
	static Datum fn(PG_FUNCTION_ARGS) { return prefilter(fcinfo, sc); }

PREFILTER(pf_intersects, SC_NO_OVERLAP_FALSE)
PREFILTER(pf_touches, SC_NO_OVERLAP_FALSE)
PREFILTER(pf_overlaps, SC_NO_OVERLAP_FALSE)
PREFILTER(pf_crosses, SC_NO_OVERLAP_FALSE)
PREFILTER(pf_disjoint, SC_NO_OVERLAP_TRUE)
PREFILTER(pf_contains, SC_CONTAINS)
PREFILTER(pf_containsproperly, SC_CONTAINS)
PREFILTER(pf_covers, SC_CONTAINS)
PREFILTER(pf_within, SC_WITHIN)
PREFILTER(pf_coveredby, SC_WITHIN)
PREFILTER(pf_equals, SC_EQUALS)

/*
 * ST_X's and ST_Y's check: the value is a point, which they raise on no
 * other way.  A value the reader does not know fails it, and goes to
 * PostGIS.
 */
Datum
vexec_postgis_is_point(PG_FUNCTION_ARGS)
{
	GsInfo		g;

	if (PG_ARGISNULL(0))
		PG_RETURN_BOOL(false);
	gs_read(PG_GETARG_DATUM(0), &g);
	PG_RETURN_BOOL(g.known && g.type == GS_POINT);
}

/* ---- the declarations ---- */

static const char *const geom[] = {"geometry"};
static const char *const geom_geom[] = {"geometry", "geometry"};

#define LIB "$libdir/postgis-3"
#define BOXOP(name, symbol) {name, 2, geom_geom, symbol, LIB, VEXEC_DECL_NEVER_RAISES, NULL}
#define PREDICATE(name, symbol, fn) {name, 2, geom_geom, symbol, LIB, VEXEC_DECL_PREFILTER, fn}

static const VexecKernelDecl decls[] = {
	BOXOP("geometry_overlaps", "gserialized_overlaps_2d"),	/* && */
	BOXOP("geometry_same", "gserialized_same_2d"),	/* ~= */
	BOXOP("geometry_contains", "gserialized_contains_2d"),	/* ~ */
	BOXOP("geometry_within", "gserialized_within_2d"),	/* @ */
	BOXOP("geometry_left", "gserialized_left_2d"),	/* << */
	BOXOP("geometry_overleft", "gserialized_overleft_2d"),	/* &< */
	BOXOP("geometry_below", "gserialized_below_2d"),	/* <<| */
	BOXOP("geometry_overbelow", "gserialized_overbelow_2d"),	/* &<| */
	BOXOP("geometry_overright", "gserialized_overright_2d"),	/* &> */
	BOXOP("geometry_right", "gserialized_right_2d"),	/* >> */
	BOXOP("geometry_overabove", "gserialized_overabove_2d"),	/* |&> */
	BOXOP("geometry_above", "gserialized_above_2d"),	/* |>> */
	PREDICATE("geometry_overlaps_nd", "gserialized_overlaps", gs_nd_overlaps),
	PREDICATE("geometry_contains_nd", "gserialized_contains", gs_nd_contains),
	PREDICATE("geometry_within_nd", "gserialized_within", gs_nd_within),
	PREDICATE("geometry_same_nd", "gserialized_same", gs_nd_same),
	PREDICATE("geometry_overlaps_3d", "gserialized_overlaps_3d", gs_box3d_overlap),
	PREDICATE("geometry_contains_3d", "gserialized_contains_3d", gs_box3d_contains),
	PREDICATE("geometry_contained_3d", "gserialized_contained_3d", gs_box3d_within),
	PREDICATE("geometry_same_3d", "gserialized_same_3d", gs_box3d_same),
	{"st_srid", 1, geom, "LWGEOM_get_srid", LIB, VEXEC_DECL_NEVER_RAISES, NULL},
	{"st_x", 1, geom, "LWGEOM_x_point", LIB, VEXEC_DECL_CHECK, vexec_postgis_is_point},
	{"st_y", 1, geom, "LWGEOM_y_point", LIB, VEXEC_DECL_CHECK, vexec_postgis_is_point},
	{"st_area", 1, geom, "ST_Area", LIB, VEXEC_DECL_CHECK, gs_metrics_safe},
	{"st_length", 1, geom, "LWGEOM_length2d_linestring", LIB, VEXEC_DECL_PREFILTER, gs_length_prefilter},
	{"st_npoints", 1, geom, "LWGEOM_npoints", LIB, VEXEC_DECL_CHECK, gs_metrics_safe},
	PREDICATE("st_intersects", "ST_Intersects", pf_intersects),
	PREDICATE("st_touches", "touches", pf_touches),
	PREDICATE("st_overlaps", "overlaps", pf_overlaps),
	PREDICATE("st_crosses", "crosses", pf_crosses),
	PREDICATE("st_disjoint", "disjoint", pf_disjoint),
	PREDICATE("st_contains", "contains", pf_contains),
	PREDICATE("st_containsproperly", "containsproperly", pf_containsproperly),
	PREDICATE("st_covers", "covers", pf_covers),
	PREDICATE("st_within", "within", pf_within),
	PREDICATE("st_coveredby", "coveredby", pf_coveredby),
	PREDICATE("st_equals", "ST_Equals", pf_equals),
};

static const char *const versions[] = {"3.7.0rc2", "3.7.0", NULL};

typedef struct PreparedPolygon
{
	GsInfo		box;
	GsPolygon  *polygon;
	GsShell	   *shell;
	double		xlo, xhi, ylo, yhi;
	bool		disjoint;
	PGFunction	predicate;
	GsPointPredicate point_predicate;
	bool point_collections;
} PreparedPolygon;

static bool
polygon_predicate(void *state, Datum value, bool *answer)
{
	const PreparedPolygon *s = state;
	const GsInfo *box = &s->box;
	GsInfo		other;
	double		x, y;

	if (gs_point_xy(value, box->srid, &x, &y))
	{
		bool		inside;

		/* A point's cached-equivalent box rounds outwards to float.
		 * Leave the one-float fringe to the regular box comparison. */
		if (x <= s->xlo || x >= s->xhi || y <= s->ylo || y >= s->yhi)
		{
			*answer = s->disjoint;
			return true;
		}
		if (x >= box->xmin && x <= box->xmax && y >= box->ymin && y <= box->ymax)
		{
			if (!gs_point_inside(s->polygon, x, y, &inside))
				return false;
			*answer = s->disjoint ? !inside : inside;
			return true;
		}
	}
	gs_read(value, &other);
	if (other.known && !other.empty && other.has_box &&
		memcmp(other.srid, box->srid, sizeof(other.srid)) == 0)
	{
		bool undecided = s->predicate == pf_intersects || s->disjoint ?
			boxes_overlap(box, &other) : box_inside(&other, box);

		if (!undecided)
		{
			*answer = s->disjoint;
			return true;
		}
		if (other.type == GS_LINE && s->shell)
			return gs_line_intersects_shell(s->shell, value, answer);
	}
	return gs_points_predicate(value, box->srid, s->polygon, s->point_predicate,
							   s->point_collections, answer);
}

static bool
pip_predicate(PGFunction fn, int literal_arg)
{
	return fn == pf_intersects || fn == pf_disjoint ||
		((fn == pf_covers || fn == pf_contains) && literal_arg == 0) ||
		((fn == pf_within || fn == pf_coveredby) && literal_arg == 1);
}

static bool
estimate_prepared(const VexecKernelDecl *decl, int literal_arg,
				  Datum literal, int32 column_typmod)
{
	GsInfo		box;

	/* The low byte encodes the geometry type followed by the Z/M bits.
	 * Only cost XY lines as prepared for a certified shell. Bound the
	 * planner's inspection to a page. Larger literals can still use the
	 * same evaluator when a vector path wins on other grounds. */
	if (column_typmod >= 0 && (column_typmod & 255) == (GS_LINE << 2) &&
		decl->fn == pf_intersects && toast_raw_datum_size(literal) <= BLCKSZ)
	{
		/* The estimate has no projection or filter widths. For Arrow,
		 * converting the other columns of a wide scan can cost more than
		 * this predicate saves. Preserve the ordinary scan costing there.
		 * A chosen vector scan still uses the prepared shell. */
		if (!gs_prepare_shell(literal))
			return false;
		return strcmp(GetConfigOption("vexec.batch_format", false, false), "postgres") == 0;
	}
	if (column_typmod < 0 ||
		(((column_typmod >> 2) & 63) != GS_POINT && ((column_typmod >> 2) & 63) != GS_MULTIPOINT) ||
		!pip_predicate(decl->fn, literal_arg) || toast_raw_datum_size(literal) > GS_PREPARED_LIMIT)
		return false;
	gs_read(literal, &box);
	return box.known && box.has_box && !box.empty &&
		(box.type == GS_POLYGON || box.type == GS_MULTIPOLYGON);
}

static VexecPreparedPredicate
prepare_polygon(const VexecKernelDecl *decl, int literal_arg, Datum literal, void **state)
{
	PGFunction	fn = decl->fn;
	GsInfo		box;
	GsPolygon  *polygon;
	PreparedPolygon *s;

	if (!pip_predicate(fn, literal_arg))
		return NULL;
	gs_read(literal, &box);
	polygon = gs_prepare_polygon(literal, &box);
	if (!polygon)
		return NULL;
	s = palloc(sizeof(*s));
	s->box = box;
	s->polygon = polygon;
	s->shell = NULL;
	s->disjoint = fn == pf_disjoint;
	s->predicate = fn;
	s->point_predicate = fn == pf_disjoint ? GS_PIP_DISJOINT :
		fn == pf_intersects ? GS_PIP_INTERSECTS :
		(fn == pf_contains || fn == pf_within) ? GS_PIP_CONTAINS : GS_PIP_COVERS;
	s->point_collections = false;
	s->xlo = nextafterf(box.xmin, -INFINITY);
	s->xhi = nextafterf(box.xmax, INFINITY);
	s->ylo = nextafterf(box.ymin, -INFINITY);
	s->yhi = nextafterf(box.ymax, INFINITY);
	*state = s;
	return polygon_predicate;
}

/* Only a literal can face an untyped column of point collections.
 * Join preparation requires a Point or MultiPoint typmod, so avoid a
 * catalog lookup per reused polygon in that path. */
static VexecPreparedPredicate
prepare_predicate(const VexecKernelDecl *decl, int literal_arg, Datum literal, void **state)
{
	VexecPreparedPredicate test = prepare_polygon(decl, literal_arg, literal, state);
	PreparedPolygon *s;
	HeapTuple extension;

	if (!test)
		return NULL;
	s = *state;
	/* A literal has no input typmod here. Share its edge tree across
	 * point and line rows, including heterogeneous geometry columns. */
	if (decl->fn == pf_intersects)
		s->shell = gs_index_shell(s->polygon, &s->box);
	/* The point-only collection shortcut was audited in 3.7.0. Keep the
	 * older pack version's collection inputs on its original evaluator. */
	extension = SearchSysCache1(EXTENSIONOID, ObjectIdGetDatum(get_extension_oid("postgis", true)));
	if (HeapTupleIsValid(extension))
	{
		char *version = TextDatumGetCString(SysCacheGetAttrNotNull(EXTENSIONOID, extension,
															 Anum_pg_extension_extversion));

		s->point_collections = strcmp(version, "3.7.0") == 0;
		pfree(version);
		ReleaseSysCache(extension);
	}
	return test;
}

static VexecPreparedPredicate
prepare_join(const VexecKernelDecl *decl, int build_arg, Datum value, Size budget, void **state)
{
	/* The detoasted copy, edge ranges, and rings together occupy less
	 * than five times the polygon size. Allow for context overhead too. */
	if (budget <= 8192 || toast_raw_datum_size(value) > (budget - 8192) / 5)
		return NULL;
	return prepare_polygon(decl, build_arg, PointerGetDatum(PG_DETOAST_DATUM_COPY(value)), state);
}

static bool
geometry_box(Datum value, VexecBox2D *box, bool distance)
{
	GsInfo g;

	gs_read(value, &g);
	if (g.known && g.empty)
	{
		*box = (VexecBox2D) {INFINITY, -INFINITY, INFINITY, -INFINITY};
		return true;
	}
	if (!g.known || !g.has_box ||
		!isfinite(g.xmin) || !isfinite(g.xmax) || !isfinite(g.ymin) || !isfinite(g.ymax) ||
		g.xmin > g.xmax || g.ymin > g.ymax)
		return false;
	/* Curved and collection distance algorithms can report errors even
	 * on separated boxes. A saturated float bound can hide a nonfinite
	 * coordinate. Let PostGIS evaluate those pairs. */
	if (distance && (g.type > GS_MULTIPOLYGON ||
		g.xmin <= -FLT_MAX || g.xmax >= FLT_MAX || g.ymin <= -FLT_MAX || g.ymax >= FLT_MAX))
		return false;
	*box = (VexecBox2D) {g.xmin, g.xmax, g.ymin, g.ymax};
	return true;
}

static bool
read_join_box(Datum value, VexecBox2D *box)
{
	return geometry_box(value, box, false);
}

static bool
same_srid(int32 a, int32 b)
{
	/* Even disjoint geometries can raise a mixed-SRID error. */
	return a >= 0 && b >= 0 && (a >> 8) > 0 && (a >> 8) <= 0xfffff && (a >> 8) == (b >> 8);
}

static bool
can_prepare_index_recheck(const VexecKernelDecl *decl, int32 row, int32 key)
{
	int key_type = (key & 255) >> 2;

	return decl->fn == pf_within && same_srid(row, key) &&
		((row >> 2) & 63) == GS_POINT &&
		(key_type == 0 || key_type == GS_POLYGON || key_type == GS_MULTIPOLYGON);
}

static bool
line_intersects(void *state, Datum value, bool *answer)
{
	return gs_line_intersects_shell(state, value, answer);
}

static VexecPreparedPredicate
prepare_shell(Datum value, Size budget, void **state)
{
	Size size = toast_raw_datum_size(value);

	if (size > GS_PREPARED_LIMIT || budget <= 8192 || size > (budget - 8192) / 5)
		return NULL;
	*state = gs_prepare_shell(PointerGetDatum(PG_DETOAST_DATUM_COPY(value)));
	if (!*state)
		return NULL;
	return line_intersects;
}

static VexecPrepareSpatialKey
spatial_key(const VexecKernelDecl *decl, int key_arg, int32 key, int32 other)
{
	if (decl->fn == pf_intersects && same_srid(key, other) &&
		((key & 255) == (GS_POLYGON << 2) || (key & 255) == 0) &&
		(other & 255) == (GS_LINE << 2))
		return prepare_shell;
	return NULL;
}

static VexecJoinBoxReader
join_boxes(const VexecKernelDecl *decl, int32 a, int32 b)
{
	int left = a & 255, right = b & 255;

	if (!same_srid(a, b))
		return NULL;
	if (decl->fn == pf_intersects)
		return read_join_box;
	/* Each predicate checks SRID, emptiness and XY box overlap before GEOS. */
	if ((decl->fn == pf_touches || decl->fn == pf_crosses || decl->fn == pf_overlaps) &&
		((left | right) & 3) == 0)
		return read_join_box;
	if (decl->fn == pf_contains || decl->fn == pf_covers ||
		decl->fn == pf_within || decl->fn == pf_coveredby)
	{
		/* The tree is symmetric; the exact and prepared predicates retain
		 * their SQL argument order. Point/MultiPoint versus polygonal inputs;
		 * these predicates use XY even when either value also has Z or M. */
		int lt = left >> 2, rt = right >> 2;
		int poly = lt == GS_POINT || lt == GS_MULTIPOINT ? rt : lt;

		/* A generic geometry with this SRID has the same necessary
		 * box condition. Preparation checks the actual shape. */
		if ((lt == GS_POINT || lt == GS_MULTIPOINT || rt == GS_POINT || rt == GS_MULTIPOINT) &&
			(poly == 0 || poly == GS_POLYGON || poly == GS_MULTIPOLYGON))
			return read_join_box;
	}
	return NULL;
}

/* GEOS preparation pays off when consecutive intersections reuse the
 * more complex polygon. PostGIS ANALYZE reports raw geometry bytes. */
static double
probe_reuse_discount(const VexecKernelDecl *decl, int32 probe, int32 build,
					 int32 probe_width, int32 build_width)
{
	int shape = probe & 255;

	if (decl->fn != pf_intersects || !same_srid(probe, build) ||
		(shape != (GS_POLYGON << 2) && shape != (GS_MULTIPOLYGON << 2)) ||
		(build & 255) != (GS_LINE << 2) || build_width <= 0 || probe_width <= build_width)
		return 0;
	/* Retain at least half the function cost even at very high reuse:
	 * the other geometry still needs conversion and an exact test. */
	return 0.5 * (1.0 - (double) build_width / probe_width);
}

static bool
read_distance_box(Datum value, VexecBox2D *box)
{
	return geometry_box(value, box, true);
}

static VexecJoinBoxReader
distance_boxes(int32 a, int32 b, double radius)
{
	/* liblwgeom's initial minimum distance is FLT_MAX. At or above
	 * that radius, even more distant pairs require an exact check. */
	return same_srid(a, b) && radius < FLT_MAX ? read_distance_box : NULL;
}

static const VexecRadiusJoin dwithin = {
	"st_dwithin", "geometry", "LWGEOM_dwithin", LIB, distance_boxes
};

static VexecJoinBoxReader
point_distance_boxes(int32 a, int32 b, double radius)
{
	if ((a & 255) != (GS_POINT << 2) || (b & 255) != (GS_POINT << 2))
		return NULL;
	return distance_boxes(a, b, radius);
}

static const VexecRadiusJoin distance_join = {
	"st_distance", "geometry", "ST_Distance", LIB, point_distance_boxes
};

static VexecJoinBoxReader
guarded_join_boxes(const VexecKernelDecl *predicate, const VexecKernelDecl *guard)
{
	if (predicate->fn == pf_intersects && strcmp(guard->symbol, "gserialized_overlaps_2d") == 0)
		return read_join_box;
	return NULL;
}

/* Invoke only PostGIS's own functions with the caller's privileges.
 * A missing histogram is ordinary: st_estimatedextent can return NULL. */
static bool
estimate_extent(Oid relid, AttrNumber attno, Oid type, Datum *extent)
{
	Oid argtypes[] = {TEXTOID, TEXTOID, TEXTOID, BOOLOID};
	Oid extension = getExtensionOfObject(TypeRelationId, type);
	char *schema;
	Oid estimate, cast, box;
	LOCAL_FCINFO(fcinfo, 4);
	FmgrInfo fn;
	Datum value;

	if (!OidIsValid(extension))
		return false;
	schema = get_namespace_name(get_extension_schema(extension));
	estimate = LookupFuncName(list_make2(makeString(schema), makeString("st_estimatedextent")),
							  4, argtypes, true);
	if (!OidIsValid(estimate) || getExtensionOfObject(ProcedureRelationId, estimate) != extension)
		return false;
	box = get_func_rettype(estimate);
	cast = LookupFuncName(list_make2(makeString(schema), makeString("geometry")), 1, &box, true);
	if (!OidIsValid(cast) || getExtensionOfObject(ProcedureRelationId, cast) != extension ||
		get_func_rettype(cast) != type ||
		object_aclcheck(ProcedureRelationId, estimate, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK ||
		object_aclcheck(ProcedureRelationId, cast, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
		return false;
	fmgr_info(estimate, &fn);
	InitFunctionCallInfoData(*fcinfo, &fn, 4, InvalidOid, NULL, NULL);
	fcinfo->args[0] = (NullableDatum){CStringGetTextDatum(get_namespace_name(get_rel_namespace(relid))), false};
	fcinfo->args[1] = (NullableDatum){CStringGetTextDatum(get_rel_name(relid)), false};
	fcinfo->args[2] = (NullableDatum){CStringGetTextDatum(get_attname(relid, attno, false)), false};
	fcinfo->args[3] = (NullableDatum){BoolGetDatum(true), false};
	value = FunctionCallInvoke(fcinfo);
	if (fcinfo->isnull)
		return false;
	*extent = OidFunctionCall1(cast, value);
	return true;
}

static bool
estimate_point_extent(Oid relid, AttrNumber attno, Oid type, int32 typmod, Datum *extent)
{
	return typmod >= 0 && ((typmod >> 2) & 0x3f) == GS_POINT &&
		estimate_extent(relid, attno, type, extent);
}

/* The intersection is symmetric. Restrict the extra scan to line probes
 * for which the indexed side can reuse prepared polygons. */
static bool
estimate_indexed_extent(const VexecKernelDecl *decl, Oid relid, AttrNumber attno,
						Oid type, int32 typmod, int32 indexed_typmod, Datum *extent)
{
	return spatial_key(decl, 0, indexed_typmod, typmod) != NULL &&
		estimate_extent(relid, attno, type, extent);
}

static Oid
extent_envelope(Oid type)
{
	Oid args[] = {FLOAT8OID, FLOAT8OID, FLOAT8OID, FLOAT8OID, INT4OID};
	Oid ext = getExtensionOfObject(TypeRelationId, type);
	Oid fn;
	char *schema;

	if (!OidIsValid(ext))
		return InvalidOid;
	schema = get_namespace_name(get_extension_schema(ext));
	fn = LookupFuncName(list_make2(makeString(schema), makeString("st_makeenvelope")),
						lengthof(args), args, true);
	if (!OidIsValid(fn) || getExtensionOfObject(ProcedureRelationId, fn) != ext ||
		get_func_rettype(fn) != type ||
		object_aclcheck(ProcedureRelationId, fn, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
		return InvalidOid;
	return fn;
}

static bool
postgis_c_routine(Oid fn, Oid ext, const char *symbol)
{
	HeapTuple tuple;
	Form_pg_proc proc;
	bool matches;
	bool isnull;
	Datum library;

	if (!OidIsValid(fn) || getExtensionOfObject(ProcedureRelationId, fn) != ext)
		return false;
	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(fn));
	if (!HeapTupleIsValid(tuple))
		return false;
	proc = (Form_pg_proc) GETSTRUCT(tuple);
	library = SysCacheGetAttr(PROCOID, tuple, Anum_pg_proc_probin, &isnull);
	matches = proc->prolang == ClanguageId && proc->prokind == PROKIND_FUNCTION &&
		!isnull && strcmp(TextDatumGetCString(library), "$libdir/postgis-3") == 0 &&
		strcmp(TextDatumGetCString(SysCacheGetAttrNotNull(PROCOID, tuple, Anum_pg_proc_prosrc)),
			   symbol) == 0;
	ReleaseSysCache(tuple);
	return matches;
}

/* PostGIS 3.7 builds a geometry array in its ST_Collect final function
 * and calls the same collector as the geometry[] overload. Only substitute
 * within a hull area, where the collect order is immaterial. A fixed 2-D
 * point typmod rules out heterogeneous component types and SRIDs. */
static Expr *
partial_hull_projection(Expr *expr, Oid *original)
{
	FuncExpr *area = castNode(FuncExpr, expr);
	FuncExpr *hull;
	Aggref *collect;
	Var *point;
	Oid ext;
	Oid geometry;
	Oid array_type;
	Oid collector;
	HeapTuple tuple;
	Form_pg_aggregate aggregate;
	const char *version;
	bool matches;
	bool isnull;

	if (area->funcresulttype != FLOAT8OID || list_length(area->args) != 1 ||
		!IsA(linitial(area->args), FuncExpr))
		return NULL;
	hull = linitial_node(FuncExpr, area->args);
	if (list_length(hull->args) != 1 || !IsA(linitial(hull->args), Aggref))
		return NULL;
	collect = linitial_node(Aggref, hull->args);
	if (collect->agglevelsup || collect->aggkind != AGGKIND_NORMAL || collect->aggorder ||
		collect->aggdistinct || collect->aggfilter || list_length(collect->args) != 1 ||
		!IsA(linitial_node(TargetEntry, collect->args)->expr, Var))
		return NULL;
	point = castNode(Var, linitial_node(TargetEntry, collect->args)->expr);
	geometry = point->vartype;
	if (point->varlevelsup || point->varattno <= 0 || point->vartypmod < 0 ||
		((point->vartypmod >> 2) & 0x3f) != GS_POINT || (point->vartypmod & 3) ||
		(point->vartypmod >> 8) == 0 || hull->funcresulttype != geometry ||
		collect->aggtype != geometry)
		return NULL;
	ext = get_extension_oid("postgis", true);
	if (!OidIsValid(ext) || getExtensionOfObject(TypeRelationId, geometry) != ext ||
		getExtensionOfObject(ProcedureRelationId, collect->aggfnoid) != ext ||
		!postgis_c_routine(area->funcid, ext, "ST_Area") ||
		!postgis_c_routine(hull->funcid, ext, "convexhull"))
		return NULL;
	tuple = SearchSysCache1(EXTENSIONOID, ObjectIdGetDatum(ext));
	if (!HeapTupleIsValid(tuple))
		return NULL;
	version = TextDatumGetCString(SysCacheGetAttrNotNull(EXTENSIONOID, tuple,
															  Anum_pg_extension_extversion));
	matches = false;
	for (const char *const *v = versions; *v; v++)
		matches |= strcmp(version, *v) == 0;
	ReleaseSysCache(tuple);
	if (!matches)
		return NULL;
	tuple = SearchSysCache1(AGGFNOID, ObjectIdGetDatum(collect->aggfnoid));
	if (!HeapTupleIsValid(tuple))
		return NULL;
	aggregate = (Form_pg_aggregate) GETSTRUCT(tuple);
	(void) SysCacheGetAttr(AGGFNOID, tuple, Anum_pg_aggregate_agginitval, &isnull);
	matches = isnull && !OidIsValid(aggregate->aggcombinefn) &&
		postgis_c_routine(aggregate->aggtransfn, ext, "pgis_geometry_accum_transfn") &&
		postgis_c_routine(aggregate->aggfinalfn, ext, "pgis_geometry_collect_finalfn");
	ReleaseSysCache(tuple);
	if (!matches)
		return NULL;
	array_type = get_array_type(geometry);
	collector = LookupFuncName(list_make2(makeString(get_namespace_name(get_extension_schema(ext))),
											 makeString("st_collect")), 1, &array_type, true);
	if (!postgis_c_routine(collector, ext, "LWGEOM_collect_garray") ||
		get_func_rettype(collector) != geometry ||
		object_aclcheck(ProcedureRelationId, collect->aggfnoid, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK ||
		object_aclcheck(ProcedureRelationId, collector, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK ||
		object_aclcheck(ProcedureRelationId, F_ARRAY_AGG_ANYNONARRAY, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
		return NULL;

	*original = collect->aggfnoid;
	collect = copyObject(collect);
	collect->aggfnoid = F_ARRAY_AGG_ANYNONARRAY;
	collect->aggtype = array_type;
	area = copyObject(area);
	hull = linitial_node(FuncExpr, area->args);
	hull->args = list_make1(makeFuncExpr(collector, geometry, list_make1(collect),
										InvalidOid, InvalidOid, COERCE_EXPLICIT_CALL));
	return (Expr *) area;
}

static VexecBinaryFloat8
segment_length(const FuncExpr *outer, const FuncExpr *inner)
{
	Node *left = linitial(inner->args);
	Node *right = lsecond(inner->args);
	Oid geometry = inner->funcresulttype;
	int32 typmod = exprTypmod(left);
	Oid ext;

	if (!IsA(left, Var) || !IsA(right, Var) ||
		exprType(left) != geometry || exprType(right) != geometry ||
		typmod < 0 || typmod != exprTypmod(right) ||
		((typmod >> 2) & 0x3f) != GS_POINT || (typmod & 3) != 0 ||
		func_volatile(inner->funcid) != PROVOLATILE_IMMUTABLE ||
		func_volatile(outer->funcid) != PROVOLATILE_IMMUTABLE)
		return NULL;
	ext = getExtensionOfObject(TypeRelationId, geometry);
	if (!postgis_c_routine(outer->funcid, ext, "LWGEOM_length2d_linestring") ||
		!postgis_c_routine(inner->funcid, ext, "LWGEOM_makeline"))
		return NULL;
	return gs_segment_length_xy;
}

static const VexecKernelPack pack = {
	.size = sizeof(VexecKernelPack),
	.minor = VEXEC_KERNELS_MINOR,
	.name = "vexec_postgis",
	.extension = "postgis",
	.versions = versions,
	.ndecls = lengthof(decls),
	.decls = decls,
	.prepare_predicate = prepare_predicate,
	.estimate_prepared = estimate_prepared,
	.prepare_join = prepare_join,
	.join_boxes = join_boxes,
	.guarded_join_boxes = guarded_join_boxes,
	.estimate_point_extent = estimate_point_extent,
	.extent_envelope = extent_envelope,
	.radius_join = &dwithin,
	.probe_reuse_discount = probe_reuse_discount,
	.decoded = &gs_decoded_ops,
	.count_pairs = gs_count_pairs,
	.decoded_batch = &gs_decoded_batch_ops,
	.decoded_for = gs_decoded_for,
	.guarded_count_pairs = gs_box3d_pairs,
	.pair_safe = gs_box3d_safe,
	.set_projection = &gs_point_dump,
	.decoded_fields = &gs_metrics_fields,
	.spatial_key = spatial_key,
	.estimate_indexed_extent = estimate_indexed_extent,
	.distance_join = &distance_join,
	.can_prepare_index_recheck = can_prepare_index_recheck,
	.partial_group_projection = partial_hull_projection,
	.fuse_binary_float8 = segment_length,
};

/*
 * Registered while the postmaster preloads libraries, on every server, in
 * any order with vexec.  Loaded otherwise -- by a call of its SQL functions
 * -- the pack registers nothing.
 */
void
_PG_init(void)
{
	if (process_shared_preload_libraries_in_progress)
		vexec_register_kernel_pack(&pack);
}

/* ---- for a person and the pack's tests ---- */

static const VexecKernelDecl *
decl_named(const char *name)
{
	int			i;

	for (i = 0; i < (int) lengthof(decls); i++)
		if (strcmp(decls[i].name, name) == 0)
			return &decls[i];
	return NULL;
}

/*
 * vexec_postgis.prefilter(predicate, a, b): the named predicate's
 * prefilter's answer, as vexec takes it -- NULL where it leaves the row to
 * PostGIS.
 */
Datum
vexec_postgis_prefilter(PG_FUNCTION_ARGS)
{
	char	   *name = text_to_cstring(PG_GETARG_TEXT_PP(0));
	const VexecKernelDecl *d = decl_named(name);
	ErrorSaveContext escontext = {T_ErrorSaveContext};
	LOCAL_FCINFO(pfcinfo, 2);
	FmgrInfo	flinfo;
	Datum		result;

	if (d == NULL || d->nargs != 2 || d->kind != VEXEC_DECL_PREFILTER)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("vexec_postgis has no prefilter for \"%s\"", name)));
	MemSet(&flinfo, 0, sizeof(flinfo));
	flinfo.fn_addr = d->fn;
	flinfo.fn_oid = InvalidOid;
	flinfo.fn_nargs = 2;
	flinfo.fn_mcxt = CurrentMemoryContext;
	InitFunctionCallInfoData(*pfcinfo, &flinfo, 2, PG_GET_COLLATION(), (Node *) &escontext, NULL);
	pfcinfo->args[0] = fcinfo->args[1];
	pfcinfo->args[1] = fcinfo->args[2];
	result = FunctionCallInvoke(pfcinfo);
	if (SOFT_ERROR_OCCURRED(&escontext))
		PG_RETURN_NULL();
	PG_RETURN_DATUM(result);
}

/*
 * vexec_postgis.reader(geometry): what the pack's reader makes of a value --
 * whether it knows it, its type, whether it is empty, its SRID's bytes, and
 * the predicates' box, NULL where it has none.
 */
Datum
vexec_postgis_reader(PG_FUNCTION_ARGS)
{
	GsInfo		g;
	TupleDesc	tupdesc;
	Datum		values[8];
	bool		nulls[8] = {false, false, false, false, false, false, false, false};
	bytea	   *srid = palloc(VARHDRSZ + 3);

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");
	gs_read(PG_GETARG_DATUM(0), &g);
	SET_VARSIZE(srid, VARHDRSZ + 3);
	memcpy(VARDATA(srid), g.srid, 3);
	values[0] = BoolGetDatum(g.known);
	values[1] = Int32GetDatum((int32) g.type);
	values[2] = BoolGetDatum(g.empty);
	values[3] = PointerGetDatum(srid);
	values[4] = Float8GetDatum(g.xmin);
	values[5] = Float8GetDatum(g.xmax);
	values[6] = Float8GetDatum(g.ymin);
	values[7] = Float8GetDatum(g.ymax);
	if (!g.known)
		nulls[1] = nulls[2] = true;
	if (!g.known || !g.has_box)
		nulls[4] = nulls[5] = nulls[6] = nulls[7] = true;
	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/*
 * vexec_postgis.declarations(): each function the pack declares, by its name,
 * argument types and C symbol, its declaration, the PostGIS versions it
 * holds for, and whether the pack registered in this server.
 */
Datum
vexec_postgis_declarations(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	const VexecKernelRegistry *reg = vexec_find_kernel_registry();
	Datum		vers[lengthof(versions)];
	int			nvers = 0;
	bool		registered = false;
	int			i;

	InitMaterializedSRF(fcinfo, 0);
	while (versions[nvers] != NULL)
	{
		vers[nvers] = CStringGetTextDatum(versions[nvers]);
		nvers++;
	}
	for (i = 0; reg != NULL && i < reg->npacks; i++)
		registered |= reg->packs[i] == &pack;
	for (i = 0; i < (int) lengthof(decls); i++)
	{
		Datum		values[6];
		bool		nulls[6] = {false, false, false, false, false, false};
		Datum		args[2];
		int			a;

		for (a = 0; a < decls[i].nargs; a++)
			args[a] = CStringGetTextDatum(decls[i].argtypes[a]);
		values[0] = CStringGetTextDatum(decls[i].name);
		values[1] = PointerGetDatum(construct_array_builtin(args, decls[i].nargs, TEXTOID));
		values[2] = CStringGetTextDatum(decls[i].symbol);
		values[3] = CStringGetTextDatum(decls[i].kind == VEXEC_DECL_NEVER_RAISES ? "never raises" :
										decls[i].kind == VEXEC_DECL_CHECK ?
										(decls[i].fn == gs_metrics_safe ? "check: linear geometry" : "check: a point") :
										decls[i].fn == gs_length_prefilter ? "prefilter: XY line length" :
										"prefilter: the boxes' short-circuit");
		values[4] = PointerGetDatum(construct_array_builtin(vers, nvers, TEXTOID));
		values[5] = BoolGetDatum(registered);
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}
	PG_RETURN_VOID();
}
