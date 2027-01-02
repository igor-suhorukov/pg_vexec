/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Exact Cartesian bounds from the documented GSERIALIZED v2 coordinates.
 * Cached float index bounds cannot implement BOX3D's double comparisons.
 * Curves, nonfinite coordinates and unknown encodings use native evaluation. */
#include "postgres.h"
#include <math.h>
#include "utils/geo_decls.h"
#include "varatt.h"
#include "decoded.h"

typedef struct ExactBox
{
 bool valid;
 double min[3], max[3];
} ExactBox;

typedef struct Coordinates
{
 const unsigned char *data;
 Size len, at;
 int dims;
 bool z, any;
 ExactBox *box;
} Coordinates;

static bool
u32(Coordinates *c, uint32 *v)
{
 if (c->at > c->len || c->len-c->at < 4) return false;
 memcpy(v,c->data+c->at,4); c->at+=4;
 return true;
}

static bool
points(Coordinates *c, uint32 n)
{
 Size stride=(Size)c->dims*sizeof(double);
 if (c->at>c->len || n>(c->len-c->at)/stride) return false;
 for (uint32 i=0;i<n;i++)
 {
  double xyz[4]={0,0,0,0};
  memcpy(xyz,c->data+c->at,stride); c->at+=stride;
  for (int d=0;d<c->dims;d++) if (!isfinite(xyz[d])) return false;
  if (!c->z) xyz[2]=0;
  for (int d=0;d<3;d++)
  {
   if (!c->any || xyz[d]<c->box->min[d]) c->box->min[d]=xyz[d];
   if (!c->any || xyz[d]>c->box->max[d]) c->box->max[d]=xyz[d];
  }
  c->any=true;
 }
 return true;
}

static bool
geometry(Coordinates *c, int depth)
{
 uint32 type,n;
 if (depth>64 || !u32(c,&type) || !u32(c,&n)) return false;
 if (type==GS_POINT || type==GS_LINE || type==GS_TRIANGLE) return points(c,n);
 if (type==GS_POLYGON)
 {
  Size counts=c->at;
  uint64 total=0;
  uint32 exterior=0;
  if (counts>c->len || n>(c->len-counts)/4) return false;
  for (uint32 i=0;i<n;i++)
  {
   uint32 count;
   if (!u32(c,&count)) return false;
   if (i==0) exterior=count;
   total+=count;
  }
  /* The ring-count array is padded to an even number of uint32s. */
  if (n&1) c->at+=4;
  /* PostGIS's Cartesian polygon box uses only its exterior ring, also
   * for Z. Interior coordinates can extend past it in stored geometries.
   * Still validate/skip their serialized span before reading a sibling. */
  if (c->at>c->len || total>(c->len-c->at)/(c->dims*sizeof(double))) return false;
  if (!points(c,exterior)) return false;
  c->at+=(Size)(total-exterior)*c->dims*sizeof(double);
  return true;
 }
 if (type==GS_MULTIPOINT || type==GS_MULTILINE || type==GS_MULTIPOLYGON ||
     type==GS_COLLECTION || type==GS_POLYHEDRALSURFACE || type==GS_TIN)
 {
  if (c->at>c->len || n>(c->len-c->at)/8) return false;
  for (uint32 i=0;i<n;i++) if (!geometry(c,depth+1)) return false;
  return true;
 }
 return false;
}

static void
decode_exact(Datum value, void *out)
{
 ExactBox *box=out;
 struct varlena *v=PG_DETOAST_DATUM_PACKED(value);
 const unsigned char *p=(const unsigned char *)VARDATA_ANY(v);
 Size len=VARSIZE_ANY_EXHDR(v), at=4;
 unsigned char flags;
 Coordinates c;
 memset(box,0,sizeof(*box));
 if (len<4) return;
 flags=p[3];
 if ((flags&0xc0)!=0x40 || (flags&0x18)) return;
 if (flags&0x20)
 {
  uint64 ext;
  if (len-at<8) return;
  memcpy(&ext,p+at,8); at+=8;
  if (ext&~UINT64CONST(1)) return;
 }
 c=(Coordinates){.data=p,.len=len,.dims=2+!!(flags&1)+!!(flags&2),.z=!!(flags&1),.box=box};
 if (flags&4) at+=2*c.dims*sizeof(float);
 c.at=at;
 box->valid=geometry(&c,0) && c.any && c.at==c.len;
}

