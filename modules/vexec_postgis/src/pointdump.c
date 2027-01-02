/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Constant MultiPoint -> dump path[1], AsText(precision) -> geometry.
 * Emit final typed columns in batches. Retain the native WKT formatter for
 * exact decimal rounding; parse its finite POINT output directly. Other
 * output keeps the native input function as execution-time fallback. */
#include "postgres.h"
#include <math.h>
#include "access/htup_details.h"
#include "catalog/dependency.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_extension.h"
#include "catalog/pg_language_d.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type_d.h"
#include "commands/extension.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/plancat.h"
#include "parser/parsetree.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"
#include "varatt.h"
#include "vexec_kernels.h"
#include "decoded.h"

typedef struct PointDump
{
 const unsigned char *data;
 Size at, stride;
 uint32 count, position;
 uint8 srid[3], flags;
 int precision;
 Oid idtype, ioparam;
 FmgrInfo text, input;
} PointDump;

static bool
native_function(Oid fn,Oid extension,const char *name,const char *symbol,int nargs)
{
 HeapTuple t;
 Form_pg_proc p;
 Datum d;
 bool ok,missing;
 if (needs_fmgr_hook || getExtensionOfObject(ProcedureRelationId,fn)!=extension) return false;
 t=SearchSysCache1(PROCOID,ObjectIdGetDatum(fn));
 if (!HeapTupleIsValid(t)) return false;
 p=(Form_pg_proc)GETSTRUCT(t);
 ok=p->prolang==ClanguageId && !p->prosecdef && p->pronargs==nargs &&
    !strcmp(NameStr(p->proname),name) && p->provolatile==PROVOLATILE_IMMUTABLE;
 d=SysCacheGetAttr(PROCOID,t,Anum_pg_proc_proconfig,&missing);
 ok &= missing;
 d=SysCacheGetAttr(PROCOID,t,Anum_pg_proc_prosrc,&missing);
 ok &= !missing && !strcmp(TextDatumGetCString(d),symbol);
 d=SysCacheGetAttr(PROCOID,t,Anum_pg_proc_probin,&missing);
 ok &= !missing && !strcmp(TextDatumGetCString(d),"$libdir/postgis-3");
 ReleaseSysCache(t);
 return ok && object_aclcheck(ProcedureRelationId,fn,GetUserId(),ACL_EXECUTE)==ACLCHECK_OK;
}

static bool
version(Oid extension)
{
 HeapTuple t=SearchSysCache1(EXTENSIONOID,ObjectIdGetDatum(extension));
 bool missing,ok;
 char *v;
 if (!HeapTupleIsValid(t)) return false;
 v=TextDatumGetCString(SysCacheGetAttr(EXTENSIONOID,t,Anum_pg_extension_extversion,&missing));
 ok=!missing && (!strcmp(v,"3.7.0") || !strcmp(v,"3.7.0rc2"));
 ReleaseSysCache(t);
 return ok;
}

static bool
multipoint(Const *literal,PointDump *s)
{
 struct varlena *v;
 const unsigned char *p;
 Size len,at=4,stride;
 uint32 type,n;
 uint8 flags;
 if (literal->constisnull) return false;
 v=PG_DETOAST_DATUM_PACKED(literal->constvalue);
 p=(const unsigned char *)VARDATA_ANY(v); len=VARSIZE_ANY_EXHDR(v);
 if (len<4) return false;
 flags=p[3];
 if ((flags&0xfc)!=0x40 && (flags&0xfc)!=0x44) return false;
 stride=8+(2+!!(flags&1)+!!(flags&2))*sizeof(double);
 if (flags&4) at+=2*(2+!!(flags&1)+!!(flags&2))*sizeof(float);
 if (at>len || len-at<8) return false;
 memcpy(&type,p+at,4); memcpy(&n,p+at+4,4); at+=8;
 if (type!=4 || n>(len-at)/stride || n*stride!=len-at) return false;
 for (uint32 i=0;i<n;i++)
 {
  uint32 child,count;
  const unsigned char *point=p+at+i*stride;
  memcpy(&child,point,4); memcpy(&count,point+4,4);
  if (child!=1 || count!=1) return false;
  for (Size j=8;j<stride;j+=sizeof(double))
  {
   double coordinate;
   memcpy(&coordinate,point+j,sizeof(double));
   if (!isfinite(coordinate) || fabs(coordinate)>1e15) return false;
  }
 }
 s->data=p; s->at=at; s->stride=stride; s->count=n; s->flags=flags&~4;
 memcpy(s->srid,p,3);
 return true;
}

