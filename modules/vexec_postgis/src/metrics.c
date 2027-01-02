/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Owned, demand-driven geometry metrics. Count vertices from the documented
 * serialization, without constructing LWGEOM objects. Area retains PostGIS's
 * robust arithmetic, using the bound native frame on validated linear
 * geometries. Area and vertex count share the same detoast and structural walk. */
#include "postgres.h"
#include "nodes/miscnodes.h"
#include "varatt.h"
#include "decoded.h"

#define FIELD_POINTS UINT64CONST(1)
#define FIELD_AREA UINT64CONST(2)

typedef struct Metrics
{
 int32 points;
 Datum area;
 bool points_known, area_known, area_null;
} Metrics;

typedef struct Geometry
{
 const unsigned char *bytes;
 Size len, at;
 int dims;
 uint64 points;
 bool linear;
} Geometry;

static bool u32(Geometry *g,uint32 *n)
{
 if (g->at>g->len || g->len-g->at<4) return false;
 memcpy(n,g->bytes+g->at,4); g->at+=4;
 return true;
}
static bool points(Geometry *g,uint64 count)
{
 Size stride=g->dims*sizeof(double);
 if (g->at>g->len || count>(g->len-g->at)/stride || count>PG_INT32_MAX-g->points) return false;
 g->points+=count;
 g->at+=(Size)count*stride;
 return true;
}
static bool geometry(Geometry *g,int depth)
{
 uint32 type,n;
 if (depth>64 || !u32(g,&type) || !u32(g,&n)) return false;
 if (type==GS_POINT || type==GS_LINE || type==GS_TRIANGLE || type==GS_CIRCSTRING)
 {
  if (type==GS_CIRCSTRING) g->linear=false;
  return points(g,n);
 }
 if (type==GS_POLYGON)
 {
  uint64 total=0;
  if (g->at>g->len || n>(g->len-g->at)/4) return false;
  for (uint32 i=0;i<n;i++)
  {
   uint32 count;
   if (!u32(g,&count)) return false;
   total+=count;
  }
  if (n&1) g->at+=4;
  return points(g,total);
 }
 if (type==GS_MULTIPOINT || type==GS_MULTILINE || type==GS_MULTIPOLYGON ||
     type==GS_COLLECTION || type==GS_POLYHEDRALSURFACE || type==GS_TIN ||
     type==GS_COMPOUND || type==GS_CURVEPOLY || type==GS_MULTICURVE || type==GS_MULTISURFACE)
 {
  if (type==GS_COMPOUND || type==GS_CURVEPOLY || type==GS_MULTICURVE || type==GS_MULTISURFACE)
   g->linear=false;
  if (g->at>g->len || n>(g->len-g->at)/8) return false;
  for (uint32 i=0;i<n;i++) if (!geometry(g,depth+1)) return false;
  return true;
 }
 return false;
}
static bool read_geometry(Datum value,Geometry *g,Datum *unpacked)
{
 struct varlena *v=PG_DETOAST_DATUM_PACKED(value);
 uint8 flags;
 *unpacked=PointerGetDatum(v);
 *g=(Geometry){.bytes=(const unsigned char *)VARDATA_ANY(v),.len=VARSIZE_ANY_EXHDR(v),
               .at=4,.linear=true};
 if (g->len<4) return false;
 flags=g->bytes[3];
 if ((flags&0xc0)!=0x40 || (flags&0x18)) return false;
 if (flags&0x20)
 {
  uint64 extra;
  if (g->len-g->at<8) return false;
  memcpy(&extra,g->bytes+g->at,8); g->at+=8;
  if (extra&~UINT64CONST(1)) return false;
 }
 g->dims=2+!!(flags&1)+!!(flags&2);
 if (flags&4) g->at+=2*g->dims*sizeof(float);
 return geometry(g,0) && g->at==g->len;
}
static uint64 fields(const VexecKernelDecl *decl)
{
 return !strcmp(decl->name,"st_npoints") ? FIELD_POINTS :
        !strcmp(decl->name,"st_area") ? FIELD_AREA : 0;
}
static uint64 decode_fields(const VexecKernelDecl *decl,Datum value,void *out,
                            uint64 requested,FunctionCallInfo native)
{
 Metrics *m=out;
 Geometry g;
 Datum unpacked;
 bool area=(requested&FIELD_AREA)!=0;
 (void)decl;
 if (needs_fmgr_hook) return requested;
 if (!read_geometry(value,&g,&unpacked)) return requested;
 m->points=(int32)g.points; m->points_known=true;
 if (area && g.linear)
 {
  /* Native linear area arithmetic returns its own NaN/infinity too; it
   * imposes no coordinate-domain check. Do not scan all coordinates a
   * second time or substitute a differently rounded area formula. */
  native->args[0]=(NullableDatum){unpacked,false};
  m->area=FunctionCallInvoke(native);
  m->area_null=native->isnull; m->area_known=true;
 }
 return requested|FIELD_POINTS;
}
static void decode(Datum value,void *out)
{
 Geometry g;
 Datum unpacked;
 Metrics *m=out;
 memset(m,0,sizeof(*m));
 if (read_geometry(value,&g,&unpacked))
 { m->points=(int32)g.points; m->points_known=true; }
}
static bool supports(const VexecKernelDecl *decl) { return fields(decl)!=0; }
static void evaluate(const VexecKernelDecl *decl,int n,const VexecDecodedView *args,
                     const uint64 *active,NullableDatum *results,uint64 *decided)
{
 bool area=fields(decl)==FIELD_AREA;
 for (int r=0;r<n;r++)
 {
  const Metrics *m=(const Metrics *)((const char *)args[0].values+r*args[0].stride);
  if (!(active[r>>6]&(UINT64CONST(1)<<(r&63)))) continue;
  if (area ? m->area_known : m->points_known)
  {
   results[r]=area ? (NullableDatum){m->area,m->area_null} : (NullableDatum){Int32GetDatum(m->points),false};
   decided[r>>6]|=UINT64CONST(1)<<(r&63);
  }
 }
}
Datum gs_metrics_safe(PG_FUNCTION_ARGS)
{
 Geometry g;
 Datum unpacked;
 if (PG_ARGISNULL(0) || needs_fmgr_hook) PG_RETURN_BOOL(false);
 PG_RETURN_BOOL(read_geometry(PG_GETARG_DATUM(0),&g,&unpacked) && g.linear);
}
const VexecDecodedOps gs_metrics_ops={.value_size=sizeof(Metrics),.decode=decode,.supports=supports,.evaluate=evaluate};
const VexecDecodedFieldOps gs_metrics_fields={.fields=fields,.decode=decode_fields};
