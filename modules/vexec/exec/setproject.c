/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* A literal SRF and its pure projection, certified by a kernel pack.
 * Keep the native input plan for dependencies and execution-time fallback. */
#include "postgres.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "nodes/makefuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "parser/parsetree.h"
#include "utils/memutils.h"
#include "vexec.h"
#include "vexec_kernels.h"
#include "pg_otel_probe_api.h"
#include "exec/exec.h"
#include "plan/plan.h"

typedef struct SetProjectState
{
 VexecNode node;
 const VexecSetProjection *routine;
 void *producer;
 PlanState *fallback;
 MemoryContext scratch;
 int row;
} SetProjectState;

static const VexecSetProjection *
find_routine(const char *name)
{
 const VexecKernelRegistry *reg=vexec_find_kernel_registry();
 if (!reg) return NULL;
 for (int i=0;i<reg->npacks;i++)
 {
  const VexecKernelPack *pack=reg->packs[i];
  if (pack->minor>=14 && VEXEC_KERNEL_PACK_HAS(pack,set_projection) &&
      pack->set_projection && !strcmp(pack->set_projection->name,name))
   return pack->set_projection;
 }
 return NULL;
}

static Plan *
set_plan(PlannerInfo *root,RelOptInfo *rel,CustomPath *path,List *target,List *clauses,List *children)
{
 CustomScan *scan=makeNode(CustomScan);
 Plan *child=linitial(children);
 scan->scan.plan.targetlist=copyObject(child->targetlist);
 scan->custom_scan_tlist=copyObject(child->targetlist);
 scan->scan.plan.lefttree=child;
 scan->custom_private=path->custom_private;
 scan->methods=vexec_set_project_methods();
 return &scan->scan.plan;
}

static Expr *
set_call(Path *path)
{
 if (IsA(path,ProjectionPath)) return set_call(((ProjectionPath *)path)->subpath);
 if (IsA(path,SubqueryScanPath)) return set_call(((SubqueryScanPath *)path)->subpath);
 if (IsA(path,ProjectSetPath))
 {
  Expr *found=NULL;
  ListCell *lc;
  foreach(lc,path->pathtarget->exprs)
  {
   Expr *e=lfirst(lc);
   if (IsA(e,FuncExpr) && ((FuncExpr *)e)->funcretset)
   {
    if (found && !equal(found,e)) return NULL;
    found=e;
   }
  }
  return found;
 }
 return NULL;
}

Path *
vexec_set_project_path(PlannerInfo *root,Path *input,VexecPlanState *ps)
{
 static const CustomPathMethods methods={.CustomName="VecSetProject",.PlanCustomPath=set_plan};
 const VexecKernelRegistry *reg=vexec_find_kernel_registry();
 Expr *call;
 if (!reg || root->parse->commandType!=CMD_INSERT || !(call=set_call(input))) return NULL;
 for (int i=0;i<reg->npacks;i++)
 {
  const VexecKernelPack *pack=reg->packs[i];
  const VexecSetProjection *r;
  List *recipe=NULL;
  double rows,row_cost;
  CustomPath *cp;
  Cost run;
  if (pack->minor<14 || !VEXEC_KERNEL_PACK_HAS(pack,set_projection) ||
      !(r=pack->set_projection) || !r->plan(root->parse,root->processed_tlist,call,&recipe,&rows,&row_cost) ||
      (ps->mode!=VEXEC_MODE_FORCE && rows<vexec_min_rows)) continue;
  /* Correct the native SRF's generic estimate as well. A constant's
   * exact cardinality is evidence for both alternatives. */
  run=Max(0,input->total_cost-input->startup_cost)*rows/Max(1,input->rows);
  input->rows=rows;
  input->total_cost=input->startup_cost+run;
  cp=makeNode(CustomPath);
  cp->path.pathtype=T_CustomScan;
  cp->path.parent=input->parent;
  cp->path.pathtarget=input->pathtarget;
  cp->path.rows=rows;
  cp->path.disabled_nodes=input->disabled_nodes;
  cp->path.startup_cost=input->startup_cost+vexec_batch_setup_cost;
  cp->path.total_cost=cp->path.startup_cost+rows*row_cost;
  cp->custom_paths=list_make1(input);
  cp->custom_private=list_make2(makeString(pstrdup(r->name)),recipe);
  cp->methods=&methods;
  return &cp->path;
 }
 return NULL;
}