static bool
bindings(List *recipe,Oid *input,Oid *ioparam)
{
 Const *geometry=linitial_node(Const,recipe);
 Oid ext=get_extension_oid("postgis",true);
 Oid dump=(Oid)intVal(lsecond(recipe)),text=(Oid)intVal(lthird(recipe));
 if (!OidIsValid(ext) || !version(ext) || getExtensionOfObject(TypeRelationId,geometry->consttype)!=ext ||
     !native_function(dump,ext,"st_dumppoints","LWGEOM_dumppoints",1) ||
     !native_function(text,ext,"st_astext","LWGEOM_asText",2)) return false;
 *input=(Oid)intVal(list_nth(recipe,5));
 *ioparam=InvalidOid;
 return native_function(*input,ext,"geometry","parse_WKT_lwgeom",1) &&
  ((Oid)intVal(list_nth(recipe,4))!=INT8OID ||
   object_aclcheck(ProcedureRelationId,F_INT8_INT4,GetUserId(),ACL_EXECUTE)==ACLCHECK_OK);
}

static bool
scalar_query(Query *q)
{
 return !q->hasAggs && !q->hasWindowFuncs && !q->hasSubLinks && !q->hasRowSecurity &&
  !q->cteList && !q->setOperations && !q->groupClause && !q->distinctClause &&
  !q->sortClause && !q->havingQual && !q->limitCount && !q->limitOffset && !q->rowMarks &&
  q->jointree && !q->jointree->quals;
}