static int
operation(const VexecKernelDecl *decl)
{
 static const char *const names[]={"geometry_overlaps_3d","geometry_contains_3d","geometry_contained_3d","geometry_same_3d"};
 for (int i=0;i<4;i++) if (!strcmp(decl->name,names[i])) return i;
 return -1;
}

static bool
compare(const ExactBox *a,const ExactBox *b,int op,bool *answer)
{
 if (!a->valid || !b->valid) return false;
 if (op==2) { const ExactBox *tmp=a; a=b; b=tmp; }
 *answer=true;
 for (int d=0;d<3;d++)
 {
  bool match=op==0 ? a->min[d]<=b->max[d] && b->min[d]<=a->max[d] :
             op==3 ? FPeq(a->min[d],b->min[d]) && FPeq(a->max[d],b->max[d]) :
                     a->min[d]<=b->min[d] && a->max[d]>=b->max[d];
  *answer &= match;
 }
 return true;
}

static bool supports(const VexecKernelDecl *d) { return operation(d)>=0; }

static void
evaluate(const VexecKernelDecl *d,int n,const VexecDecodedView *args,const uint64 *active,
         NullableDatum *results,uint64 *decided)
{
 int op=operation(d);
 for (int r=0;r<n;r++)
 {
  bool answer;
  if (!(active[r>>6]&(UINT64CONST(1)<<(r&63)))) continue;
  if (compare((const ExactBox *)((const char *)args[0].values+r*args[0].stride),
              (const ExactBox *)((const char *)args[1].values+r*args[1].stride),op,&answer))
  {
   results[r]=(NullableDatum){BoolGetDatum(answer),false};
   decided[r>>6]|=UINT64CONST(1)<<(r&63);
  }
 }
}

const VexecDecodedOps gs_box3d_ops={.value_size=sizeof(ExactBox),.decode=decode_exact,.supports=supports,.evaluate=evaluate};

const VexecDecodedOps *gs_decoded_for(const VexecKernelDecl *d)
{
 if (d->fn == gs_length_prefilter) return &gs_length_ops;
 return gs_metrics_ops.supports(d) ? &gs_metrics_ops : supports(d) ? &gs_box3d_ops : &gs_decoded_ops;
}

bool gs_box3d_safe(const VexecKernelDecl *d,const void *value) { return ((const ExactBox *)value)->valid; }

static void
pairs(const VexecKernelDecl *d,const void *probe,const void *build,int n,bool reverse,
      uint64 *matches,uint64 *known)
{
 const ExactBox *values=build;
 int op=operation(d);
 *matches=*known=0;
 for (int i=0;i<n;i++)
 {
  bool answer;
  if (compare(reverse?&values[i]:probe,reverse?probe:&values[i],op,&answer))
  {
   *known|=UINT64CONST(1)<<i;
   if (answer) *matches|=UINT64CONST(1)<<i;
  }
 }
}

VexecDecodedPairs gs_box3d_pairs(const VexecKernelDecl *d) { return supports(d)?pairs:NULL; }

static Datum
prefilter(FunctionCallInfo fcinfo,int op)
{
 ExactBox a,b;
 bool answer;
 decode_exact(PG_GETARG_DATUM(0),&a); decode_exact(PG_GETARG_DATUM(1),&b);
 if (compare(&a,&b,op,&answer)) PG_RETURN_BOOL(answer);
 ereturn(fcinfo->context,(Datum)0,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("exact BOX3D requires native evaluation")));
}
Datum gs_box3d_overlap(PG_FUNCTION_ARGS) { return prefilter(fcinfo,0); }
Datum gs_box3d_contains(PG_FUNCTION_ARGS) { return prefilter(fcinfo,1); }
Datum gs_box3d_within(PG_FUNCTION_ARGS) { return prefilter(fcinfo,2); }
Datum gs_box3d_same(PG_FUNCTION_ARGS) { return prefilter(fcinfo,3); }