static VexecBatch *
next_batch(VexecNode *node)
{
 SetProjectState *s=(SetProjectState *)node;
 VexecBatch *out=node->out;
 Datum *values;
 bool *nulls;
 MemoryContext old;
 int n;
 vexec_batch_reset(out);
 vexec_batch_begin_rows(out);
 MemoryContextReset(s->scratch);
 old=MemoryContextSwitchTo(s->scratch);
 values=palloc(sizeof(Datum)*out->room*out->ncols);
 nulls=palloc0(sizeof(bool)*out->room*out->ncols);
 n=s->routine->next(s->producer,out->room,values,nulls);
 MemoryContextSwitchTo(old);
 for (int i=0;i<n;i++)
  vexec_batch_add_values(out,values+i*out->ncols,nulls+i*out->ncols);
 if (!n) return NULL;
 vexec_batch_apply_config(out,&node->layout);
 node->stats.rows_in+=n;
 return out;
}

static void
begin(CustomScanState *css,EState *estate,int flags)
{
 SetProjectState *s=(SetProjectState *)css;
 CustomScan *scan=(CustomScan *)css->ss.ps.plan;
 VexecType **types;
 TupleDesc desc=ExecGetResultType(&css->ss.ps);
 vexec_node_begin(&s->node,estate);
 s->routine=find_routine(strVal(linitial(scan->custom_private)));
 if (s->routine) s->producer=s->routine->begin(lsecond(scan->custom_private),s->node.mcxt);
 if (!s->producer)
 {
  s->node.row_input=true;
  s->fallback=ExecInitNode(outerPlan(scan),estate,flags);
  outerPlanState(css)=s->fallback;
  return;
 }
 types=palloc(sizeof(VexecType *)*desc->natts);
 for (int i=0;i<desc->natts;i++)
 {
  Form_pg_attribute a=TupleDescAttr(desc,i);
  types[i]=vexec_type_make(a->atttypid,a->atttypmod,a->attcollation);
 }
 s->node.out=vexec_batch_create(s->node.mcxt,desc->natts,types);
 s->node.next_out=next_batch;
 s->scratch=AllocSetContextCreate(s->node.mcxt,"set projection scratch",ALLOCSET_DEFAULT_SIZES);
}

static TupleTableSlot *
exec(CustomScanState *css)
{
 SetProjectState *s=(SetProjectState *)css;
 if (s->fallback) return ExecProcNode(s->fallback);
 if (!s->node.have_batch || s->row>=s->node.out->nrows)
 {
  if (!next_batch(&s->node)) return NULL;
  s->node.have_batch=true;
  s->row=0;
  s->node.stats.batches_out++;
 }
 vexec_batch_store_row(s->node.out,s->row++,css->ss.ps.ps_ResultTupleSlot);
 return css->ss.ps.ps_ResultTupleSlot;
}

static void
rescan(CustomScanState *css)
{
 SetProjectState *s=(SetProjectState *)css;
 if (s->fallback) ExecReScan(s->fallback);
 else s->routine->rescan(s->producer);
 vexec_node_rescan(&s->node);
 s->row=0;
}
static void end(CustomScanState *css)
{
 SetProjectState *s=(SetProjectState *)css;
 if (s->fallback) ExecEndNode(s->fallback);
 if (s->scratch) MemoryContextDelete(s->scratch);
 vexec_node_end(&s->node);
}
static void explain(CustomScanState *css,List *ancestors,ExplainState *es)
{
 SetProjectState *s=(SetProjectState *)css;
 ExplainPropertyText("Set Projection",s->routine?s->routine->name:"native fallback",es);
 ExplainPropertyBool("Batch Producer",s->producer!=NULL,es);
 if (es->analyze) ExplainPropertyInteger("Batches",NULL,s->node.stats.batches_out,es);
}
static const CustomExecMethods set_project_exec_methods = {
	.CustomName = "VecSetProject",
	.BeginCustomScan = begin,
	.ExecCustomScan = exec,
	.EndCustomScan = end,
	.ReScanCustomScan = rescan,
	.ExplainCustomScan = explain
};

static void
set_project_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	const SetProjectState *s = (const SetProjectState *) ps;

	attrs->add_bool(attrs, "vexec.set_project.batch_producer", s->producer != NULL);
	attrs->add_int(attrs, "vexec.batches_out", s->node.stats.batches_out);
}

void
vexec_set_project_report_install(void)
{
	pg_otel_probe_register_node_reporter(&set_project_exec_methods, set_project_report,
										 PG_OTEL_PROBE_ABORT_SAFE);
}

static Node *create(CustomScan *scan)
{
 SetProjectState *s=palloc0(sizeof(*s));
 NodeSetTag(s,T_CustomScanState);
 s->node.kind=VEXEC_NODE_RESULT;
 s->node.css.methods=&set_project_exec_methods;
 return (Node *)s;
}
const CustomScanMethods *vexec_set_project_methods(void)
{
 static const CustomScanMethods methods={.CustomName="VecSetProject",.CreateCustomScanState=create};
 return &methods;
}