static bool
plan(Query *q,List *target,Expr *setcall,List **recipe,double *rows,double *row_cost)
{
 RangeTblRef *ref;
 RangeTblEntry *rte;
 Query *sub;
 FieldSelect *pathfield,*geomfield;
 FuncExpr *dump,*text,*cast;
 SubscriptingRef *index;
 Node *id,*geo;
 Const *literal,*precision;
 Oid idtype,input,ioparam;
 PointDump source={0};
 QualCost cost={0,0};
 if (q->commandType!=CMD_INSERT || !scalar_query(q) || list_length(q->jointree->fromlist)!=1 ||
     !IsA(linitial(q->jointree->fromlist),RangeTblRef) || list_length(target)!=2) return false;
 ref=linitial_node(RangeTblRef,q->jointree->fromlist);
 rte=rt_fetch(ref->rtindex,q->rtable);
 if (rte->rtekind!=RTE_SUBQUERY || rte->security_barrier) return false;
 sub=rte->subquery;
 if (!scalar_query(sub) || sub->jointree->fromlist || list_length(sub->targetList)!=2) return false;
 id=(Node *)linitial_node(TargetEntry,target)->expr;
 geo=(Node *)lsecond_node(TargetEntry,target)->expr;
 idtype=exprType(id);
 if (idtype==INT8OID && IsA(id,FuncExpr) && ((FuncExpr *)id)->funcid==F_INT8_INT4 &&
     list_length(((FuncExpr *)id)->args)==1) id=linitial(((FuncExpr *)id)->args);
 if (!IsA(id,SubscriptingRef) || !IsA(geo,FuncExpr)) return false;
 index=(SubscriptingRef *)id;
 if (index->refassgnexpr || index->reflowerindexpr || list_length(index->refupperindexpr)!=1 ||
     !IsA(linitial(index->refupperindexpr),Const) ||
     ((Const *)linitial(index->refupperindexpr))->constisnull ||
     ((Const *)linitial(index->refupperindexpr))->consttype!=INT4OID ||
     DatumGetInt32(((Const *)linitial(index->refupperindexpr))->constvalue)!=1 ||
     !IsA(index->refexpr,Var) || (idtype!=INT4OID && idtype!=INT8OID)) return false;
 cast=(FuncExpr *)geo;
 if (list_length(cast->args)!=1 || !IsA(linitial(cast->args),FuncExpr)) return false;
 text=linitial_node(FuncExpr,cast->args);
 if (list_length(text->args)!=2 || !IsA(linitial(text->args),Var) || !IsA(lsecond(text->args),Const)) return false;
 precision=lsecond_node(Const,text->args);
 if (precision->constisnull || precision->consttype!=INT4OID ||
     DatumGetInt32(precision->constvalue)<0 || DatumGetInt32(precision->constvalue)>15) return false;
 if (((Var *)index->refexpr)->varno!=ref->rtindex || ((Var *)index->refexpr)->varattno!=1 ||
     ((Var *)linitial(text->args))->varno!=ref->rtindex || ((Var *)linitial(text->args))->varattno!=2) return false;
 id=(Node *)linitial_node(TargetEntry,sub->targetList)->expr;
 if (!IsA(id,FieldSelect) || !IsA(lsecond_node(TargetEntry,sub->targetList)->expr,FieldSelect)) return false;
 pathfield=(FieldSelect *)id;
 geomfield=(FieldSelect *)lsecond_node(TargetEntry,sub->targetList)->expr;
 if (pathfield->fieldnum!=1 || geomfield->fieldnum!=2 || !equal(pathfield->arg,geomfield->arg) ||
     !IsA(pathfield->arg,FuncExpr)) return false;
 dump=(FuncExpr *)pathfield->arg;
 if (!IsA(setcall,FuncExpr) || ((FuncExpr *)setcall)->funcid!=dump->funcid) return false;
 dump=(FuncExpr *)setcall;
 if (!dump->funcretset || list_length(dump->args)!=1 || !IsA(linitial(dump->args),Const)) return false;
 literal=linitial_node(Const,dump->args);
 if (literal->consttype!=cast->funcresulttype || !multipoint(literal,&source)) return false;
 *recipe=list_make5(copyObject(literal),makeInteger(dump->funcid),makeInteger(text->funcid),
                    copyObject(precision),makeInteger(idtype));
 *recipe=lappend(*recipe,makeInteger(cast->funcid));
 if (!bindings(*recipe,&input,&ioparam)) return false;
 *rows=source.count;
 add_function_cost(NULL,text->funcid,NULL,&cost);
 add_function_cost(NULL,cast->funcid,NULL,&cost);
 *row_cost=cost.per_tuple+3*cpu_operator_cost;
 return true;
}

static void *
begin(List *recipe,MemoryContext context)
{
 PointDump *s;
 Oid input,ioparam;
 MemoryContext old;
 if (!bindings(recipe,&input,&ioparam)) return NULL;
 old=MemoryContextSwitchTo(context);
 s=palloc0(sizeof(*s));
 if (!multipoint(linitial_node(Const,recipe),s)) { MemoryContextSwitchTo(old); return NULL; }
 s->precision=DatumGetInt32(((Const *)list_nth(recipe,3))->constvalue);
 s->idtype=(Oid)intVal(list_nth(recipe,4)); s->ioparam=ioparam;
 fmgr_info((Oid)intVal(lthird(recipe)),&s->text); fmgr_info(input,&s->input);
 InvokeFunctionExecuteHook((Oid)intVal(lsecond(recipe)));
 InvokeFunctionExecuteHook(s->text.fn_oid); InvokeFunctionExecuteHook(input);
 if (s->idtype==INT8OID) InvokeFunctionExecuteHook(F_INT8_INT4);
 MemoryContextSwitchTo(old);
 return s;
}

