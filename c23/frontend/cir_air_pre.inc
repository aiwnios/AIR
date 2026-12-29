/* Native and LLVM lowering own the same core AirFunction arrays; their
   front-end state, assembler and ABI-specific extras are disposed separately. */
static void cir_air_free_lowered_core(AirFunction *f) {
  free(f->v);free(f->block);free(f->vars);free(f->calls);free(f->call_args);
  free(f->param_f64);free(f->param_restrict);free((void *)f->param_stack);
  free(f->switches);free(f->switch_cases);
}

/* Private native AOT experiment. A true two-input join: the expression is
 * already available at one predecessor, not the other. Both flow solely to
 * the join. Keep one result in an addressless AirVar, never a source object.
 * No general edge splitting, memory value numbering, or speculative loads. */
#include "air/block_flow.h"
enum { PRE_BLOCKS=24, PRE_VALUES=256, PRE_VARS=64, PRE_SEARCH=2048 };
typedef struct { unsigned entry, present, missing, old, join; } CirAirPre;
static bool pre_binary(AirOp op) {
  return op==AIR_MUL||op==AIR_ADD||op==AIR_SUB||op==AIR_AND||op==AIR_OR||op==AIR_XOR;
}
static bool pre_leaf_eq(const AirValue *x,const AirValue *y) {
  return x->op==y->op && x->type==y->type && x->imm==y->imm && !x->aux && !y->aux;
}
static bool pre_match(const AirFunction *f,const AirValue *x,const AirValue *y) {
  if(y->op!=x->op||y->type!=x->type||y->aux)return false;
  const AirValue *a=f->v+x->a,*b=f->v+x->b,*c=f->v+y->a,*d=f->v+y->b;
  return (pre_leaf_eq(a,c)&&pre_leaf_eq(b,d)) ||
    (x->op!=AIR_SUB&&pre_leaf_eq(a,d)&&pre_leaf_eq(b,c));
}
static bool pre_plain(const AirValue *v) {
  switch(v->op){
  case AIR_NOP:case AIR_ARG:case AIR_IMM:case AIR_COPY:case AIR_VSET:case AIR_VGET:
  case AIR_FRAME_ADDR:case AIR_NEG:case AIR_BNOT:case AIR_ZERO:case AIR_ZEXT:case AIR_SEXT:
  case AIR_ICMP:case AIR_SELECT:case AIR_SHL:case AIR_SHR:case AIR_SAR:return true;
  case AIR_LOAD:case AIR_STORE:return !air_mem_is_volatile(v)&&!air_mem_has_unknown_mode(v);
  default:return pre_binary(v->op);
  }
}
static bool pre_search(const AirFunction *f,CirAirPre *plan,const AirCfg *cfg,
                       const uint64_t *pred,const unsigned *sets,const unsigned *writer,
                       const AirFlow *wide){
  unsigned budget=wide?PRE_SEARCH+4*f->nv:PRE_SEARCH;
  for(unsigned j=1;j<f->nb;j++){
    unsigned p[2];
    uint64_t allowed=0;
    if(wide){
      if(wide->roff[j+1]-wide->roff[j]!=2||wide->cyclic[j]||!wide->reachable[j])continue;
      p[0]=wide->from[wide->roff[j]];p[1]=wide->from[wide->roff[j]+1];
      if(p[0]==p[1]||wide->off[p[0]+1]-wide->off[p[0]]!=1||
         wide->off[p[1]+1]-wide->off[p[1]]!=1)continue;
    }else{
      uint64_t pp=pred[j];if(__builtin_popcountll(pp)!=2)continue;
      p[0]=air_cfg_take(&pp);p[1]=air_cfg_take(&pp);
      allowed=air_cfg_dominator_chain(cfg,p[0])&air_cfg_dominator_chain(cfg,p[1])&
        ~(air_cfg_bit(p[0])|air_cfg_bit(p[1]));
      uint64_t e0,e1;
      if(!allowed||!air_cfg_successors(f,p[0],&e0)||!air_cfg_successors(f,p[1],&e1)||
         e0!=air_cfg_bit(j)||e1!=e0)continue;
    }
    for(unsigned i=f->block[j].start;i<f->block[j].end;i++){
      const AirValue *x=f->v+i;
      /* Nothing with observable state or a potential fault may intervene
       * between the chosen incoming edge and the original computation. */
      if(x->op==AIR_LOAD||x->op==AIR_STORE||x->op==AIR_CALL)break;
      if(!pre_binary(x->op)||x->aux||(x->type!=AIR_U64&&x->type!=AIR_I64))continue;
      const AirValue *leaf[2]={f->v+x->a,f->v+x->b};
      bool ok=true;
      for(unsigned n=0;n<2;n++){
        const AirValue *l=leaf[n];
        /* Variable reads must be of the very same immutable word on BOTH
         * edges. Literal identities/offsets gain nothing from a new home. */
        if(l->op!=AIR_VGET||l->type!=x->type||l->aux||
           f->vars[l->imm].type!=l->type){ok=false;break;}
        if(wide){
          unsigned def=writer[l->imm];
          if(!def){ok=false;break;}
          unsigned k=wide->block[def-1];
          if(k==p[0]||k==p[1]||!air_flow_dominates(wide,k,p[0])||
             !air_flow_dominates(wide,k,p[1]))ok=false;
        }else if(sets[l->imm]!=1||!(allowed&air_cfg_bit(writer[l->imm])))ok=false;
      }
      if(!ok||leaf[0]->imm==leaf[1]->imm)continue;
      unsigned old[2]={UINT_MAX,UINT_MAX};
      for(unsigned side=0;side<2;side++)for(unsigned n=f->block[p[side]].start;n<f->block[p[side]].end;n++){
        if(!budget--)return false;
        if(pre_match(f,x,f->v+n))old[side]=n;
      }
      if((old[0]==UINT_MAX)==(old[1]==UINT_MAX))continue;
      unsigned s=old[0]==UINT_MAX;
      *plan=(CirAirPre){j,p[s],p[!s],old[s],i};return true;
    }
  }
  return false;
}
static bool pre_small_plan(const AirFunction *f,CirAirPre *plan) {
  if(f->nb<4||f->nb>PRE_BLOCKS||f->nv>PRE_VALUES||!f->nvars||f->nvars>=PRE_VARS||
     f->ncalls||f->nasms||f->nswitches||f->npins||f->is_vararg||f->has_setjmp||
     f->ncir_hazard_certs||f->block_counts||f->branch_prob||f->x64_cfi||f->x64_debug||
     !air_valid(f))return false;
  AirCfg cfg;uint64_t pred[AIR_CFG_MAX_BLOCKS];
  if(!air_cfg_analyze_predecessors(f,&cfg,pred)||cfg.headers||
     cfg.reachable!=(UINT64_C(1)<<f->nb)-1)return false;
  unsigned sets[PRE_VARS]={0},writer[PRE_VARS]={0};
  for(unsigned k=0;k<f->nb;k++){
    const AirBlock *b=f->block+k;
    if(b->exit!=AIR_RET&&b->exit!=AIR_JNZ&&b->exit!=AIR_NEXT&&b->exit!=AIR_JMP)return false;
    for(unsigned i=b->start;i<b->end;i++){
      const AirValue *v=f->v+i;
      if(!pre_plain(v))return false;
      if(v->op==AIR_VSET){sets[v->imm]++;writer[v->imm]=k;}
    }
  }
  return pre_search(f,plan,&cfg,pred,sets,writer,NULL);
}

static bool pre_plan(const AirFunction *f,CirAirPre *plan,AirFlow *g){
  if(f->nb<=PRE_BLOCKS&&f->nv<=PRE_VALUES&&f->nvars<PRE_VARS&&!f->ncalls&&!f->nswitches)
    return pre_small_plan(f,plan);
  if(!g||!air_flow_enabled()||f->nb<4||!f->nvars)return false;
  bool ok=false;
  AirValueId *writer=NULL;
  if(f->nv>AIR_MAX_VALUES-5||f->nvars>=AIR_MAX_VALUES||!air_flow_prepare(f,g))goto done;
  for(unsigned i=0;i<f->nv;i++)
    if((!pre_plain(f->v+i)&&f->v[i].op!=AIR_CALL)||f->v[i].symbol_kind)goto done;
  writer=calloc(f->nvars,sizeof *writer);
  if(!writer)goto done;
  air_flow_writers(f,g,writer);
  ok=pre_search(f,plan,NULL,NULL,NULL,writer,g);
done:
  free(writer);return ok;
}

/* Zero public ABI changes. The replacement arrays here belong to the C frontend;
 * build a verified replacement off to the side before exchanging ownership. */
static bool cir_air_simple_pre(AirFunction *f,CirAirPre *p,AirFlow *g){
  if(!pre_plan(f,p,g))return false;
  if(g)air_flow_free(g);
  unsigned local[PRE_VALUES],*map=f->nv>PRE_VALUES?malloc(f->nv*sizeof *map):local;
  if(!map)return false;
  AirFunction next=*f;
  next.callcap=f->ncalls;next.call_argcap=f->ncall_args;
  next.calls=f->ncalls?malloc(f->ncalls*sizeof *next.calls):NULL;
  next.call_args=f->ncall_args?malloc(f->ncall_args*sizeof *next.call_args):NULL;
  next.vcap=f->nv+5;next.v=calloc(next.vcap,sizeof *next.v);next.nv=0;
  next.bcap=f->nb;next.block=malloc(f->nb*sizeof *next.block);
  next.varcap=next.nvars=f->nvars+1;next.vars=malloc(next.nvars*sizeof *next.vars);
  if(!next.v||!next.block||!next.vars)goto reject;
  memcpy(next.vars,f->vars,f->nvars*sizeof *f->vars);
  const AirValue *expr=f->v+p->join;
  unsigned slot=f->nvars;
  next.vars[slot]=(AirVar){.type=expr->type,.uses=3};
  for(unsigned k=0;k<f->nb;k++){
    const AirBlock *b=f->block+k; AirBlock *nb=next.block+k;
    *nb=*b;nb->start=next.nv;
    for(unsigned i=b->start;i<b->end;i++){
      AirValue v=f->v[i];int ar=air_arity(v.op);
      if(ar>0||(v.op==AIR_CALL&&!f->calls[v.aux].is_short))v.a=map[v.a];
      if(ar>1)v.b=map[v.b];
      if(ar>2)v.c=map[v.c];
      if(i==p->join)v=(AirValue){.op=AIR_VGET,.type=expr->type,.imm=slot,.line=v.line};
      map[i]=next.nv;next.v[next.nv++]=v;
    }
    if(k==p->missing||k==p->present){
      unsigned rhs;
      if(k==p->present)rhs=map[p->old];
      else{
        unsigned a=next.nv;next.v[next.nv++]=f->v[expr->a];
        unsigned bidx=next.nv;next.v[next.nv++]=f->v[expr->b];
        next.vars[f->v[expr->a].imm].uses++;next.vars[f->v[expr->b].imm].uses++;
        AirValue x=*expr;x.a=a;x.b=bidx;rhs=next.nv;next.v[next.nv++]=x;
      }
      next.v[next.nv++]=(AirValue){.op=AIR_VSET,.type=expr->type,.imm=slot,.a=rhs,.line=expr->line};
    }
    nb->end=next.nv;if(air_exit_has_value(b->exit))nb->result=map[b->result];
  }
  if((f->ncalls&&!next.calls)||(f->ncall_args&&!next.call_args))goto reject;
  for(unsigned j=0;j<f->ncalls;j++){
    next.calls[j]=f->calls[j];
    if(next.calls[j].has_vargc_val)next.calls[j].vargc_val=map[f->calls[j].vargc_val];
  }
  for(unsigned j=0;j<f->ncall_args;j++){
    next.call_args[j]=f->call_args[j];
    if(f->call_args[j].val<f->nv)next.call_args[j].val=map[f->call_args[j].val];
  }
  if(next.nv!=f->nv+5||!air_valid(&next))goto reject;
  if(map!=local)free(map);
  free(f->calls);free(f->call_args);
  free(f->v);free(f->block);free(f->vars);*f=next;return true;
reject:
  if(map!=local)free(map);
  free(next.calls);free(next.call_args);
  free(next.v);free(next.block);free(next.vars);return false;
}