static bool
point_from_wkt(PointDump *s,Datum wkt,Datum *result)
{
 struct varlena *text_value=(struct varlena *)DatumGetPointer(wkt);
 const char *at=VARDATA_ANY(text_value),*end=at+VARSIZE_ANY_EXHDR(text_value);
 double coordinates[4];
 int dimensions=2+!!(s->flags&1)+!!(s->flags&2),flags=0;
 struct varlena *out;
 unsigned char *p;
 uint32 type=1,count=1;
 if (end-at<7 || memcmp(at,"POINT",5)) return false;
 at+=5;
 while (at<end && *at==' ') at++;
 if (at<end && *at=='Z') { flags|=1; at++; }
 if (at<end && *at=='M') { flags|=2; at++; }
 if (flags!=(s->flags&3)) return false;
 while (at<end && *at==' ') at++;
 if (at==end || *at++!='(') return false;
 for (int i=0;i<dimensions;i++)
 {
  const char *start;
  char number[96],*parsed;
  Size length;
  while (at<end && *at==' ') at++;
  start=at;
  while (at<end && *at!=' ' && *at!=')') at++;
  length=at-start;
  if (!length || length>=sizeof(number)) return false;
  memcpy(number,start,length); number[length]='\0';
  /* PostGIS 3.7's WKT lexer uses atof on this same numeric token.
   * strtod has the same conversion, with an end pointer for validation;
   * underflow, signed zero and the current numeric locale are retained. */
  coordinates[i]=strtod(number,&parsed);
  if (parsed!=number+length || !isfinite(coordinates[i])) return false;
  if (i+1<dimensions && (at==end || *at!=' ')) return false;
 }
 while (at<end && *at==' ') at++;
 if (at==end || *at++!=')' || at!=end) return false;
 out=palloc0(16+dimensions*sizeof(double));
 SET_VARSIZE(out,16+dimensions*sizeof(double));
 p=(unsigned char *)VARDATA(out);
 /* WKT deliberately has no SRID. Normal v2 points have no cached box. */
 p[3]=0x40|flags;
 memcpy(p+4,&type,4); memcpy(p+8,&count,4);
 memcpy(p+12,coordinates,dimensions*sizeof(double));
 *result=PointerGetDatum(out);
 return true;
}

static int
next(void *state,int capacity,Datum *values,bool *nulls)
{
 PointDump *s=state;
 int n=Min((uint32)capacity,s->count-s->position);
 struct varlena *point;
 unsigned char *p;
 if (!n) return 0;
 point=palloc(8+s->stride);
 SET_VARSIZE(point,8+s->stride);
 p=(unsigned char *)VARDATA(point);
 memcpy(p,s->srid,3); p[3]=s->flags;
 for (int i=0;i<n;i++)
 {
  Datum wkt_value,geometry;
  CHECK_FOR_INTERRUPTS();
  memcpy(p+4,s->data+s->at+(Size)s->position*s->stride,s->stride);
  wkt_value=FunctionCall2Coll(&s->text,InvalidOid,PointerGetDatum(point),Int32GetDatum(s->precision));
  if (!point_from_wkt(s,wkt_value,&geometry))
   geometry=FunctionCall1Coll(&s->input,InvalidOid,wkt_value);
  values[2*i]=s->idtype==INT8OID ? Int64GetDatum((int64)s->position+1) : Int32GetDatum(s->position+1);
  values[2*i+1]=geometry;
  s->position++;
 }
 return n;
}
static void rescan(void *state) { ((PointDump *)state)->position=0; }
const VexecSetProjection gs_point_dump={.name="PostGIS point dump with WKT round trip",
 .plan=plan,.begin=begin,.next=next,.rescan=rescan};
