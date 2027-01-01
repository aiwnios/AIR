/* Native scalar SSA residency. The selector still consumes block-local AIR,
 * but the identity bank is born on scheduled AirCross, before its adapter.
 * A transport read, defining store or phi write is not another allocno.
 * Selection/liveness fills positions of those identities; edges remain
 * simultaneous uses/defs until physical binding. */
#pragma once
#include "x64_ra_place.h"
#include "x64_ra_transfer.h"
typedef struct { unsigned edge,ord,block,target,lo,hi; } X64RaEdge;
typedef struct { unsigned b,end,next; } X64RaUse;
typedef struct {unsigned edge,ord,row,head,proof,reload,established;} X64RaSite;
typedef struct {unsigned child,next,source;} X64RaCut;
typedef struct {unsigned operand,next;} X64RaLaneUse;
typedef struct {unsigned producer,consumer;uint8_t units,phase,edge,lane;} X64RaOperand;
typedef struct {
  AirCross *x; AirCrossLower *l;
  X64RaBinding bind; X64RaBank bank; X64RegionFreq freq;
  void *shape_slab; /* one owner for fixed selected-shape arrays; otherwise individual allocations */
  unsigned cap,shape_cap,regions,materialized,dead_phis,paired_moves,paired_edges,opaque,frames,extra; /* one-based object spaces */
  unsigned *read_count,*read_units,*read_end,*until,*canonical,*view_end;uint8_t *edge_read;
  X64RaOperand *operand;unsigned noperand,coperand;
  unsigned *write_seg,*transfer_src,*transfer_seg,*fixed_head,*web,ntransfer,nwebs;X64RaLaneUse *lane_use;
  unsigned *home,*map,*var,*which,*def,*uses,*start,*end,*stamp,*queue;
  unsigned *entry_head,*entry_next,*entry_mark,*phi_region;
  uint8_t *only_region;unsigned islands,island_reads,primed,eclipsed;
  unsigned *edge_of,*pb,*roff,*from,*freq_at,*first,*count;
  float *scaled_freq;
  X64RaUse *use; unsigned nu,ucap;
  X64RaEdge *edge;unsigned ne,ecap;
  unsigned *original_edge,*ordinal;X64RaSite *site;X64RaCut *cut,*proof;unsigned ncut,ccut,nproof,cproof;
  uint8_t *loop_required;unsigned loop_pieces,loop_reads,loop_entries;
  uint8_t *selected_demand,*parallel_call;
  unsigned *bar_pos,*bar_g,*bar_x,*bar_id,nbars,lastarg[2][16];
  uint64_t frame_bits; unsigned frame_weight[X64_FRAME_WORDS],nf;
  int32_t frame_off[X64_FRAME_WORDS];
  uint16_t mask[2]; int trace;
} X64Ra;
static inline unsigned x64ra_at(unsigned b,unsigned i){return 4u*(i+2u*b);}
static inline unsigned x64ra_w(const X64Ra *p,unsigned b){return p->freq_at[b];}
static inline unsigned x64ra_var_obj(const X64Ra *p,unsigned vi,unsigned vid){
  return p->web&&p->web[vi]?p->web[vi]:p->var[vid];
}
/* Shape arrays are fixed after allocation; no member is reallocated or
 * escapes the per-function plan. Keep the existing heterogeneous typed
 * SoA views, with exactly one ownership declaration for sizing/freeing. */
#define X64RA_SHAPE_FIELDS(X) \
  X(read_count,f->nv) X(read_units,f->nv) X(read_end,f->nv) X(edge_read,f->nv) X(until,f->nv) \
  X(write_seg,f->nv) X(transfer_src,f->nv) X(transfer_seg,f->nv) X(web,f->nv) \
  X(map,f->nv) X(var,f->nvars) X(which,N) X(def,N) X(uses,N) X(start,N) \
  X(first,N) X(count,N) X(end,f->nb) X(stamp,f->nb) X(queue,f->nb) \
  X(pb,f->nv) X(edge_of,f->nv) X(bind.skip,f->nv) X(bind.bridge_head,f->nv) \
  X(parallel_call,f->nv) X(bar_pos,f->nv) X(bar_id,f->nv) X(bar_g,f->nv) X(bar_x,f->nv) \
  X(bind.index,f->nb) X(bind.length,f->nb) X(bind.in_index,f->nb) X(bind.in_length,f->nb) \
  X(use,p->ucap)
static inline void x64ra_free(X64Ra *p) {
  if(p->shape_slab)free(p->shape_slab);
  else {
#define RA_FREE(field,n) free(p->field);
    X64RA_SHAPE_FIELDS(RA_FREE)
#undef RA_FREE
  }
  free(p->fixed_head);free(p->lane_use);free(p->canonical);free(p->view_end);free(p->operand);
  free(p->home);free(p->roff);free(p->from);free(p->freq_at);free(p->scaled_freq);
  free(p->phi_region);free(p->only_region);free(p->entry_head);free(p->entry_next);free(p->entry_mark);
  free(p->original_edge);free(p->ordinal);free(p->site);free(p->cut);free(p->proof);free(p->loop_required);
  free(p->selected_demand);free(p->edge);free(p->bind.bridge);free(p->bank.prices);free(p->bind.steps);
  free(p->bank.obj);free(p->bank.seg);free(p->bank.link);free(p->bank.fixed);x64_region_freq_free(&p->freq);*p=(X64Ra){0};
}
static int x64ra_home(X64Ra *p,unsigned id) {
  AirCross *x=p->x;AirCrossLower *l=p->l;
  if(!id||id>x->max_id)return 0;
  if(air_cross_literal(x,id)||x->value[id].home)return 1;
  unsigned h=l->nlocations++;
  l->regs[h]=-1;l->locations[h]=(AirVar){.type=x->value[id].type,.vec_bytes=x->value[id].bytes};
  p->home[h]=id;x->value[id].home=h+1;return 1;
}
static int x64ra_edge_stage(AirCrossLower *l,unsigned e,unsigned ord,unsigned b,unsigned t,void *ctx) {
  X64Ra *p=ctx;
  if(p->ne==p->ecap){
    unsigned nc=p->ecap?2u*p->ecap:16u;
    X64RaEdge *q=realloc(p->edge,(size_t)nc*sizeof *q);
    if(!q)return -1;
    p->edge=q;p->ecap=nc;
  }
  unsigned lo=l->out.nv;
  air_cross_copies(l,e,ord);
  p->edge[p->ne++]=(X64RaEdge){e,ord,b,t,lo,l->out.nv};
  return l->overflow?-1:1;
}
static unsigned x64_cross_key(const AirCrossValue *d) {
  return d->bytes ? AIR_TYPE_COUNT + (d->bytes == 16 ? 0 : d->bytes == 32 ? 1 : 2) : d->type;
}
static unsigned x64_cross_root(AirCross *x, unsigned id) {
  while (x->value[id].root != id) {
    unsigned next = x->value[id].root;
    x->value[id].root = x->value[next].root;
    id = next;
  }
  return id;
}
static int x64_cross_collapse(AirCross *x) {
  unsigned changed;
  do {
    changed = 0;
    for (unsigned p = 1; p <= x->np; p++) {
      AirCrossPhi *phi = x->phi + p;
      AirCrossValue *d = x->value + phi->id;
      if (d->root != phi->id) continue;
      if (!air_flow_charge(&x->budget, phi->count + 1)) return 0;
      unsigned same = 0;
      for (unsigned j = 0; j < phi->count; j++) {
        AirCrossInput *in = x->input + phi->first + j;
        unsigned id = x64_cross_root(x, in->value);
        if (id == phi->id) continue;
        if (in->lhs || (same && id != same) ||
            x64_cross_key(x->value + id) != x64_cross_key(d)) {
          same = 0;
          break;
        }
        same = id;
      }
      if (same) {
        d->root = same;
        x->request->trivial++;
        changed++;
      }
    }
  } while (changed);
  for (unsigned i = 1; i <= x->f->nv; i++)
    x->value[i].root = x64_cross_root(x, i);
  for (unsigned i = 0; i < x->ni; i++) {
    AirCrossInput *in = x->input + i;
    in->value = x64_cross_root(x, in->value);
    if (in->lhs) {
      in->lhs = x64_cross_root(x, in->lhs);
      in->rhs = x64_cross_root(x, in->rhs);
    }
  }
  return 1;
}
#include "x64_ra_budget.h"
static int x64ra_prepare(X64Ra *p,AirCross *x,AirCrossLower *l) {
  const AirFunction *f=x->f;unsigned size=x->max_id+1u;
  if(!x64ra_fits_shape(f->nv,f->nb,f->nvars,0)||
     f->x64_gnu_setjmp||f->abi_profile||f->bc_fail_fn||
     x->graph.n!=f->nb)return 0;
  int has_elf_label=0;
  for(unsigned j=0;j<f->nasms;j++)if(air_x64_elf_label(f->asms+j))has_elf_label=1;
  if(has_elf_label&&!air_closed_elf_labels_after_valid(f,NULL))return 0;
  if(!x64_cross_collapse(x)||(!p->freq.consistent&&!x64_region_freq_build_mode(f,&x->graph,&p->freq,1)))return 0;
  static int ra_trace_cached=-1;
  int rt=__atomic_load_n(&ra_trace_cached,__ATOMIC_ACQUIRE);
  if(__builtin_expect(rt<0,0)){const char *tr=getenv("AIR_RA_TRACE");rt=tr?(tr[0]=='3'?3:tr[0]=='2'?2:1):0;__atomic_store_n(&ra_trace_cached,rt,__ATOMIC_RELEASE);}
  p->x=x;p->l=l;p->trace=rt;
  p->opaque=x->max_id+1u;p->frames=p->opaque+f->nvars;p->extra=p->frames+X64_FRAME_WORDS;
  /* Allocate true objects before making the block-local selector view. */
  /* Until now only an estimate was available. Charge actual expanded SSA
   * IDs and phi inputs before allocating the object bank; never wrap a
   * 32-bit capacity and leave the prior allocation intact on decline. */
  uint64_t capacity=(uint64_t)p->extra+2ull*f->nv+4ull*x->ni+16u;
  if(capacity+1u>(96ull<<20)/sizeof *p->bank.obj)return 0;
  unsigned n=(unsigned)capacity;
  p->bank.obj=calloc((size_t)n+1,sizeof *p->bank.obj);
  p->home=calloc(size,sizeof *p->home);
  l->regs=malloc((size_t)size*sizeof *l->regs);l->locations=calloc(size,sizeof *l->locations);
  if(!p->bank.obj||!p->home||!l->regs||!l->locations)return 0;
  p->cap=n; p->bank.n=p->extra-1;
  for(unsigned id=1;id<=x->max_id;id++){
    if(!x->live[id]||x->value[id].root!=id)continue;
    p->bank.obj[id].origin=id;p->bank.obj[id].cls=!!air_is_xmm_type(x->value[id].type);
    p->bank.obj[id].vec_bytes=x->value[id].bytes;
  }
  for(unsigned j=0;j<f->nvars;j++){X64RaObj *o=p->bank.obj+p->opaque+j;
    o->kind=1;o->origin=j;o->cls=!!air_is_xmm_type(f->vars[j].type);
    o->vec_bytes=(uint8_t)air_var_vec_bytes(&f->vars[j]);}
  for(unsigned j=0;j<X64_FRAME_WORDS;j++){p->bank.obj[p->frames+j].kind=2;p->bank.obj[p->frames+j].origin=j;}
  for(unsigned k=1;k<=x->np;k++){
    AirCrossPhi *phi=x->phi+k;
    if(x->value[phi->id].root!=phi->id)continue;
    if(!x64ra_home(p,phi->id))return 0;
    for(unsigned j=0;j<phi->count;j++){
      AirCrossInput *in=x->input+phi->first+j;
      unsigned src[3]={in->lhs?0:in->value,in->lhs,in->rhs};
      for(unsigned a=0;a<3;a++)if(src[a]&&!air_cross_local_input(x,in->pred,src[a])&&!x64ra_home(p,src[a]))return 0;
    }
  }
  for(unsigned i=0;i<f->nv;i++)if(x->live[i+1]&&f->v[i].op!=AIR_VSET){
    if(x->hoist_edge&&x->hoist_edge[i+1])continue;
    unsigned id=x->value[i+1].root;
    if((x->value[id].phi||x->value[id].block!=x->graph.block[i])&&!x64ra_home(p,id))return 0;
  }
  if(x->hoist_edge){
    for(unsigned i=0;i<f->nv;i++)if(x->hoist_edge[i+1]){
      unsigned hid=i+1u,he=x->hoist_edge[hid]-1u,pre=x->hoist_pre[he];
      int is_split=(x->graph.off[pre+1]-x->graph.off[pre]>1u);
      if(x->hoist_ext[hid]&&!x64ra_home(p,hid))return 0;
      const AirValue *v=f->v+i;
      int ar=air_arity(v->op);
      unsigned ops[3]={v->a,v->b,v->c};
      for(int k=0;k<ar;k++){
        unsigned r=x->value[ops[k]+1].root;
        if(air_cross_literal(x,r)||(r<=f->nv&&x->hoist_edge[r]==he+1u))continue;
        if(!is_split&&!x->value[r].phi&&x->value[r].block==pre)continue;
        if(!x64ra_home(p,r))return 0;
      }
    }
  }
  l->direct_edge=x64ra_edge_stage;l->direct_edge_ctx=p;
  return 1;
}
static unsigned x64ra_weight(float x) {
  if(!(x>0))return 0;if(x>=65536.f)return 1u<<26;
  unsigned w=(unsigned)(x*1024.f+.5f);return w?w:1;
}
/* Unprofiled static allocation weight: normalize each cyclic SCC so its
 * outermost loop header gets its depth weight (8^d) while preserving the
 * exact Markov/flow ratios across switch fan-out, branches, and inner loops.
 * Measured profiles always retain exact observed frequencies untouched. */
static float *x64ra_scale_freqs(const X64RegionFreq *rf,const AirFlow *g) {
  unsigned n=g->n;
  float *sf=calloc(n+1u,sizeof *sf);
  if(!sf)return NULL;
  if(rf->measured){
    for(unsigned b=0;b<n;b++)sf[b]=g->reachable[b]?x64_rf_block_freq(rf,b):0.f;
    return sf;
  }
  uint8_t *min_d=malloc(n+1u);
  float *base_f=calloc(n+1u,sizeof *base_f);
  if(!min_d||!base_f){free(min_d);free(base_f);free(sf);return NULL;}
  memset(min_d,255,n+1u);
  for(unsigned b=0;b<n;b++){
    if(!g->reachable[b]||!rf->depth[b])continue;
    unsigned c=g->component[b];
    if(rf->depth[b]<min_d[c])min_d[c]=rf->depth[b];
  }
  for(unsigned b=0;b<n;b++){
    if(!g->reachable[b]||!rf->depth[b])continue;
    unsigned c=g->component[b];
    if(rf->depth[b]==min_d[c]){
      float f=x64_rf_block_freq(rf,b);
      if(f>base_f[c])base_f[c]=f;
    }
  }
  for(unsigned b=0;b<n;b++){
    if(!g->reachable[b])continue;
    float f=x64_rf_block_freq(rf,b);
    if(!rf->depth[b]){sf[b]=f;continue;}
    unsigned c=g->component[b];
    float dw=x64_rf_depth_weight(rf->depth[b]);
    float bw=rf->branch_w?rf->branch_w[b]:1.f;
    float ratio=base_f[c]>0.f?(f/base_f[c]):1.f;
    if(ratio<0.25f)ratio=0.25f;
    else if(ratio>1.f)ratio=1.f;
    float s=dw*bw*ratio;
    if(f>s)s=f;
    if(s>4.f*dw)s=4.f*dw;
    sf[b]=s;
  }
  free(min_d);free(base_f);return sf;
}
/* Project the physical CSR onto the selector view. No new dominator, SCC,
 * switch-target, or synthetic-indirect analysis: split blocks subdivide one
 * exactly specified real edge. Keep reverse order and duplicate targets. */
static int x64ra_cfg(X64Ra *p,const AirFunction *f) {
  AirCrossLower *l=p->l;AirFlow *g=&p->x->graph;unsigned n=f->nb,ne=g->off[g->n];
  p->roff=calloc(n+1,sizeof *p->roff);p->from=calloc((size_t)2*ne+1,sizeof *p->from);
  p->freq_at=calloc(n,sizeof *p->freq_at);p->scaled_freq=x64ra_scale_freqs(&p->freq,g);
  unsigned *pos=malloc(n*sizeof *pos);
  p->original_edge=calloc(2ull*ne+1,sizeof *p->original_edge);p->ordinal=calloc(ne+1u,sizeof *p->ordinal);
  p->site=calloc(n,sizeof *p->site);p->loop_required=calloc(p->x->max_id+1u,1);
  if(!p->roff||!p->from||!p->freq_at||!p->scaled_freq||!pos||!p->original_edge||!p->ordinal||!p->site||!p->loop_required){free(pos);return 0;}
  for(unsigned b=0;b<g->n;b++)for(unsigned j=g->roff[b];j<g->roff[b+1];j++)p->ordinal[p->x->edge[j]]=j-g->roff[b];
  for(unsigned b=0;b<g->n;b++){
    unsigned nb=l->block_map[b];p->freq_at[nb]=x64ra_weight(p->scaled_freq[b]);
    for(unsigned e=g->off[b];e<g->off[b+1];e++){
      unsigned s=g->to[e],sb=l->block_map[s],mid=l->split_map[e];
      if(g->reachable[b]){++p->roff[sb+1];if(mid)++p->roff[mid+1];}
      if(mid)p->freq_at[mid]=x64ra_weight(p->scaled_freq[b]*p->freq.edge_share[e]);
    }
  }
  for(unsigned b=0;b<n;b++)p->roff[b+1]+=p->roff[b];
  memcpy(pos,p->roff,n*sizeof *pos);
  for(unsigned b=0;b<g->n;b++)if(g->reachable[b])for(unsigned e=g->off[b];e<g->off[b+1];e++){
    unsigned mid=l->split_map[e],nb=l->block_map[b],s=l->block_map[g->to[e]];
    unsigned row=pos[s]++,pred=mid?mid:nb;p->from[row]=pred;p->original_edge[row]=e+1;
    if(mid)p->from[pos[mid]++]=nb;
    const AirBlock *bb=f->block+pred;
    if((mid||g->off[b+1]==g->off[b]+1)&&
       (bb->exit==AIR_JMP?bb->target==s:bb->exit==AIR_NEXT&&s==pred+1)){
      if(p->site[pred].edge){if(p->trace>1)fprintf(stderr,"ssa-cfg dup site pred=%u old=%u new=%u\n",pred,p->site[pred].edge,e+1);free(pos);return 0;}
      p->site[pred]=(X64RaSite){.edge=e+1,.ord=p->ordinal[e]};
    }
  }
  for(unsigned j=0;j<p->ne;j++){
    const X64RaEdge *e=p->edge+j;
    if(e->block>=n||p->site[e->block].edge!=e->edge+1||p->site[e->block].ord!=e->ord){
      if(p->trace>1)fprintf(stderr,"ssa-cfg mismatch j=%u block=%u exit=%u target=%u site_e=%u want_e=%u site_o=%u want_o=%u\n",
        j,e->block,e->block<n?(unsigned)f->block[e->block].exit:99u,e->block<n?f->block[e->block].target:99u,
        e->block<n?p->site[e->block].edge:0u,e->edge+1,e->block<n?p->site[e->block].ord:0u,e->ord);
      free(pos);return 0;
    }
    p->site[e->block].row=j+1;
  }
  free(pos);return 1;
}
static int x64ra_use(X64Ra *p,unsigned id,unsigned b,unsigned end) {
  if(!id||id>p->bank.n||p->nu+1>=p->ucap)return 0;
  unsigned j=++p->nu;p->use[j]=(X64RaUse){b,end,p->first[id]};p->first[id]=j;return 1;
}
static int x64ra_lhs(AirOp op) {
  switch(op) {
  case AIR_COPY: case AIR_NEG:case AIR_BNOT:case AIR_SEXT:case AIR_ZEXT:case AIR_ZERO:
  case AIR_LOAD:case AIR_ADD:case AIR_SUB:case AIR_MUL:case AIR_AND:case AIR_OR:case AIR_XOR:
  case AIR_SHL:case AIR_SHR:case AIR_SAR:case AIR_FADD:case AIR_FSUB:case AIR_FMUL:
  case AIR_FDIV:case AIR_FNEG:return 1;default:return 0;
  }
}
static int x64ra_commute(AirOp op) {
  return op==AIR_ADD||op==AIR_MUL||op==AIR_AND||op==AIR_OR||op==AIR_XOR;
}
static unsigned x64ra_dying(const AirFunction *f,unsigned i,unsigned t,const X64Layout *l) {
  if(t>=f->nv)return 3;
  const AirValue *v=f->v+t;
  if(v->op==AIR_CALL && x64_parallel_call_ok(f,l,f->calls+v->aux))return 1;
  /* A full-width, same-class VSET captures the source before overwriting
   * its scalar home. A later source use still keeps its original interval
   * live; mixed-width/view stores and every unknown form retain overlap. */
  if(v->op==AIR_VSET&&v->a==i&&!v->aux&&v->imm<f->nvars&&f->vars[v->imm].type==f->v[i].type&&
     air_var_vec_bytes(&f->vars[v->imm])==air_val_vec_bytes(&f->v[i]))return 1;
  if(x64ra_lhs(v->op)&&(v->a==i||(x64ra_commute(v->op)&&v->b==i)))return 1;
  return 3;
}
static unsigned x64ra_endpos(const AirFunction *f,unsigned b){return x64ra_at(b,f->block[b].end)+4u;}
static int x64ra_ranges(X64Ra *p,const AirFunction *f) {
  for(unsigned id=1;id<=p->bank.n;id++){
    if(!p->first[id])continue;
    if(!p->def[id]){
      if(p->trace)fprintf(stderr,"ssa-residency missing definition id=%u\n",id);
      return 0;
    }
    unsigned top=0,db=p->def[id]-1;
    for(unsigned u=p->first[id];u;u=p->use[u].next) {
      unsigned b=p->use[u].b;
      if(p->stamp[b]!=id){p->stamp[b]=id;p->queue[top++]=b;p->end[b]=0;}
      if(p->end[b]<p->use[u].end)p->end[b]=p->use[u].end;
    }
    for(unsigned j=0;j<top;j++) {
      unsigned b=p->queue[j];if(b==db)continue;
      if(p->roff[b+1]==p->roff[b])return 0;
      if(p->bank.budget<=p->roff[b+1]-p->roff[b])return 0;
      p->bank.budget-=p->roff[b+1]-p->roff[b];
      for(unsigned e=p->roff[b];e<p->roff[b+1];e++){
        unsigned pred=p->from[e];
        if(p->stamp[pred]!=id){p->stamp[pred]=id;p->queue[top++]=pred;}
        p->end[pred]=x64ra_endpos(f,pred);
      }
    }
    if(p->stamp[db]!=id)return 0;
    for(unsigned j=0;j<top;j++){
      unsigned b=p->queue[j],lo=b==db?p->start[id]:x64ra_at(b,f->block[b].start);
      if(!x64ra_seg(&p->bank,id,lo,p->end[b]))return 0;
    }
  }
  return 1;
}
/* Only AMD64 machine roles with an explicit implicit-register contract enter.
 * Unknown pseudos default to declining this function, never an empty mask. */
static int x64ra_roles(const AirFunction *f,unsigned i,X64Layout *l,unsigned *gm,unsigned *xm) {
  const AirValue *v=f->v+i;*gm=*xm=0;
  switch(v->op) {
  case AIR_CALL: {
    const AirCall *c=f->calls+v->aux;
    if(f->has_setjmp||c->x64_preserve_none){*gm=0xffffu;*xm=0xffffu;}
    else if(AIR_X64_WIN64){*gm=x64_call_clobber_gprs();*xm=x64_call_clobber_fprs();}
    else{*gm=x64_call_clob_mask(f,i,0,~x64_call_clobber_gprs()&0xffffu);
         *xm=x64_call_clob_mask(f,i,1,0);}
    return 1;
  }
  case AIR_RAW_ASM: {
    uint32_t g=0,x=0;
    if(!air_x64_elf_label(f->asms+v->aux))x64_raw_asm_clobbers(f->asms+v->aux,&g,&x);
    *gm=g;*xm=x;return 1;
  }
  case AIR_SHL:case AIR_SHR:case AIR_SAR:if(f->v[v->b].op!=AIR_IMM)*gm=1u<<1;return 1;
  case AIR_SDIV:case AIR_SMOD:case AIR_UDIV:case AIR_UMOD:case AIR_UMULHI:
    *gm=AIR_X64_WORD_DIV_FIXED_MASK;return 1;
  case AIR_ATOMIC_RMW:case AIR_ATOMIC_CAS:
    *gm=1u<<0;return 1;
  case AIR_MEMCHR:case AIR_STRLEN:case AIR_BOUNDS_CHECK:
  case AIR_BYTE_XLAT:case AIR_BYTE_SCAN_LUT:case AIR_CUSE:case AIR_STRCPY:case AIR_BLIT_KEY8:*gm=x64_call_clobber_gprs();*xm=0xffff;return 1;
  case AIR_GF2P8AFFINE:case AIR_CLMUL:*xm=0x3u;return 1;
  case AIR_PREFETCH:case AIR_MEMCPY_SMALL:case AIR_MEMSET_SMALL:case AIR_MEMCMP_SMALL:
  case AIR_X64_PAUSE:case AIR_SYSV_VA_START:case AIR_STACK_ALLOC:case AIR_STACK_SAVE:
  case AIR_STACK_RESTORE:case AIR_PIN_GET:case AIR_PIN_SET:case AIR_PIN_ADDR:
  case AIR_X64_ABS_ADDR32:
  case AIR_SHORT_ADDR:case AIR_DATA_ADDR:case AIR_FRAME_ADDR:case AIR_LADDR:
  case AIR_NOP:case AIR_ARG:case AIR_IMM:case AIR_COPY:case AIR_VGET:case AIR_VSET:
  case AIR_LOAD:case AIR_STORE:case AIR_ADD:case AIR_SUB:case AIR_MUL:case AIR_AND:
  case AIR_BITOP:case AIR_SEG_LOAD:case AIR_X64_SEG_LOAD:case AIR_X64_SEG_STORE:
  case AIR_X64_ATOMIC_LOAD:case AIR_X64_ATOMIC_EXCHANGE:
  case AIR_OR:case AIR_XOR:case AIR_ICMP:case AIR_SELECT:case AIR_NEG:case AIR_BNOT:
  case AIR_ZERO:case AIR_SEXT:case AIR_ZEXT:case AIR_FADD:case AIR_FSUB:case AIR_FMUL:
  case AIR_FDIV:case AIR_FMA:case AIR_FCMP:case AIR_I2F:case AIR_U2F:case AIR_F2I:
  case AIR_F2U:case AIR_BITCAST_I2F:case AIR_BITCAST_F2I:
  case AIR_FNEG:case AIR_FABS:case AIR_FSQRT:case AIR_FCONVERT:
  case AIR_X64_ROR_IMM:case AIR_X64_CTZ:case AIR_X64_TZCNT:case AIR_X64_BSR32:
  case AIR_X64_BSR64:case AIR_X64_BMI:case AIR_X64_CRC32:
  case AIR_V128_LOAD:case AIR_V128_STORE:case AIR_V128_BIN_RR:case AIR_V128_LANE_RR:
  case AIR_V128_SPLAT_RR:case AIR_V256_FMADD_RR:case AIR_VEC_CMP_MASK:
  case AIR_SVEC_REDUCE:case AIR_V128_BIN_MEM:case AIR_V128_LANE_MEM:
  case AIR_V256_LANE_MEM:case AIR_V128_FMA_ACCUM_MEM:
  case AIR_X64_V128_CMP:case AIR_X64_V128_MOVEMASK:
  case AIR_X64_V128_SHR_BYTES:case AIR_X64_V128_MOVNTDQ:
  case AIR_X64_V256_CMP:case AIR_X64_V256_MOVEMASK:return 1;
  default:(void)l;return 0;
  }
}
/* A destination of a provisional parallel assignment is not by itself
 * evidence that the successor needs it. Close selected non-transport
 * operands and exits backwards over the ORIGINAL phi equations, without
 * consulting assigned registers, spill slots, or generated move programs.
 * Follow folded address/compare DAGs even when their own instruction dies. */
static int x64ra_selected_demands(X64Ra *p,const AirFunction *f,const AirAllocation *a){
  AirCross *x=p->x;unsigned base=x->max_id+1u,total=base+f->nv,top=0;
  uint8_t *seen=calloc(total,1);unsigned *queue=malloc((size_t)total*sizeof *queue);
  if(!seen||!queue){free(seen);free(queue);return 0;}
#define RA_WANT(node) do{unsigned q_=(node);if(q_>=total){free(queue);free(seen);return 0;}if(!seen[q_]){seen[q_]=1;queue[top++]=q_;}}while(0)
  for(unsigned b=0;b<f->nb;b++){
    for(unsigned i=f->block[b].start;i<f->block[b].end;i++){
      const AirValue *v=f->v+i;if(!a->last[i])continue;
      if(v->imm<p->l->nlocations){
        if(v->op==AIR_VGET)continue;
        if(v->op==AIR_VSET){
          /* A genuine, materializing store outside a parallel bundle
           * executes. Its selected source can be an address DAG. */
          if(!p->edge_of[i]&&!p->bind.skip[i])RA_WANT(base+v->a);
          continue;
        }
      }
      RA_WANT(base+i);
    }
    if(air_exit_has_value(f->block[b].exit))RA_WANT(base+f->block[b].result);
  }
  while(top){
    unsigned q=queue[--top];
    if(q<base){
      unsigned id=x->value[q].root;
      if(id!=q){RA_WANT(id);continue;}
      if(x->value[id].phi){
        const AirCrossPhi *phi=x->phi+x->value[id].phi;
        for(unsigned j=0;j<phi->count;j++){
          const AirCrossInput *in=x->input+phi->first+j;
          if(in->lhs){RA_WANT(in->lhs);RA_WANT(in->rhs);}
          else RA_WANT(in->value);
        }
      }else if(p->which[id])RA_WANT(base+p->which[id]-1u);
    }else{
      unsigned i=q-base;const AirValue *v=f->v+i;
      if(v->op==AIR_VGET&&v->imm<p->l->nlocations){RA_WANT(p->var[v->imm]);continue;}
      int ar=air_arity(v->op);
      if(ar>0)RA_WANT(base+v->a);
      if(ar>1)RA_WANT(base+v->b);
      if(ar>2)RA_WANT(base+v->c);
      if(v->op==AIR_CALL){
        const AirCall *c=f->calls+v->aux;if(!c->is_short)RA_WANT(base+v->a);
        for(unsigned k=0;k<c->nargs;k++)RA_WANT(base+f->call_args[c->arg_start+k].val);
        if(c->has_vargc_val)RA_WANT(base+c->vargc_val);
      }
    }
  }
#undef RA_WANT
  p->selected_demand=seen;free(queue);
  for(unsigned k=1;k<=x->np;k++){
    unsigned id=x->phi[k].id;if(x->value[id].root==id&&!seen[id]){
      p->first[id]=0;p->bank.obj[id].benefit=0;++p->dead_phis;
    }
  }
  return 1;
}
#include "x64_ra_reads.h"
static int x64ra_shape(X64Ra *p,const AirFunction *f,AirAllocation *a,X64Layout *L) {
  AirCross *x=p->x;AirCrossLower *l=p->l;
  unsigned N=p->extra+2u*f->nv+16u;
  if(N>p->cap)N=p->cap;
  p->shape_cap=N;
  p->ucap=3u*f->nv+x->ni+8u;
  if(!AIR_X64_WIN64&&air_x64_leaf_policy(x->f)==AIR_X64_RA_LEAF_CHEAP){
    /* Align every typed slice (including X64RaUse) from one calloc.
     * Allocation failure or overflow retains the original separate path. */
    const size_t align=_Alignof(max_align_t);
    size_t off=0,total=0;int fits=1;
#define RA_LAYOUT(field,n) do{ \
      size_t count=(size_t)(n)+1u,sz=sizeof *p->field; \
      if(!fits||off>SIZE_MAX-(align-1u)){fits=0;break;} \
      off=(off+align-1u)/align*align; \
      if(count>(SIZE_MAX-off)/sz){fits=0;break;} \
      off+=count*sz; \
    }while(0);
    X64RA_SHAPE_FIELDS(RA_LAYOUT)
#undef RA_LAYOUT
    total=off;
    if(fits&&total)p->shape_slab=calloc(1,total);
    if(p->shape_slab){
      off=0;
#define RA_SLICE(field,n) do{ \
        off=(off+align-1u)/align*align; \
        p->field=(void *)((uint8_t*)p->shape_slab+off); \
        off+=((size_t)(n)+1u)*sizeof *p->field; \
      }while(0);
      X64RA_SHAPE_FIELDS(RA_SLICE)
#undef RA_SLICE
      if(off!=total)return 0;
      if(p->trace)fprintf(stderr,"ssa-leaf-shape-slab bytes=%zu\n",total);
    }
  }
  if(!p->shape_slab){
#define RA_BUF(field,n) do{p->field=calloc((size_t)(n)+1,sizeof *p->field);if(!p->field)return 0;}while(0);
    X64RA_SHAPE_FIELDS(RA_BUF)
#undef RA_BUF
  }
  if(!x64ra_cfg(p,f))return 0;
  for(unsigned h=0;h<l->nlocations;h++)p->var[h]=p->home[h];
  for(unsigned i=0;i<x->f->nv;i++){
    const AirValue *v=x->f->v+i;
    if(!x->live[i+1])continue;
    if((v->op==AIR_VSET||v->op==AIR_VGET)&&(!x->eligible[v->imm]||!x->graph.reachable[x->graph.block[i]])){
      unsigned h=l->opaque_map[v->imm];if(h>=f->nvars||h<l->nlocations)return 0;
      p->var[h]=p->opaque+v->imm;
    }
    unsigned j=(x->hoist_map&&x->hoist_map[i+1])?(x->hoist_map[i+1]-1u):l->map[i];
    unsigned root=x->value[i+1].root;
    if(root==i+1&&!x->value[root].phi&&j<f->nv&&v->op!=AIR_VSET)p->map[j]=root;
  }
  for(unsigned e=0;e<p->ne;e++){
    X64RaEdge *v=p->edge+e;
    if(v->hi>f->nv||v->lo>v->hi||v->block>=f->nb)return 0;
    for(unsigned i=v->lo;i<v->hi;i++)p->edge_of[i]=e+1;
  }
  for(unsigned q=1;q<=x->np;q++) {
    unsigned id=x->phi[q].id;if(x->value[id].root!=id)continue;
    unsigned b=l->block_map[x->phi[q].block];
    p->def[id]=b+1u;p->start[id]=x64ra_at(b,f->block[b].start);
  }
  for(unsigned b=0;b<f->nb;b++){
    unsigned w=x64ra_w(p,b);
    for(unsigned i=f->block[b].start;i<f->block[b].end;i++){
      p->pb[i]=b;const AirValue *v=f->v+i;
      unsigned gm,xm,at=x64ra_at(b,i);
      if(!x64ra_roles(f,i,L,&gm,&xm)){if(p->trace)fprintf(stderr,"ssa-residency decline machine-role op=%u\n",(unsigned)v->op);return 0;}
      if(v->op==AIR_CALL){
        /* The selected adapter runs liveness, not generic optimization.
         * Even a zero-spill caller must not get a leaf/no-frame prologue. */
        a->has_calls=1;p->parallel_call[i]=x64_parallel_call_ok(f,L,f->calls+v->aux);
      }
      if(gm||xm){
        unsigned z=p->nbars++;p->bar_pos[z]=at+(v->op==AIR_CALL?2u:0u);
        p->bar_id[z]=i;p->bar_g[z]=gm;p->bar_x[z]=xm;
      }
      if(v->op==AIR_ARG&&b==0&&a->last[i]&&L->arg_is_reg[v->imm])
        p->lastarg[!!air_is_xmm_type(v->type)][L->arg_loc[v->imm]]=at+3u;
      if(v->op==AIR_VSET&&v->imm<l->nlocations){
        /* Single-assignment definition or parallel-phi destination. */
        p->bind.skip[i]=1;continue;
      }
      if(x64g_skip_value(f,a,i)){p->map[i]=0;continue;}
      int read=v->op==AIR_VGET&&v->imm<l->nlocations;
      unsigned id=p->map[i];
      if(read)id=p->var[v->imm];
      if(!id){id=++p->bank.n;if(id>=N)return 0;p->bank.obj[id].kind=3;}
      p->map[i]=id;
      X64RaObj *o=p->bank.obj+id;o->cls=!!air_is_xmm_type(v->type);
      if(v->type==AIR_SVEC)o->vec_bytes=(uint8_t)air_val_vec_bytes(v);
      unsigned start=at+(v->op==AIR_CALL?3u:x64ra_lhs(v->op)?1u:0u);
      unsigned last=a->last[i]-1u;
      unsigned end=last>=f->block[b].end?x64ra_endpos(f,b):x64ra_at(b,last)+x64ra_dying(f,i,last,L);
      if(read){
        p->bind.skip[i]=1;
      }else{
        if(p->def[id])return 0;
        p->def[id]=b+1;p->start[id]=start;p->which[id]=i+1;
        o->benefit+=w;
      }
      ++p->count[id];
      if(end>start && !x64ra_use(p,id,b,end))return 0;
    }
  }
  for(unsigned b=0;b<f->nb;b++){
    unsigned w=x64ra_w(p,b);
    for(unsigned i=f->block[b].start;i<f->block[b].end;i++){
      const AirValue *v=f->v+i;if(!a->last[i])continue;
      if(v->op==AIR_VSET&&v->imm<l->nlocations){
        unsigned id=p->map[v->a],dst=p->var[v->imm];
        if(!p->edge_of[i]){
          /* A folded/literal definition may still need a genuine store. */
          if(!id || id!=dst){
            /* The selected source may be folded, notably a materialized
             * literal. The real write defines the SSA home at this point;
             * the remote reads cannot be left with an unassigned temp. */
            if(!dst||p->def[dst])return 0;
            ++p->materialized;p->bind.skip[i]=0;p->def[dst]=b+1u;p->start[dst]=x64ra_at(b,i);
            p->bank.obj[dst].benefit+=w;
          }
          continue;
        }
        /* Phi state is priced only after selected-demand closure, below. */
        continue;
      }
      if(p->bind.skip[i])continue;
      /* A folded rotate without BMI2 is destructive. Prefer the actual
       * source over the two shifts that the selector may elide. All
       * interference checks, including a live-through source, still apply. */
      if ((v->op == AIR_OR || v->op == AIR_XOR || v->op == AIR_ADD) && p->map[i] &&
          !AIR_X64_WIN64 && f->is_aot && f->heavy_opt && !f->x64_debug && !f->x64_cfi &&
          !(f->target_features & AIR_FEATURE_BMI2)) {
        unsigned src, bits, count;
        if (x64_rotate_pair(f, a, f->block + b, i, &src, &bits, &count) &&
            !x64ra_affinity(&p->bank, p->map[src], p->map[i], w)) return 0;
      }
      int ar=air_arity(v->op);
      for(int k=0;k<ar;k++){
        unsigned j=k==0?v->a:k==1?v->b:v->c,id=p->map[j];if(!id)continue;
        if(p->map[i]&&k<2&&x64ra_dying(f,j,i,L)==1&&a->last[j]==i+1)
          if(!x64ra_affinity(&p->bank,id,p->map[i],w))return 0;
      }
    }
  }
  if(!x64ra_selected_demands(p,f,a))return 0;
  /* A demanded phi has a real destination write per NON-identity incoming
   * edge. As for an ordinary defining store, residency avoids that memory
   * premium independently of the extra move eliminated by matching its
   * source color. Never charge the whole successor or an unused phi. */
  for(unsigned j=0;j<p->ne;j++){
    const X64RaEdge *e=p->edge+j;
    unsigned w=x64ra_w(p,e->block);
    for(unsigned i=e->lo;i<e->hi;i++){
      const AirValue *d=f->v+i;if(d->op!=AIR_VSET)continue;
      unsigned dst=p->var[d->imm];if(!dst||dst>x->max_id)return 0;
      if(!p->selected_demand[dst])continue;
      p->bank.obj[dst].benefit+=w;
      unsigned src=p->map[d->a];
      if(src&&(!x64ra_use(p,src,e->block,x64ra_endpos(f,e->block))||
               !x64ra_affinity(&p->bank,src,dst,w)))return 0;
    }
  }
  if(!x64ra_record_reads(p,f,a,L))return 0;
  for(unsigned i=0;i<f->nv;i++)if(p->map[i]&&(a->last[i]||p->read_end[i]))
    p->until[i]=x64ra_capture_bound(p,f,a,L,i);
  /* Every phi input use belongs to its own edge. A self-input needs
   * no copy record, but IS a real use on a backedge. */
  for(unsigned k=1;k<=x->np;k++){
    const AirCrossPhi *phi=x->phi+k;unsigned id=phi->id;if(x->value[id].root!=id)continue;
    for(unsigned j=0;j<phi->count;j++){
      const AirCrossInput *in=x->input+phi->first+j;
      if(p->selected_demand[id]&&in->value==id&&!in->lhs){
        unsigned s=l->split_map[in->edge],b=s?s:l->block_map[in->pred];
        if(!x64ra_use(p,id,b,x64ra_endpos(f,b)))return 0;
      }
    }
  }
  return x64ra_ranges(p,f);
}
static unsigned x64ra_uf_find(unsigned *uf,unsigned x) {
  while(uf[x]!=x){uf[x]=uf[uf[x]];x=uf[x];}
  return x;
}
static void x64ra_uf_union(unsigned *uf,unsigned a,unsigned b) {
  a=x64ra_uf_find(uf,a);b=x64ra_uf_find(uf,b);
  if(a!=b){if(a<b)uf[b]=a;else uf[a]=b;}
}
/* Opaque mutable names have no SSA definition. Compute only their true
 * read-before-write dataflow, split disconnected def-use webs into
 * independent allocnos (with zero edge moves), and keep each block interval.
 * A stable block snapshot can denote the same object only through the
 * last actual selected use, not merely to the next adapter record. */
static int x64ra_slots(X64Ra *p,const AirFunction *f,const AirAllocation *a,const X64Layout *layout) {
  unsigned base=p->l->nlocations,ns=f->nvars-base;
  if(!ns)return 1;
  unsigned nw=(ns+63u)/64u,nb=f->nb;
  if((size_t)nw*nb>1u<<20)return 0;
  size_t words=(size_t)nw*nb;
  /* A dense predecessor fan-in multiplied by live names must not turn a
   * bounded matrix into an unbounded web-construction CPU bill. */
  uint64_t web_work=UINT64_C(64)<<20;
  uint64_t *bits=calloc(4*words,sizeof *bits);
  unsigned *end=calloc((size_t)5*ns,sizeof *end);
  uint8_t *queued=calloc(nb,1);
  unsigned *vhead=calloc(ns,sizeof *vhead),*vnext=calloc(f->nv+1u,sizeof *vnext);
  unsigned *enode=calloc(nb,sizeof *enode),*xnode=calloc(nb,sizeof *xnode);
  unsigned *alias=NULL,*uf=NULL,*rmap=NULL;unsigned uf_cap=0;
  if(!bits||!end||!queued||!vhead||!vnext||!enode||!xnode){
    free(bits);free(end);free(queued);free(vhead);free(vnext);free(enode);free(xnode);return 0;
  }
  uint64_t *def=bits+words,*in=def+words,*out=in+words;
  unsigned *nwrt=end+ns,*stamp=nwrt+ns,*ew=stamp+ns,*vsets=ew+ns,top=0;int ok=0;
  for(unsigned b=nb;b--;){
    uint64_t *u=bits+(size_t)b*nw,*d=def+(size_t)b*nw;
    for(unsigned i=f->block[b].start;i<f->block[b].end;i++){
      const AirValue *v=f->v+i;if(!a->last[i]||(v->op!=AIR_VGET&&v->op!=AIR_VSET)||v->imm<base)continue;
      unsigned h=v->imm,id=p->var[h];if(!id)goto done;
      unsigned j=h-base;uint64_t bit=UINT64_C(1)<<(j%64);
      if(v->type!=f->vars[h].type||air_val_vec_bytes(v)!=air_var_vec_bytes(&f->vars[h])||v->aux)p->bank.obj[id].kind=4;
      if(v->op==AIR_VSET){d[j/64]|=bit;++vsets[j];}else u[j/64]|=bit&~d[j/64];
      p->web[i]=id;
    }
    for(unsigned i=f->block[b].end;i-->f->block[b].start;){
      const AirValue *v=f->v+i;if(!a->last[i]||(v->op!=AIR_VGET&&v->op!=AIR_VSET)||v->imm<base)continue;
      unsigned j=v->imm-base;vnext[i]=vhead[j];vhead[j]=i+1u;
    }
    for(unsigned j=0;j<nw;j++)if(u[j]){queued[b]=1;p->queue[top++]=b;break;}
  }
  memcpy(in,bits,words*sizeof *in);
  /* Exact JMPI-hub compression for dense computed-goto CFGs: when every
   * reachable JMPI block jumps to the same target set, merging target->hub
   * once and broadcasting hub->JMPI yields bit-identical liveness in
   * O((nt + nj) * nw) instead of O(nt * nj * nw). */
  uint8_t *is_jmpi=NULL,*is_hub_t=NULL;
  unsigned *jmpi_list=NULL,nj=0,nhub_t=0;
  uint64_t *hub_bits=NULL;
  if(p->roff[nb]>4u*nb+1024u){
    for(unsigned b=0;b<nb;b++)if(f->block[b].exit==AIR_JMPI)++nj;
    if(nj>=8u){
      is_jmpi=calloc(nb,1);is_hub_t=calloc(nb,1);
      jmpi_list=malloc((size_t)nj*sizeof *jmpi_list);
      hub_bits=calloc(nw,sizeof *hub_bits);
      if(is_jmpi&&is_hub_t&&jmpi_list&&hub_bits){
        unsigned ji=0;
        for(unsigned b=0;b<nb;b++)if(f->block[b].exit==AIR_JMPI){is_jmpi[b]=1;jmpi_list[ji++]=b;}
        for(unsigned b=0;b<nb;b++){
          unsigned cnt=0;
          for(unsigned e=p->roff[b];e<p->roff[b+1];e++)if(is_jmpi[p->from[e]])++cnt;
          if(cnt==nj){is_hub_t[b]=1;++nhub_t;}
        }
        if(nhub_t<8u){free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);is_jmpi=is_hub_t=NULL;jmpi_list=NULL;hub_bits=NULL;}
      }else{
        free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);
        is_jmpi=is_hub_t=NULL;jmpi_list=NULL;hub_bits=NULL;
      }
    }
  }
  while(top){
    unsigned b=p->queue[--top];queued[b]=0;
    if(is_hub_t&&is_hub_t[b]){
      int hchg=0;
      for(unsigned j=0;j<nw;j++){
        uint64_t v=in[(size_t)b*nw+j];
        uint64_t add=v&~hub_bits[j];
        if(add){hub_bits[j]|=add;hchg=1;}
      }
      if(hchg){
        for(unsigned ji=0;ji<nj;ji++){
          unsigned pred=jmpi_list[ji],changed=0;
          if(p->bank.budget<nw){free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);goto done;}
          p->bank.budget-=nw;
          for(unsigned j=0;j<nw;j++){
            size_t k=(size_t)pred*nw+j;
            uint64_t v=hub_bits[j];out[k]|=v;
            uint64_t add=v&~def[k]&~in[k];in[k]|=add;changed|=!!add;
          }
          if(changed&&!queued[pred]){queued[pred]=1;p->queue[top++]=pred;}
        }
      }
      for(unsigned e=p->roff[b];e<p->roff[b+1];e++){
        unsigned pred=p->from[e],changed=0;
        if(is_jmpi[pred])continue;
        if(p->bank.budget<nw){free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);goto done;}
        p->bank.budget-=nw;
        for(unsigned j=0;j<nw;j++){
          size_t k=(size_t)pred*nw+j;
          uint64_t v=in[(size_t)b*nw+j];out[k]|=v;
          uint64_t add=v&~def[k]&~in[k];in[k]|=add;changed|=!!add;
        }
        if(changed&&!queued[pred]){queued[pred]=1;p->queue[top++]=pred;}
      }
      continue;
    }
    for(unsigned e=p->roff[b];e<p->roff[b+1];e++){
      unsigned pred=p->from[e],changed=0;
      if(p->bank.budget<nw){free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);goto done;}
      p->bank.budget-=nw;
      for(unsigned j=0;j<nw;j++){
        size_t k=(size_t)pred*nw+j;
        uint64_t v=in[(size_t)b*nw+j];out[k]|=v;
        uint64_t add=v&~def[k]&~in[k];in[k]|=add;changed|=!!add;
      }
      if(changed&&!queued[pred]){queued[pred]=1;p->queue[top++]=pred;}
    }
  }
  free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);
  /* A dense dispatch may carry the same named home across thousands of
   * blocks. Each true live-through needs a real interval for later edge
   * validation. Count these only when the old small-bank capacity could
   * be exhausted; there is no need to change ordinary-sized workloads.
   * Keep a byte ceiling including each segment's verifier/index scratch. */
  if ((uint64_t)nb*ns+p->bank.ns+2ull*f->nv>262144u) {
    uint64_t need=p->bank.ns+2ull*f->nv+8ull*nb;
    for(size_t k=0;k<words;k++)need+=(unsigned)__builtin_popcountll(in[k]);
    unsigned maxseg=(32u<<20)/(sizeof(X64RaSeg)+28u);
    if(need>262144u)p->bank.seg_limit=(unsigned)(need>maxseg?maxseg:need);
  }
  /* Split clean multi-VSET mutable variables into connected def-use webs,
   * and directly emit live-through segments for blocks without local ops. */
  for(unsigned j=0;j<ns;j++){
    unsigned base_id=p->var[base+j];if(!base_id)goto done;
    uint64_t bit=UINT64_C(1)<<(j%64);unsigned wj=j/64;
    if(in[wj]&bit)p->bank.obj[base_id].kind=4;
    int can_split=p->bank.obj[base_id].kind==1&&vsets[j]>1u;
    if(!can_split){
      for(unsigned b=0;b<nb;b++){
        size_t off=(size_t)b*nw+wj;
        if((in[off]&bit)&&!(bits[off]&bit)){
          if(!x64ra_seg(&p->bank,base_id,x64ra_at(b,f->block[b].start),x64ra_endpos(f,b)))goto done;
        }
      }
      continue;
    }
    unsigned nin=0;
    for(unsigned b=0;b<nb;b++){
      enode[b]=xnode[b]=0;
      if(in[(size_t)b*nw+wj]&bit)++nin;
    }
    unsigned need=nin+vsets[j]+2u;
    if(need>262144u){
      for(unsigned b=0;b<nb;b++){
        size_t off=(size_t)b*nw+wj;
        if((in[off]&bit)&&!(bits[off]&bit)){
          if(!x64ra_seg(&p->bank,base_id,x64ra_at(b,f->block[b].start),x64ra_endpos(f,b)))goto done;
        }
      }
      continue;
    }
    if(need>uf_cap){
      unsigned nc=uf_cap?uf_cap*2u:256u;while(nc<need)nc*=2u;
      unsigned *nu=realloc(uf,(size_t)nc*sizeof *nu),*nr=realloc(rmap,(size_t)nc*sizeof *nr);
      if(!nu||!nr){if(nu)uf=nu;if(nr)rmap=nr;goto done;}
      uf=nu;rmap=nr;uf_cap=nc;
    }
    unsigned nn=0,cur_v=vhead[j];int valid_split=1;
    for(unsigned b=0;b<nb&&valid_split;b++){
      size_t off=(size_t)b*nw+wj;
      unsigned cur=0;
      if(in[off]&bit){cur=++nn;uf[cur]=cur;enode[b]=cur;}
      while(cur_v&&p->pb[cur_v-1u]==b){
        unsigned i=cur_v-1u;cur_v=vnext[i];
        if(f->v[i].op==AIR_VSET){cur=++nn;uf[cur]=cur;p->web[i]=cur;}
        else{if(!cur){valid_split=0;break;}p->web[i]=cur;}
      }
      if(out[off]&bit){if(!cur){valid_split=0;break;}xnode[b]=cur;}
    }
    if(valid_split){
      for(unsigned b=0;b<nb&&valid_split;b++)if(enode[b]){
        unsigned preds=p->roff[b+1]-p->roff[b];
        if(!preds){valid_split=0;break;}
        if(preds>web_work)goto done;
        web_work-=preds;
        for(unsigned e=p->roff[b];e<p->roff[b+1];e++){
          unsigned pred=p->from[e];
          if(!xnode[pred]){valid_split=0;break;}
          x64ra_uf_union(uf,enode[b],xnode[pred]);
        }
      }
    }
    unsigned ncomp=0;
    if(valid_split){
      memset(rmap,0,(size_t)(nn+1u)*sizeof *rmap);
      for(unsigned k=1;k<=nn;k++){
        unsigned r=x64ra_uf_find(uf,k);
        if(!rmap[r]){
          if(!ncomp){rmap[r]=base_id;}
          else if(p->bank.n+1u<p->shape_cap){
            unsigned wid=++p->bank.n;
            p->bank.obj[wid]=(X64RaObj){.kind=1,.origin=p->bank.obj[base_id].origin,.cls=p->bank.obj[base_id].cls,.vec_bytes=p->bank.obj[base_id].vec_bytes};
            rmap[r]=wid;++p->nwebs;
          }else{valid_split=0;break;}
          ++ncomp;
        }
      }
    }
    if(!valid_split){
      for(unsigned q=vhead[j];q;q=vnext[q-1u])p->web[q-1u]=base_id;
      for(unsigned b=0;b<nb;b++){
        size_t off=(size_t)b*nw+wj;
        if((in[off]&bit)&&!(bits[off]&bit)){
          if(!x64ra_seg(&p->bank,base_id,x64ra_at(b,f->block[b].start),x64ra_endpos(f,b)))goto done;
        }
      }
      continue;
    }
    for(unsigned q=vhead[j];q;q=vnext[q-1u])p->web[q-1u]=rmap[x64ra_uf_find(uf,p->web[q-1u])];
    for(unsigned b=0;b<nb;b++){
      size_t off=(size_t)b*nw+wj;
      if((in[off]&bit)&&!(bits[off]&bit)){
        unsigned wid=rmap[x64ra_uf_find(uf,enode[b])];
        if(!x64ra_seg(&p->bank,wid,x64ra_at(b,f->block[b].start),x64ra_endpos(f,b)))goto done;
      }
    }
  }
  alias=calloc(p->bank.n+1u,sizeof *alias);
  if(!alias)goto done;
  for(unsigned b=0;b<nb;b++){
    unsigned epoch=b+1;
    for(unsigned w=0;w<nw;w++)for(uint64_t m=out[(size_t)b*nw+w];m;m&=m-1){
      unsigned j=64*w+__builtin_ctzll(m);stamp[j]=epoch;nwrt[j]=UINT_MAX;end[j]=x64ra_endpos(f,b);ew[j]=0;
    }
    for(unsigned i=f->block[b].end;i-->f->block[b].start;){
      const AirValue *v=f->v+i;if(!a->last[i]||(v->op!=AIR_VGET&&v->op!=AIR_VSET)||v->imm<base)continue;
      unsigned j=v->imm-base,id=x64ra_var_obj(p,i,v->imm);
      if(stamp[j]!=epoch){stamp[j]=epoch;nwrt[j]=UINT_MAX;end[j]=0;ew[j]=0;}
      unsigned at=x64ra_at(b,i);
      p->bank.obj[id].benefit+=(uint64_t)x64ra_w(p,b)*(v->op==AIR_VSET?2:1);
      if(v->op==AIR_VSET){
        unsigned start=at+(x64ra_dying(f,v->a,i,layout)==1u);
        if(!x64ra_seg(&p->bank,id,start,end[j]>start?end[j]:at+3))goto done;
        p->write_seg[i]=p->bank.ns;
        end[j]=0;nwrt[j]=i;ew[j]=0;
        if(!x64ra_affinity(&p->bank,id,p->map[v->a],x64ra_w(p,b)))goto done;
      }else{
        unsigned tail=at+3,old=p->map[i];
        ew[j]=id;
        if(old && p->count[old]==1 && old<=p->x->max_id && !p->x->value[old].home &&
            !v->aux && v->type==f->vars[v->imm].type && a->last[i]<=nwrt[j] && p->read_end[i]<=nwrt[j] &&
            p->bank.obj[id].kind!=4){
          tail=x64ra_capture_bound(p,f,a,layout,i);
          alias[old]=id;
          /* This is an alias of the home, not a materialized VGET.
           * Remove the provisional definition and variable read prices;
           * only the real downstream machine reads remain. */
          p->bank.obj[id].benefit+=p->bank.obj[old].benefit;
          p->bank.obj[id].benefit-=2ull*x64ra_w(p,b);
          p->bank.obj[old].benefit=0;p->bank.obj[old].first=0;p->map[i]=id;p->bind.skip[i]=1;
        }
        if(end[j]<tail)end[j]=tail;
      }
    }
    for(unsigned w=0;w<nw;w++)for(uint64_t m=in[(size_t)b*nw+w]&bits[(size_t)b*nw+w];m;m&=m-1){
      unsigned j=w*64u+__builtin_ctzll(m),id=ew[j]?ew[j]:p->var[base+j];
      if(!id||stamp[j]!=epoch||!end[j])goto done;
      if(!b)p->bank.obj[id].kind=4;
      if(!x64ra_seg(&p->bank,id,x64ra_at(b,f->block[b].start),end[j]))goto done;
    }
  }
  /* Earlier copy costs name provisional snapshot objects; if a snapshot
   * became a direct read of a mutable home, its machine copy affinity now
   * belongs to that home, not to an unassigned ghost allocno. */
  if(!x64ra_rebind_links(&p->bank,alias))goto done;
  ok=1;
done:free(bits);free(end);free(queued);free(vhead);free(vnext);free(enode);free(xnode);free(uf);free(rmap);free(alias);return ok;
}
/* Independent forward dataflow proof for split mutable webs: every reachable
 * VGET must observe one unique web ID across all reaching VSETs, and every
 * web must hold an assigned register or spill slot. Only actually-split
 * variables need per-block state vectors; unsplit variables are validated
 * in a single linear pass. */
static int x64ra_verify_webs(const X64Ra *p,const AirFunction *f,const AirAllocation *a) {
  if(!p->nwebs)return 1;
  unsigned base=p->l->nlocations,ns=f->nvars-base,nb=f->nb;
  if(!ns)return 1;
  unsigned *vmap=calloc(ns,sizeof *vmap);
  if(!vmap)return 0;
  unsigned nsplit=0;
  for(unsigned i=0;i<f->nv;i++){
    const AirValue *v=f->v+i;if(!a->last[i]||(v->op!=AIR_VGET&&v->op!=AIR_VSET)||v->imm<base)continue;
    unsigned j=v->imm-base,wid=p->web[i],base_id=p->var[v->imm];
    if(!wid||wid>p->bank.n){free(vmap);return 0;}
    const X64RaObj *wo=p->bank.obj+wid,*bo=p->bank.obj+base_id;
    if(wo->color<0&&wo->slot<0&&!wo->fp_gpr){free(vmap);return 0;}
    if(wid!=base_id){
      if(wo->kind!=1||bo->kind!=1||wo->origin!=bo->origin||wo->cls!=bo->cls||wo->vec_bytes!=bo->vec_bytes){free(vmap);return 0;}
      if(!vmap[j])vmap[j]=++nsplit;
    }
  }
  if(!nsplit){free(vmap);return 1;}
  if((size_t)nb*nsplit>4u*(1u<<20)){free(vmap);return 0;}
  unsigned *out=calloc((size_t)nb*nsplit,sizeof *out),*in=calloc((size_t)nb*nsplit,sizeof *in);
  uint8_t *queued=calloc(nb,1),*reach=calloc(nb,1),*seen_b=calloc(nb,1);
  unsigned *off=calloc(nb+1u,sizeof *off),*succ=calloc((size_t)p->roff[nb]+1u,sizeof *succ);
  unsigned *cur=calloc(nb,sizeof *cur),*q=malloc(((size_t)nb+1u)*sizeof *q),*state=malloc((size_t)nsplit*sizeof *state);
  int ok=0;
  if(!out||!in||!queued||!reach||!seen_b||!off||!succ||!cur||!q||!state)goto done;
  for(unsigned k=0;k<p->roff[nb];k++){if(p->from[k]>=nb)goto done;++off[p->from[k]+1u];}
  for(unsigned b=0;b<nb;b++)off[b+1u]+=off[b];
  memcpy(cur,off,nb*sizeof *cur);
  for(unsigned b=0;b<nb;b++)for(unsigned k=p->roff[b];k<p->roff[b+1];k++)succ[cur[p->from[k]]++]=b;
  unsigned head=0,tail=0;reach[0]=1;q[tail++]=0;
  while(head<tail){
    unsigned b=q[head++];
    for(unsigned k=off[b];k<off[b+1];k++)if(!reach[succ[k]]){reach[succ[k]]=1;q[tail++]=succ[k];}
  }
  unsigned qcap=nb+1u,qh=0,qt=0,iters=0,limit=64u*(nb+1u);
  queued[0]=1;q[qt++]=0;
  while(qh!=qt){
    if(++iters>limit)goto done;
    unsigned b=q[qh];qh=(qh+1u)%qcap;queued[b]=0;
    int first=!seen_b[b];seen_b[b]=1;
    memcpy(state,in+(size_t)b*nsplit,nsplit*sizeof *state);
    for(unsigned i=f->block[b].start;i<f->block[b].end;i++){
      const AirValue *v=f->v+i;if(!a->last[i]||(v->op!=AIR_VGET&&v->op!=AIR_VSET)||v->imm<base)continue;
      unsigned sj=vmap[v->imm-base];if(!sj)continue;
      --sj;unsigned wid=p->web[i];
      if(v->op==AIR_VSET)state[sj]=wid;
      else if(!state[sj]||state[sj]==UINT_MAX||state[sj]!=wid)goto done;
    }
    if(first||memcmp(out+(size_t)b*nsplit,state,nsplit*sizeof *state)){
      memcpy(out+(size_t)b*nsplit,state,nsplit*sizeof *state);
      for(unsigned k=off[b];k<off[b+1];k++){
        unsigned s=succ[k];if(!reach[s])continue;
        unsigned *sin=in+(size_t)s*nsplit;int changed=!seen_b[s];
        for(unsigned j=0;j<nsplit;j++){
          unsigned v=state[j];if(!v)continue;
          unsigned nv=!sin[j]?v:(sin[j]==v?v:UINT_MAX);
          if(nv!=sin[j]){sin[j]=nv;changed=1;}
        }
        if(changed&&!queued[s]){queued[s]=1;q[qt]=s;qt=(qt+1u)%qcap;}
      }
    }
  }
  /* Final check on every reachable block after fixed point. */
  for(unsigned b=0;b<nb;b++){
    if(!reach[b])continue;
    memcpy(state,in+(size_t)b*nsplit,nsplit*sizeof *state);
    for(unsigned i=f->block[b].start;i<f->block[b].end;i++){
      const AirValue *v=f->v+i;if(!a->last[i]||(v->op!=AIR_VGET&&v->op!=AIR_VSET)||v->imm<base)continue;
      unsigned sj=vmap[v->imm-base];if(!sj)continue;
      --sj;unsigned wid=p->web[i];
      if(v->op==AIR_VSET)state[sj]=wid;
      else if(state[sj]!=wid)goto done;
    }
  }
  ok=1;
done:free(vmap);free(out);free(in);free(queued);free(reach);free(seen_b);free(off);free(succ);free(cur);free(q);free(state);return ok;
}
#include "x64_ra_identities.h"
/* A value not used in the call can be saved before any argument
 * setup. If it is itself a call operand, require the selector's certified
 * parallel argument mover. Never restore over a deferred ABI return. */
static int x64ra_call_bridgeable(X64Ra *p,const AirFunction *f,X64Layout *L,
                                 unsigned id,unsigned vi,X64RaSeg s,unsigned mark) {
  const AirValue *v=f->v+vi;const AirCall *c=f->calls+v->aux;
  if(f->has_setjmp||s.start>=mark||s.end<=mark+1u||c->is_sibling_tail||c->x64_preserve_none||
     c->x64_tls_gd||c->x64_ms_abi||c->sysv_ret_abi||p->bank.obj[id].kind==2||
     p->bank.obj[id].kind>=5)return 0;
  (void)L;if(p->parallel_call[vi])return 1;
  if((!c->is_short&&p->map[v->a]==id)||(c->has_vargc_val&&p->map[c->vargc_val]==id))return 0;
  for(unsigned j=0;j<c->nargs;j++)if(p->map[f->call_args[c->arg_start+j].val]==id)return 0;
  return 1;
}
static unsigned x64ra_add_prices(X64RaBank *b,const uint32_t *cost){
  if(b->nprice>=32768)return 0;
  if(b->nprice+1>=b->price_cap){
    unsigned cap=b->price_cap?2*b->price_cap:32;
    void *q=realloc(b->prices,(size_t)cap*sizeof *b->prices);if(!q)return 0;
    b->prices=q;b->price_cap=cap;
  }
  unsigned k=++b->nprice;memcpy(b->prices[k],cost,sizeof *b->prices);return k;
}
static void x64ra_constraints(X64Ra *p,const AirFunction *f,const AirAllocation *a,X64Layout *L,unsigned first) {
  unsigned cs_g=0,gm=0,xm=0;
  for(unsigned j=0;j<L->abi.n_callee_gprs;j++)cs_g|=1u<<L->abi.callee_gprs[j];
  if(!f->c_preserve_none)p->bank.saved|=cs_g;
  gm=(cs_g|x64_call_clobber_gprs())&~((1u<<4)|(1u<<5)|(1u<<L->tmp0)|(1u<<L->tmp1)|(1u<<L->tmp2)|L->pinned_mask);
  xm=f->x64_no_sse?0u:(0xffffu&~((1u<<x64_xmm_tmp0)|(1u<<x64_xmm_tmp1)));
  p->mask[0]=gm;p->mask[1]=xm;
  unsigned max_lastarg[2]={0,0};
  for(unsigned c=0;c<2;c++)for(unsigned r=0;r<16;r++)
    if(p->lastarg[c][r]>max_lastarg[c])max_lastarg[c]=p->lastarg[c][r];
  for(unsigned id=first;id<=p->bank.n;id++){
    X64RaObj *o=p->bank.obj+id;
    if(!o->first||!o->benefit||o->kind==4)continue;
    unsigned allowed=p->mask[o->cls],hard=0,call_forbid=0,nrepair=0;
    uint32_t costs[16]={0};
    if(o->kind==2)allowed&=p->bank.saved; /* only these frame homes have ABI support */
    for(unsigned k=o->first;k;k=p->bank.seg[k].next){
      X64RaSeg s=p->bank.seg[k];
      if(s.start<max_lastarg[o->cls])for(unsigned r=0;r<16;r++)if(s.start<p->lastarg[o->cls][r]) {
        unsigned def=p->which[id];
        if(!def||f->v[def-1].op!=AIR_ARG||!L->arg_is_reg[f->v[def-1].imm]||
           L->arg_loc[f->v[def-1].imm]!=(int)r)hard|=1u<<r;
      }
      unsigned z=x64g_lower_bound(p->bar_pos,p->nbars,s.start>=3?s.start-3:0);
      for(;z<p->nbars&&p->bar_pos[z]<s.end;z++){
        unsigned vi=p->bar_id[z];int call=f->v[vi].op==AIR_CALL;
        if(call?p->bar_pos[z]<s.start:p->bar_pos[z]+3u<=s.start)continue;
        unsigned cm=o->cls?(o->vec_bytes>16u?0xffffu:p->bar_x[z]):p->bar_g[z];
        if(call){
          call_forbid|=cm;
          if(!(cm&allowed))continue;
          if(nrepair>=512||!x64ra_call_bridgeable(p,f,L,id,vi,s,p->bar_pos[z])){hard|=cm;continue;}
          ++nrepair;
          uint32_t cost=4u*x64ra_w(p,p->pb[vi])+4u; /* store+reload and static bytes */
          for(unsigned m=cm&allowed;m;m&=m-1u){
            unsigned r=__builtin_ctz(m);costs[r]=UINT32_MAX-costs[r]<cost?UINT32_MAX:costs[r]+cost;
          }
        }
        else hard|=cm;
      }
    }
    o->mask=allowed&~(hard|call_forbid);
    unsigned alternatives=allowed&call_forbid&~hard;
    for(unsigned m=alternatives;m;m&=m-1u){
      unsigned r=__builtin_ctz(m);
      if((uint64_t)costs[r]>=o->benefit+o->aff_w+o->fixed_w)alternatives&=~(1u<<r);
    }
    if(alternatives&&(o->price=x64ra_add_prices(&p->bank,costs)))o->bridge_mask=alternatives;
    (void)a;
  }
}
#include "x64_ra_islands.h"
#include "x64_ra_carriers.h"
/* A spilled SSA root remains the canonical edge location. Build a sparse
 * reload region for its repeated selected reads inside one block. The region
 * enters at the first VGET, is immutable, and needs no exit write. Its AIR
 * reads are rebound only IF a legal register pays for the actual entry load.
 * Do not turn a single memory operand into a gratuitous load instruction. */
static int x64ra_region_children(X64Ra *p,const AirFunction *f,const AirAllocation *a,X64Layout *L) {
  unsigned base=p->bank.n+1;
  unsigned *buf=calloc((size_t)f->nv+2*(size_t)base,sizeof *buf);
  if(!buf)return 0;
  unsigned *child=buf,*last=child+f->nv,*epoch=last+base;
  for(unsigned b=0;b<f->nb;b++){
    unsigned end=f->block[b].end;
    for(unsigned i=f->block[b].start;i<end;i++){
      const AirValue *v=f->v+i;unsigned parent=p->map[i];
      if(v->op==AIR_VSET&&a->last[i]){
        unsigned id=x64ra_var_obj(p,i,v->imm);if(id&&id<base)epoch[id]=0;
      }
      if(v->op!=AIR_VGET||v->aux||!p->bind.skip[i]||!parent||p->edge_of[i]||
         !p->read_count[i]||p->edge_read[i]||p->bank.obj[parent].color>=0||p->bank.obj[parent].fp_gpr)continue;
      unsigned kind=p->bank.obj[parent].kind;
      if(kind!=1&&(kind!=0||!p->x->value[parent].home))continue;
      unsigned id=epoch[parent]==b+1u?last[parent]:0, at=x64ra_at(b,i);
      if(!id||at>p->uses[id]+64u){
        if(p->bank.n+1>=p->shape_cap||p->bank.n-base+1u>=32768u)continue;
        id=++p->bank.n;epoch[parent]=b+1u;last[parent]=id;
        p->bank.obj[id]=(X64RaObj){.origin=parent,.parent=parent,.kind=5,.cls=p->bank.obj[parent].cls,.vec_bytes=p->bank.obj[parent].vec_bytes};
        p->which[id]=i+1;p->start[id]=at;
      }
      unsigned until=x64ra_capture_bound(p,f,a,L,i);
      if(until>p->uses[id])p->uses[id]=until;child[i]=id;
      p->bank.obj[id].benefit+=(uint64_t)p->read_units[i]*x64ra_w(p,b);
    }
  }
  for(unsigned id=base;id<=p->bank.n;id++){
    unsigned b=p->pb[p->which[id]-1],entry=x64ra_w(p,b);
    X64RaObj *o=p->bank.obj+id;
    o->benefit=o->benefit>entry?o->benefit-entry:0;
    if(o->benefit&&!x64ra_seg(&p->bank,id,p->start[id],p->uses[id])){free(buf);return 0;}
  }
  for(unsigned i=0;i<f->nv;i++)if(child[i]&&!x64ra_child_endpoints(p,child[i],i)){free(buf);return 0;}
  x64ra_constraints(p,f,a,L,base);
  if(!x64ra_place_range(&p->bank,base,1)){free(buf);return 0;}
  for(unsigned i=0;i<f->nv;i++)if(child[i]&&p->bank.obj[child[i]].color>=0){
    unsigned id=child[i];p->map[i]=id;
    if(p->which[id]==i+1){p->bind.skip[i]=0;++p->regions;}
  }
  free(buf);return 1;
}
/* SysV x86-64 has no callee-saved XMM registers. Preserve spilled scalar
 * f64/f32 values that cross calls in a free callee-saved GPR (movq/vmovq),
 * avoiding stack frame allocation and spill/reload memory traffic. */
static void x64ra_promote_fp_to_gpr(X64Ra *p,const AirFunction *f) {
#if AIR_X64_WIN64
  (void)p;(void)f;return;
#else
  if(f->has_setjmp||f->x64_gnu_setjmp||f->x64_no_sse||!p->bank.budget)return;
  unsigned cs_avail=p->bank.saved&p->mask[0];
  if(!cs_avail)return;
  unsigned ncand=0;
  for(unsigned id=1;id<=p->bank.n;id++){
    const X64RaObj *o=p->bank.obj+id;
    if(o->cls==1&&!o->vec_bytes&&o->color<0&&!o->fp_gpr&&o->first&&o->benefit&&
       (o->kind==0||o->kind==1))++ncand;
  }
  if(!ncand)return;
  /* AIR_FMA reads its third operand directly from a spill slot when uncolored;
   * exclude any object consumed as an FMA addend from GPR preservation. */
  uint8_t *fma_c=NULL;
  for(unsigned i=0;i<f->nv;i++){
    if(f->v[i].op==AIR_FMA&&p->map[f->v[i].c]){
      if(!fma_c){fma_c=calloc((size_t)p->bank.n+1u,1);if(!fma_c)return;}
      fma_c[p->map[f->v[i].c]]=1;
    }
  }
  X64RaPriority *q=malloc((size_t)ncand*sizeof *q);
  if(!q){free(fma_c);return;}
  unsigned nq=0;
  for(unsigned id=1;id<=p->bank.n;id++){
    const X64RaObj *o=p->bank.obj+id;
    if(o->cls==1&&!o->vec_bytes&&o->color<0&&!o->fp_gpr&&o->first&&o->benefit&&
       (o->kind==0||o->kind==1)&&!(fma_c&&fma_c[id]))
      q[nq++]=(X64RaPriority){o->benefit,id};
  }
  free(fma_c);
  if(!nq){free(q);return;}
  x64ra_sort_prio(q,nq);
  unsigned max_la=0;
  for(unsigned r=0;r<16;r++)if(p->lastarg[0][r]>max_la)max_la=p->lastarg[0][r];
  unsigned sh=p->bank.occ_shift;
  uint64_t open_thresh=p->bank.open_cost>>1;
  for(unsigned qi=0;qi<nq&&p->bank.budget;qi++){
    unsigned id=q[qi].id;
    X64RaObj *o=p->bank.obj+id;
    unsigned legal=cs_avail;
    uint64_t sp=0;
    for(unsigned k=o->first;k&&legal;k=p->bank.seg[k].next){
      X64RaSeg sg=p->bank.seg[k];
      if(p->bank.occ_ready)sp|=x64ra_seg_bits(sg.start,sg.end,sh);
      if(sg.start<max_la)for(unsigned r=0;r<16;r++)if(sg.start<p->lastarg[0][r])legal&=~(1u<<r);
      unsigned z=x64g_lower_bound(p->bar_pos,p->nbars,sg.start>=3u?sg.start-3u:0u);
      for(;z<p->nbars&&p->bar_pos[z]<sg.end&&legal;z++){
        unsigned vi=p->bar_id[z];int is_call=f->v[vi].op==AIR_CALL;
        if(is_call?p->bar_pos[z]<sg.start:p->bar_pos[z]+3u<=sg.start)continue;
        legal&=~p->bar_g[z];
      }
    }
    if(!legal)continue;
    int pick=-1;
    /* Prefer an already-opened callee-saved GPR first (0 open cost). */
    for(unsigned pass=0;pass<2&&pick<0;pass++){
      unsigned m=pass?(legal&~p->bank.opened):(legal&p->bank.opened);
      if(pass&&o->benefit<open_thresh)continue;
      for(;m&&p->bank.budget;m&=m-1u){
        unsigned r=__builtin_ctz(m);
        if(p->bank.occ_ready&&!(sp&p->bank.occ[0][r])){pick=(int)r;break;}
        int ok=1;
        for(unsigned k=o->first;k&&ok;k=p->bank.seg[k].next){
          const X64RaSeg *sg=p->bank.seg+k;
          if(p->bank.occ_ready&&!(x64ra_seg_bits(sg->start,sg->end,sh)&p->bank.occ[0][r]))continue;
          ok=x64ra_clear_seg(&p->bank,p->bank.tree[0][r],sg->start,sg->end);
        }
        if(ok){pick=(int)r;break;}
      }
    }
    if(pick<0)continue;
    unsigned r=(unsigned)pick;
    unsigned root=p->bank.tree[0][r];
    for(unsigned k=o->first;k;k=p->bank.seg[k].next)root=x64ra_insert(p->bank.seg,root,k);
    p->bank.tree[0][r]=root;
    if(p->bank.occ_ready&&sp){
      o->span=sp;
      uint32_t *cnt=p->bank.bcnt[0][r];uint64_t mask=p->bank.occ[0][r];
      for(uint64_t mm=sp;mm;mm&=mm-1u){
        unsigned b=(unsigned)__builtin_ctzll(mm);
        if(!cnt[b]++)mask|=UINT64_C(1)<<b;
      }
      p->bank.occ[0][r]=mask;
    }
    ++p->bank.open_count[r];p->bank.opened|=1u<<r;
    o->fp_gpr=(uint8_t)(r+1u);
    o->evicted=2u; /* Pin in GPR tree against later reload-region evictions. */
    p->bind.has_fp_gpr=1;
  }
  free(q);
#endif
}
typedef struct {unsigned id,lo,hi;} X64RaSlotRange;
#define X64RA_SLOT_LESS(a,b) ((a).lo!=(b).lo?(a).lo<(b).lo:(a).id<(b).id)
AIR_DEFINE_SORT(x64ra_sort_slot,X64RaSlotRange,X64RA_SLOT_LESS)
typedef struct { unsigned item, hi, next; } X64RaSlotNode;
static int x64ra_objs_overlap(const X64RaBank *b,unsigned a,unsigned c,
                              uint64_t spa,uint64_t spc,unsigned *budget) {
  if(!(spa&spc))return 0;
  const X64RaSeg *seg=b->seg;
  unsigned head=b->obj[c].first,left=*budget;
  for(unsigned ka=b->obj[a].first;ka;){
    const X64RaSeg *x=seg+ka;
    unsigned as=x->start,ae=x->end;
    for(unsigned kc=head;kc;){
      const X64RaSeg *y=seg+kc;
      if(!--left || (as<y->end && y->start<ae)){*budget=left;return 1;}
      kc=y->next;
    }
    ka=x->next;
  }
  *budget=left;return 0;
}
enum {X64RA_SLOT_BLOCK=16u};
typedef struct {unsigned lo,hi;} X64RaSlotSeg;
typedef struct {unsigned at,n,block;} X64RaSlotList;
/* A missing bucket rules out intersection; a bucket hit is never enough
 * to prove one. An exact hit keeps its original ordinal in y. */
static int x64ra_packed_overlap(const X64RaSlotSeg *segs,const uint64_t *masks,
                                unsigned shift,uint64_t cspan,
                                const X64RaSlotList *x,const X64RaSlotList *y,
                                unsigned *budget) {
  unsigned left=*budget,yn=y->n;
  const X64RaSlotSeg *xs=segs+x->at,*ys=segs+y->at;
  const uint64_t *ym=masks+y->block;
  for(unsigned i=0;i<x->n;i++){
    unsigned lo=xs[i].lo,hi=xs[i].hi;
    /* The old loop predecrements before it compares. A starting zero
     * wraps on its first tick; a positive exhausted budget reports a
     * conservative collision even for this otherwise-disjoint pair. */
    unsigned n=left && left<=yn ? left-1u : yn;
    uint64_t span=x64ra_seg_bits(lo,hi,shift);
    if(span&cspan)for(unsigned j=0;j<n;){
      unsigned end=n-j<X64RA_SLOT_BLOCK?n:j+X64RA_SLOT_BLOCK;
      if(span&ym[j/X64RA_SLOT_BLOCK])for(unsigned k=j;k<end;k++)
        if(lo<ys[k].hi && ys[k].lo<hi){*budget=left-(k+1u);return 1;}
      j=end;
    }
    if(n!=yn){*budget=0;return 1;}
    left-=n;
  }
  *budget=left;return 0;
}
static int x64ra_assign_slots(X64Ra *p,unsigned *slots) {
  X64RaSlotRange *q=malloc((size_t)(p->bank.n+1)*sizeof *q);
  uint64_t *spans=calloc((size_t)(p->bank.n+1),sizeof *spans);
  if(!q||!spans){free(q);free(spans);return 0;}
  unsigned sh=p->bank.occ_shift;
  if(!p->bank.occ_ready){
    unsigned max_end=1u;
    for(unsigned k=1;k<=p->bank.ns;k++)if(p->bank.seg[k].end>max_end)max_end=p->bank.seg[k].end;
    sh=0;while((max_end>>sh)>=64u)++sh;
  }
  /* Optional scratch; an allocation miss preserves the linked fallback. */
  X64RaSlotList *lists=NULL;
  X64RaSlotSeg *segs=NULL;uint64_t *masks=NULL;
  unsigned n=0,used=0,total_nodes=0,nrange=0;
  for(unsigned id=1;id<=p->bank.n;id++){
    X64RaObj *o=p->bank.obj+id;if(!o->first||(o->color>=0&&!o->bridge)||o->fp_gpr||o->kind==2||o->kind>=5)continue;
    unsigned lo=UINT_MAX,hi=0;uint64_t sp=0;
    for(unsigned k=o->first;k;k=p->bank.seg[k].next){
      if(p->bank.seg[k].start<lo)lo=p->bank.seg[k].start;
      if(p->bank.seg[k].end>hi)hi=p->bank.seg[k].end;
      ++nrange;
      sp|=x64ra_seg_bits(p->bank.seg[k].start,p->bank.seg[k].end,sh);
    }
    spans[id]=sp;
    q[n++]=(X64RaSlotRange){id,lo,hi};
    total_nodes+=o->vec_bytes?(unsigned)(o->vec_bytes/8u):1u;
  }
  x64ra_sort_slot(q,n);
  unsigned cap=64u;
  uint32_t *slot_hi=calloc(cap,sizeof *slot_hi);
  uint64_t *slot_occ=calloc(cap,sizeof *slot_occ);
  unsigned *slot_head=calloc(cap,sizeof *slot_head);
  X64RaSlotNode *nodes=malloc((size_t)(total_nodes+1u)*sizeof *nodes);
  if(!slot_hi||!slot_occ||!slot_head||!nodes){
    free(slot_hi);free(slot_occ);free(slot_head);free(nodes);free(q);free(spans);return 0;
  }
  /* Preserve the segment list order: it determines both the first hit
   * and the exact tick at which the collision budget is exhausted. The
   * summaries reject only consecutive blocks of that original order.
   * Build only after all mandatory allocations, and never require this
   * cache for correctness. n <= nrange <= bank.ns for live slot ranges. */
  if(n>1 && nrange>n){
    size_t group_cap=(size_t)n+nrange/X64RA_SLOT_BLOCK;
    size_t bytes=group_cap*sizeof *masks+(size_t)n*sizeof *lists+(size_t)nrange*sizeof *segs;
    masks=malloc(bytes);
    if(masks){
      lists=(X64RaSlotList *)(masks+group_cap);
      segs=(X64RaSlotSeg *)(lists+n);
      unsigned count=0,ng=0;
      for(unsigned i=0;i<n;i++){
        unsigned at=count,block=ng;
        for(unsigned k=p->bank.obj[q[i].id].first;k;k=p->bank.seg[k].next){
          const X64RaSeg *sg=p->bank.seg+k;
          if((count-at)%X64RA_SLOT_BLOCK==0)masks[ng++]=0;
          masks[ng-1u]|=x64ra_seg_bits(sg->start,sg->end,sh);
          segs[count++]=(X64RaSlotSeg){sg->start,sg->end};
        }
        lists[i]=(X64RaSlotList){at,count-at,block};
      }
    }
  }
  unsigned nnode=0;
  for(unsigned i=0;i<n;i++){
    unsigned id=q[i].id,lo=q[i].lo,hi=q[i].hi;
    X64RaObj *o=p->bank.obj+id;
    unsigned w=o->vec_bytes?(unsigned)(o->vec_bytes/8u):1u;
    uint64_t sp=spans[id];
    unsigned budget=4096u,s=0;
    for(;;s+=w){
      int ok=1;
      for(unsigned j=0;j<w&&ok;j++){
        unsigned idx=s+j;
        if(idx>=used||slot_hi[idx]<=lo||!(slot_occ[idx]&sp))continue;
        for(unsigned nd=slot_head[idx];nd;nd=nodes[nd].next){
          if(nodes[nd].hi<=lo)continue;
          unsigned other=nodes[nd].item,oid=q[other].id;
          if(!(sp&spans[oid]))continue;
          if(masks?x64ra_packed_overlap(segs,masks,sh,spans[oid],&lists[i],&lists[other],&budget):
              x64ra_objs_overlap(&p->bank,id,oid,sp,spans[oid],&budget)){
            ok=0;break;
          }
        }
      }
      if(ok)break;
    }
    if(s+w>cap){
      unsigned nc=cap;while(nc<s+w)nc*=2u;
      uint32_t *nhi=realloc(slot_hi,(size_t)nc*sizeof *nhi);
      uint64_t *nocc=realloc(slot_occ,(size_t)nc*sizeof *nocc);
      unsigned *nhd=realloc(slot_head,(size_t)nc*sizeof *nhd);
      if(masks&&(!nhi||!nocc||!nhd)){
        /* Release optional storage before retrying any failed mandatory
         * growth; successful reallocs already own their new pointer. */
        free(masks);masks=NULL;
        if(!nhi)nhi=realloc(slot_hi,(size_t)nc*sizeof *nhi);
        if(!nocc)nocc=realloc(slot_occ,(size_t)nc*sizeof *nocc);
        if(!nhd)nhd=realloc(slot_head,(size_t)nc*sizeof *nhd);
      }
      if(!nhi||!nocc||!nhd){
        free(nhi?nhi:slot_hi);free(nocc?nocc:slot_occ);free(nhd?nhd:slot_head);
        free(masks);free(nodes);free(q);free(spans);return 0;
      }
      memset(nhi+cap,0,(size_t)(nc-cap)*sizeof *nhi);
      memset(nocc+cap,0,(size_t)(nc-cap)*sizeof *nocc);
      memset(nhd+cap,0,(size_t)(nc-cap)*sizeof *nhd);
      slot_hi=nhi;slot_occ=nocc;slot_head=nhd;cap=nc;
    }
    for(unsigned j=0;j<w;j++){
      unsigned idx=s+j;
      if(hi>slot_hi[idx])slot_hi[idx]=hi;
      slot_occ[idx]|=sp;
      nodes[++nnode]=(X64RaSlotNode){i,hi,slot_head[idx]};
      slot_head[idx]=nnode;
    }
    if(s+w>used)used=s+w;
    o->slot=(int)s;
  }
  free(masks);free(slot_hi);free(slot_occ);free(slot_head);free(nodes);
  *slots=used;free(q);free(spans);return 1;
}
static int x64ra_place_of(const X64Ra *p,unsigned id,X64RaPlace *out) {
  if(!id||id>p->bank.n)return 0;const X64RaObj *o=p->bank.obj+id;
  if(o->color>=0){*out=(X64RaPlace){o->cls?X64_RA_XMM:X64_RA_GPR,(unsigned)o->color,o->vec_bytes};return 1;}
  if(o->fp_gpr){*out=(X64RaPlace){X64_RA_GPR,(unsigned)(o->fp_gpr-1u),0};return 1;}
  if(o->slot>=0){*out=(X64RaPlace){X64_RA_SLOT,(unsigned)o->slot,o->vec_bytes};return 1;}
  return 0;
}
static int x64ra_value_place(X64Ra *p,const AirFunction *f,unsigned vi,X64RaPlace *loc) {
  if(vi>=f->nv)return 0;
  const AirValue *v=f->v+vi;
  /* x64_read_gpr uses the already extended numeric word. Width-tagged
   * integers are not GVN literals but have exactly these bits at the
   * physical boundary; relocatable/symbolic values never qualify. */
  if(v->op==AIR_IMM&&!v->symbol_kind&&(!v->aux||(air_int_width(v->type)&&
     (v->aux==1||v->aux==2||v->aux==4||v->aux==8)))){*loc=(X64RaPlace){X64_RA_CONST,(uint64_t)v->imm};return 1;}
  return x64ra_place_of(p,p->map[vi],loc);
}
typedef struct {unsigned id,lo,hi;} X64RaExtent;
#define X64RA_EXTENT_LESS(a,b) ((a).id!=(b).id?(a).id<(b).id:(a).lo<(b).lo)
AIR_DEFINE_SORT(x64ra_sort_extent,X64RaExtent,X64RA_EXTENT_LESS)
/* Resolve a selected reference at the point where it is used. Physical
 * reads, definitions and boundary programs share the location of their
 * SSA object; AirAllocation.reg/spill are cached selector views, not a
 * second color choice. Negative marker-only values use the existing
 * literal/remat path. An unexpected late read is not a valid placement. */
static int x64ra_var_at(void *ctx,unsigned pos,int *r,int *spill){
  const X64Ra *p=ctx;if(!p->web)return 0;
  unsigned id=p->web[pos];if(!id)return 0;
  const X64RaObj *o=p->bank.obj+id;
  if(o->fp_gpr){*r=-1;*spill=X64_SPILL_FP_GPR_BASE-(int)(o->fp_gpr-1u);return 1;}
  if(o->color<0&&o->slot<0)return 0;
  *r=o->color;*spill=o->slot;return 1;
}
/* Suppressing a producer must not erase a defining write for a phi,
 * another local view, or a coalesced mutable home. Check the original
 * object as well as the selected operand ledger for this particular ref. */
static int x64ra_sole_local_read(void *ctx,unsigned ref,unsigned use){
  const X64Ra *p=ctx;
  unsigned id=p->map[ref];
  return id && id<=p->x->max_id && p->x->value[id].root==id &&
         !p->x->value[id].home && p->which[id]==ref+1u && p->count[id]==1 &&
         !p->edge_read[ref] && (use>=p->l->out.block[p->pb[ref]].end || !p->bind.skip[use]) &&
         p->read_count[ref]==1 && p->read_end[ref]==use+1u;
}
static int x64ra_two_local_reads(void *ctx,unsigned ref,unsigned use1,unsigned use2){
  const X64Ra *p=ctx;
  unsigned id=p->map[ref];
  return id && id<=p->x->max_id && p->x->value[id].root==id &&
         !p->x->value[id].home && p->which[id]==ref+1u && p->count[id]==1 &&
         !p->edge_read[ref] &&
         (use1>=p->l->out.block[p->pb[ref]].end || !p->bind.skip[use1]) &&
         (use2>=p->l->out.block[p->pb[ref]].end || !p->bind.skip[use2]) &&
         p->read_count[ref]==2 && p->read_end[ref]==use2+1u;
}
static int x64ra_location_at(void *ctx,unsigned ref,unsigned pos,int def,int *r,int *spill){
  const X64Ra *p=ctx;unsigned id=p->map[ref];if(!id)return 0;
  const X64RaObj *o=p->bank.obj+id;if(o->color<0&&o->slot<0&&!o->fp_gpr)return def==1?0:-1;
  if(pos<ref||(def!=1&&(!p->view_end[ref]||pos>=p->view_end[ref]))){
    if(def!=2&&p->trace)fprintf(stderr,"ssa-location veto ref=%u id=%u pos=%u bound=%u def=%d\n",ref,id,pos,p->view_end[ref],def);
    return -1;
  }
  if(o->fp_gpr){*r=-1;*spill=X64_SPILL_FP_GPR_BASE-(int)(o->fp_gpr-1u);return 1;}
  *r=o->color;*spill=o->slot;return 1;
}
static int x64ra_machine_places(X64Ra *p,const AirFunction *f,const AirAllocation *a){
  free(p->view_end);p->view_end=calloc(f->nv+1u,sizeof *p->view_end);
  if(!p->view_end)return 0;
  /* Fast path: objects with <= 8 segments are checked directly via their
   * intrusive segment list in O(1), avoiding sorting/searching >95% of all
   * segments. Only build the sorted extent array for objects with > 8 segs. */
  unsigned n_big=0;
  for(unsigned id=1;id<=p->bank.n;id++){
    const X64RaObj *o=p->bank.obj+id;
    if(o->nseg>8u && (o->color>=0||o->slot>=0||o->fp_gpr)) n_big+=o->nseg;
  }
  X64RaExtent *ranges=NULL;
  unsigned n=0;
  if(n_big){
    ranges=malloc((size_t)n_big*sizeof *ranges);
    if(!ranges)return 0;
    for(unsigned j=1;j<=p->bank.ns;j++){
      const X64RaSeg s=p->bank.seg[j];const X64RaObj *o=p->bank.obj+s.obj;
      if(o->nseg<=8u || (o->color<0&&o->slot<0&&!o->fp_gpr))continue;
      ranges[n++]=(X64RaExtent){s.obj,s.start,s.end};
    }
    x64ra_sort_extent(ranges,n);
  }
  for(unsigned i=0;i<f->nv;i++)p->view_end[i]=a->last[i]>p->read_end[i]?a->last[i]:p->read_end[i];
  for(unsigned j=0;j<p->noperand;j++){
    X64RaOperand e=p->operand[j];unsigned b=p->pb[e.producer],id=p->map[e.producer],src=p->canonical[e.producer];
    if(!id||b>=f->nb||e.consumer>f->block[b].end||e.consumer<e.producer||
       (id!=src&&p->bank.obj[id].parent!=src)){free(ranges);return 0;}
    unsigned end=e.consumer==f->block[b].end?x64ra_endpos(f,b):x64ra_at(b,e.consumer)+e.phase;
    if(e.edge&&e.consumer<f->block[b].end&&p->bind.skip[e.consumer]&&f->v[e.consumer].op==AIR_VSET)
      end=x64ra_endpos(f,b);
    const X64RaObj *o=p->bank.obj+id;
    if(o->nseg<=8u){
      if(o->color<0&&o->slot<0&&!o->fp_gpr){free(ranges);return 0;}
      int covered=0;
      for(unsigned k=o->first;k;k=p->bank.seg[k].next){
        const X64RaSeg *s=p->bank.seg+k;
        if(s->start<end && s->end>=end){covered=1;break;}
      }
      if(!covered){
        if(p->trace)fprintf(stderr,"ssa-location missing interval id=%u producer=%u consumer=%u end=%u kind=%u src=%u edge=%u b=%u\n",id,e.producer,e.consumer,end,o->kind,src,e.edge,b);
        free(ranges);return 0;
      }
      continue;
    }
    unsigned lo=0,hi=n;
    while(lo<hi){unsigned mid=lo+(hi-lo)/2u;X64RaExtent v=ranges[mid];
      if(v.id<id||(v.id==id&&v.lo<end))lo=mid+1;else hi=mid;}
    if(!lo||ranges[lo-1].id!=id||ranges[lo-1].hi<end){
      if(p->trace)fprintf(stderr,"ssa-location missing interval id=%u producer=%u consumer=%u end=%u kind=%u src=%u edge=%u b=%u best=%u:%u:%u\n",id,e.producer,e.consumer,end,o->kind,src,e.edge,b,lo?ranges[lo-1].id:0,lo?ranges[lo-1].lo:0,lo?ranges[lo-1].hi:0);
      free(ranges);return 0;
    }
  }
  free(ranges);return 1;
}
static int x64ra_commit_bridges(X64Ra *p,const AirFunction *f,X64Layout *l){
  for(unsigned id=1;id<=p->bank.n;id++){
    const X64RaObj *o=p->bank.obj+id;if(o->color<0||!o->bridge)continue;
    if(o->slot<0||!o->price)return 0;
    uint64_t paid=0;
    for(unsigned k=o->first;k;k=p->bank.seg[k].next){
      X64RaSeg s=p->bank.seg[k];
      unsigned z=x64g_lower_bound(p->bar_pos,p->nbars,s.start);
      for(;z<p->nbars&&p->bar_pos[z]<s.end;z++){
        unsigned vi=p->bar_id[z];if(f->v[vi].op!=AIR_CALL)continue;
        if(!((o->cls?(o->vec_bytes>16u?0xffffu:p->bar_x[z]):p->bar_g[z])&(1u<<o->color)))continue;
        if(!x64ra_call_bridgeable(p,f,l,id,vi,s,p->bar_pos[z]))return 0;
        unsigned o_w=o->vec_bytes?(unsigned)(o->vec_bytes/8u):1u;
        for(unsigned j=p->bind.bridge_head[vi];j;j=p->bind.bridge[j].next){
          X64RaBridge other=p->bind.bridge[j];
          unsigned other_w=other.vec_bytes?(unsigned)(other.vec_bytes/8u):1u;
          if((other.reg==o->color&&other.cls==o->cls)||
             (other.slot<(unsigned)o->slot+o_w&&(unsigned)o->slot<other.slot+other_w))return 0;
        }
        if(p->bind.nbridge>=262144u)return 0;
        if(p->bind.nbridge+1u>=p->bind.cbridge){
          unsigned cap=p->bind.cbridge?2u*p->bind.cbridge:64u;
          void *q=realloc(p->bind.bridge,(size_t)cap*sizeof *p->bind.bridge);if(!q)return 0;
          p->bind.bridge=q;p->bind.cbridge=cap;
        }
        unsigned j=++p->bind.nbridge;
        p->bind.bridge[j]=(X64RaBridge){p->bind.bridge_head[vi],id,(unsigned)o->slot,o->cls,(uint8_t)o->color,o->vec_bytes};
        p->bind.bridge_head[vi]=j;paid+=4u*x64ra_w(p,p->pb[vi])+4u;
      }
    }
    if(paid!=x64ra_bridge_cost(&p->bank,o,(unsigned)o->color))return 0;
  }
  l->graph_splits=p->bind.nbridge!=0;return 1;
}
/* Final-physical congruence, not speculative graph contraction. Each union
 * joins distinct original SSA identities that actually have the same home
 * on a demanded phi edge. Repeated predictions or repeated edges do not
 * increment the coalescence count a second time. */
static unsigned x64ra_congruence(unsigned *forest,unsigned id){
  while(forest[id]!=id){forest[id]=forest[forest[id]];id=forest[id];}
  return id;
}
/* In the cheap scalar mode, every original phi has its canonical backing.
 * Absence of optional island tables is an exact representation of no island. */
static unsigned x64ra_phi_region(const X64Ra *p,unsigned id){return p->phi_region?p->phi_region[id]:0;}
static int x64ra_only_region(const X64Ra *p,unsigned id){return p->only_region&&p->only_region[id];}
static int x64ra_resolve(X64Ra *p,const AirFunction *f,X64Layout *L) {
  AirCross *x=p->x;AirCrossLower *l=p->l;
  /* The region-construction endpoint vector is dead after assignment. */
  unsigned *forest=p->uses;
  for(unsigned id=1;id<=x->max_id;id++){forest[id]=id;if(p->bank.obj[id].first)++x->request->ranges;}
  /* Index physical live-ins independently of the copy list. New local
   * definitions at the first instruction are NOT entry requirements.
   * Only blocks targeted by an edge transfer query p->entry_head. */
  p->entry_head=calloc(f->nb,sizeof *p->entry_head);p->entry_mark=calloc(p->bank.n+1,sizeof *p->entry_mark);
  p->entry_next=calloc(p->bank.ns+1,sizeof *p->entry_next);
  if(!p->entry_head||!p->entry_mark||!p->entry_next)return 0;
  if(p->ne){
    uint8_t *want=calloc(f->nb,1);
    if(!want)return 0;
    unsigned min_st=UINT_MAX,max_st=0;uint64_t bloom=0;
    for(unsigned e=0;e<p->ne;e++){
      unsigned tb=p->edge[e].target;
      if(tb<f->nb&&!want[tb]){
        want[tb]=1;unsigned st=x64ra_at(tb,f->block[tb].start);
        if(st<min_st)min_st=st;
        if(st>max_st)max_st=st;
        bloom|=UINT64_C(1)<<((st>>2)&63u);
      }
    }
    for(unsigned k=1;k<=p->bank.ns;k++){
      const X64RaSeg s=p->bank.seg[k];unsigned id=s.obj;
      if((s.start&3u)||s.start<min_st||s.start>max_st||
         !(bloom&(UINT64_C(1)<<((s.start>>2)&63u)))||
         p->bank.obj[id].kind==2||p->bank.obj[id].kind==5||
         (p->bank.obj[id].color<0&&p->bank.obj[id].slot<0&&!p->bank.obj[id].fp_gpr)||
         (id<=x->max_id&&x64ra_only_region(p,id)))continue;
      unsigned lo=0,hi=f->nb;
      while(lo<hi){unsigned mid=lo+(hi-lo)/2;
        if(x64ra_at(mid,f->block[mid].start)<s.start)lo=mid+1;else hi=mid;}
      if(lo==f->nb||!want[lo]||x64ra_at(lo,f->block[lo].start)!=s.start)continue;
      if(p->def[id]==lo+1&&p->which[id])continue;
      if(p->bank.obj[id].kind==1||p->bank.obj[id].kind==4) {
        const AirBlock *bb=f->block+lo;
        if(bb->start<bb->end){
          const AirValue *v=f->v+bb->start;
          if(v->op==AIR_VSET&&x64ra_var_obj(p,bb->start,v->imm)==id)continue;
        }
      }
      p->entry_next[k]=p->entry_head[lo];p->entry_head[lo]=k;
    }
    free(want);
  }
  for(unsigned e=0;e<p->ne;e++){
    X64RaEdge *v=p->edge+e;
#define EDGE_REJECT() do{if(p->trace)fprintf(stderr,"ssa-edge-reject edge=%u block=%u target=%u proof-line=%d\n",v->edge,v->block,v->target,__LINE__);return 0;}while(0)
    if(v->block>=f->nb || v->target>=f->nb || p->bind.index[v->block])EDGE_REJECT();
    const AirBlock *bb=f->block+v->block;
    if(bb->exit==AIR_NEXT?v->target!=v->block+1u:bb->exit!=AIR_JMP||bb->target!=v->target)EDGE_REJECT();
    X64RaCopy copies[X64_RA_EDGE_MAX],contract[X64_RA_EDGE_MAX];unsigned n=0,m=0,pairs=0;
    for(unsigned i=v->lo;i<v->hi;i++){
      const AirValue *d=f->v+i;if(d->op!=AIR_VSET)continue;
      if(d->imm>=l->nlocations)EDGE_REJECT();
      unsigned dst=p->var[d->imm];
      if(dst&&dst<=x->max_id&&x->value[dst].phi&&!p->selected_demand[dst])continue;
      if(n==X64_RA_EDGE_MAX)EDGE_REJECT();
      if(!x64ra_value_place(p,f,d->a,&copies[n].src)){
        if(p->trace){const AirValue *src=f->v+d->a;
          fprintf(stderr,"ssa-edge missing source vi=%u op=%u type=%u aux=%d imm=%llu obj=%u dst=%u\n",
                  d->a,src->op,src->type,src->aux,(unsigned long long)src->imm,p->map[d->a],dst);}
        EDGE_REJECT();
      }
      unsigned region=x64ra_phi_region(p,dst);
      if(region&&!x64ra_only_region(p,dst)){
        if(n+1==X64_RA_EDGE_MAX||!x64ra_place_of(p,region,&copies[n].dst))EDGE_REJECT();
        copies[n+1].src=copies[n].src;++n;
      }
      if(!x64ra_place_of(p,x64ra_only_region(p,dst)?region:dst,&copies[n].dst))EDGE_REJECT();
      /* air_cross_input_read emits one fresh VGET for nonlocal inputs.
       * Count only real suppressed read/write pairs, not local/literal
       * inputs or a PRE expression; these do not replace two records. */
      if(d->a>=v->lo&&d->a<v->hi&&f->v[d->a].op==AIR_VGET&&
         f->v[d->a].imm<l->nlocations&&p->bind.skip[d->a]&&p->bind.skip[i])++pairs;
      n++;
    }
    if(p->site)for(unsigned k=p->site[v->block].head;k;k=p->cut[k].next){
      X64RaCut a=p->cut[k];if(p->bank.obj[a.child].color<0)continue;
      if(n==X64_RA_EDGE_MAX||!x64ra_place_of(p,a.child,&copies[n].dst))EDGE_REJECT();
      if(a.source){if(!x64ra_value_place(p,f,a.source-1u,&copies[n].src))EDGE_REJECT();}
      else if(!x64ra_place_of(p,p->bank.obj[a.child].parent,&copies[n].src))EDGE_REJECT();
      ++n;
    }
    unsigned succ=x->graph.to[v->edge];
    for(unsigned k=x->head[succ];k;k=x->phi[k].next){
      const AirCrossPhi *phi=x->phi+k;
      const AirCrossInput *in=x->input+phi->first+v->ord;
      if(!p->selected_demand[phi->id]||!air_cross_move(x,phi,in))continue;
      /* Derive region destinations from the original phi, never from
       * the list produced by adapter VSETs or by the copy solver. */
      unsigned id=phi->id,child=x64ra_phi_region(p,id);
      if(m>=X64_RA_EDGE_MAX||in->edge!=v->edge||v->target!=l->block_map[succ]||
         !x64ra_place_of(p,x64ra_only_region(p,id)?child:id,&contract[m].dst))EDGE_REJECT();
      if(in->lhs){
        /* The pure expression is evaluated before the bundle; the adapter
         * preserves phi order when recording its local PRE definition. */
        const AirValue *set=NULL;
        for(unsigned j=v->lo;j<v->hi;j++)if(f->v[j].op==AIR_VSET&&p->var[f->v[j].imm]==phi->id){set=f->v+j;break;}
        if(!set||!x64ra_value_place(p,f,set->a,&contract[m].src))EDGE_REJECT();
      }else if(air_cross_literal(x,in->value)){
        contract[m].src=(X64RaPlace){X64_RA_CONST,(uint64_t)x->f->v[in->value-1].imm};
      }else if(air_cross_local_input(x,in->pred,in->value)){
        if(!x64ra_value_place(p,f,l->map[in->value-1],&contract[m].src))EDGE_REJECT();
      }else if(!x64ra_place_of(p,in->value,&contract[m].src))EDGE_REJECT();
      if(!in->lhs&&!air_cross_literal(x,in->value)&&
         x64ra_place_eq(contract[m].src,contract[m].dst)){
        unsigned a=x64ra_congruence(forest,phi->id),b=x64ra_congruence(forest,x->value[in->value].root);
        if(a!=b){forest[b]=a;++x->request->merged;}
      }
      p->entry_mark[id]=e+1;
      if(child){
        if(p->def[child]!=v->target+1||p->bank.obj[child].parent!=id||
           p->bank.obj[child].color<0)EDGE_REJECT();
        p->entry_mark[child]=e+1;
        if(!x64ra_only_region(p,id)){
          if(m+1>=X64_RA_EDGE_MAX||!x64ra_place_of(p,child,&contract[m+1].dst))EDGE_REJECT();
          contract[m+1].src=contract[m].src;++m;
        }
      }
      ++m;
    }
    if(p->site)for(unsigned k=p->site[v->block].proof;k;k=p->proof[k].next){
      X64RaCut q=p->proof[k];unsigned id=p->bank.obj[q.child].parent;
      if(m==X64_RA_EDGE_MAX||!x64ra_place_of(p,q.child,&contract[m].dst))EDGE_REJECT();
      if(!q.source){if(!x64ra_place_of(p,id,&contract[m].src))EDGE_REJECT();}
      else{
        const AirCrossInput *in=x->input+q.source-1;
        if(in->lhs||in->edge!=v->edge)EDGE_REJECT();
        if(air_cross_literal(x,in->value))contract[m].src=(X64RaPlace){X64_RA_CONST,(uint64_t)x->f->v[in->value-1].imm};
        else if(air_cross_local_input(x,in->pred,in->value)){
          if(!x64ra_value_place(p,f,l->map[in->value-1],&contract[m].src))EDGE_REJECT();
        }else if(!x64ra_place_of(p,in->value,&contract[m].src))EDGE_REJECT();
      }
      p->entry_mark[q.child]=e+1;++m;
    }
    X64RaProgram prog;X64RaPlace tmp={X64_RA_GPR,L->tmp2,0},vtmp={X64_RA_XMM,x64_xmm_tmp1,0};
    if(n!=m||!x64ra_parallel_ex(copies,n,tmp,vtmp,&prog)||!x64ra_check_program_ex(contract,m,&prog,tmp,vtmp))EDGE_REJECT();
    for(unsigned k=p->entry_head[v->target];k;k=p->entry_next[k]){
      unsigned id=p->bank.seg[k].obj;if(p->entry_mark[id]==e+1)continue;
      int local=0;if(p->site)for(unsigned j=p->site[v->target].established;j;j=p->proof[j].next)local|=p->proof[j].child==id;
      if(local)continue; /* A certified entry program establishes this destination after the parallel edge. */
      X64RaPlace live;if(!x64ra_place_of(p,id,&live))continue;
      if(!x64ra_place_eq(x64ra_token(&prog,live),live))EDGE_REJECT();
    }
#undef EDGE_REJECT
    if(pairs){++p->paired_edges;p->paired_moves+=pairs;}
    if(!prog.n)continue;
    if(p->bind.used+prog.n>p->bind.cap){
      unsigned cap=2u*p->bind.cap+prog.n+32u;X64RaCopy *q=realloc(p->bind.steps,(size_t)cap*sizeof *q);
      if(!q)return 0;p->bind.steps=q;p->bind.cap=cap;
    }
    p->bind.index[v->block]=p->bind.used+1u;p->bind.length[v->block]=prog.n;
    memcpy(p->bind.steps+p->bind.used,prog.step,prog.n*sizeof *prog.step);p->bind.used+=prog.n;
    if(p->trace>1)fprintf(stderr,"ssa-residency edge=%u block=%u weight=%u transfers=%u steps=%u\n",v->edge,v->block,x64ra_w(p,v->block),m,prog.n);
  }
  /* Checked entry loads run AFTER all edge writes, before any body read.
   * Bind proposals and independent entry contracts separately. Never issue
   * code on an untaken conditional edge. Sources are immutable spill slots. */
  for(unsigned b=0;p->site&&b<f->nb;b++)if(p->site[b].reload){
    X64RaCopy code[X64_RA_EDGE_MAX],expected[X64_RA_EDGE_MAX];unsigned n=0,m=0;
    for(unsigned k=p->site[b].reload;k;k=p->cut[k].next){unsigned c=p->cut[k].child;
      if(p->bank.obj[c].color<0)continue;unsigned root=p->bank.obj[c].parent;
      if(n==X64_RA_EDGE_MAX||!x64ra_place_of(p,c,&code[n].dst)||!x64ra_place_of(p,root,&code[n].src)||
         code[n].src.kind!=X64_RA_SLOT||code[n].dst.kind>X64_RA_XMM)return 0;++n;}
    for(unsigned k=p->site[b].established;k;k=p->proof[k].next){X64RaCut q=p->proof[k];
      if(m==X64_RA_EDGE_MAX||!x64ra_place_of(p,q.child,&expected[m].dst)||
        !x64ra_place_of(p,q.source,&expected[m].src))return 0;++m;}
    X64RaProgram prog;X64RaPlace tmp={X64_RA_GPR,L->tmp2,0},vtmp={X64_RA_XMM,x64_xmm_tmp1,0};
    if(m!=n||!x64ra_parallel_ex(code,n,tmp,vtmp,&prog)||!x64ra_check_program_ex(expected,m,&prog,tmp,vtmp))return 0;
    if(!n)continue;
    if(p->bind.used+prog.n>p->bind.cap){unsigned cap=2u*p->bind.cap+prog.n+32u;
      void *v=realloc(p->bind.steps,(size_t)cap*sizeof *p->bind.steps);if(!v)return 0;p->bind.steps=v;p->bind.cap=cap;}
    p->bind.in_index[b]=p->bind.used+1u;p->bind.in_length[b]=prog.n;
    memcpy(p->bind.steps+p->bind.used,prog.step,prog.n*sizeof *prog.step);p->bind.used+=prog.n;
    if(p->trace>1)fprintf(stderr,"ssa-residency entry block=%u loads=%u weight=%u\n",b,prog.n,x64ra_w(p,b));
  }
  return 1;
}
typedef struct {unsigned lo,hi,id;} X64RaSlotCheck;
#define X64RA_SLOT_CHECK_LESS(a,b) ((a).lo!=(b).lo?(a).lo<(b).lo:(a).id<(b).id)
AIR_DEFINE_SORT(x64ra_sort_slot_check,X64RaSlotCheck,X64RA_SLOT_CHECK_LESS)
static int x64ra_verify_bank(const X64Ra *p){
  /* Verify every colored segment directly via O(S) in-order traversal of the
   * physical register treaps and cross-check total colored segment count. */
  unsigned reg_expected=0,slot_n=0,max_slot=0;
  for(unsigned k=1;k<=p->bank.ns;k++){
    const X64RaSeg s=p->bank.seg[k];const X64RaObj *o=p->bank.obj+s.obj;
    if(o->color>=0){
      if(o->color>=16||o->fp_gpr||!((o->bridge?o->bridge_mask:o->mask)&(1u<<o->color)))return 0;
      ++reg_expected;
    }else if(o->fp_gpr){
      if(o->cls!=1||o->vec_bytes||o->slot>=0||o->fp_gpr>16u||!(p->bank.saved&(1u<<(o->fp_gpr-1u))))return 0;
      ++reg_expected;
    }
    if(o->slot>=0){
      unsigned w=o->vec_bytes?(unsigned)(o->vec_bytes/8u):1u;
      if((unsigned)o->slot%w)return 0;
      slot_n+=w;if((unsigned)o->slot+w>max_slot)max_slot=(unsigned)o->slot+w;
    }
  }
  unsigned *stk=malloc(((size_t)p->bank.ns+1u)*sizeof *stk);
  if(!stk)return 0;
  unsigned reg_seen=0;
  for(unsigned cls=0;cls<2;cls++)for(unsigned r=0;r<16;r++){
    unsigned u=p->bank.tree[cls][r],sp=0,prev_end=0;
    while(u||sp){
      while(u){
        if(sp>=p->bank.ns){free(stk);return 0;}
        stk[sp++]=u;u=p->bank.seg[u].left;
      }
      u=stk[--sp];
      const X64RaSeg *s=p->bank.seg+u;
      const X64RaObj *o=p->bank.obj+s->obj;
      int match_reg=(o->cls==cls&&o->color==(int)r)||(cls==0&&o->cls==1&&o->fp_gpr==(uint8_t)(r+1u));
      if(!match_reg||s->start>=s->end||prev_end>s->start){free(stk);return 0;}
      prev_end=s->end;++reg_seen;
      u=s->right;
    }
  }
  free(stk);
  if(reg_seen!=reg_expected)return 0;
  if(!slot_n)return 1;
  unsigned *off=calloc((size_t)max_slot+1u,sizeof *off),*pos=malloc((size_t)max_slot*sizeof *pos);
  X64RaSlotCheck *q=malloc((size_t)slot_n*sizeof *q);
  if(!off||!pos||!q){free(off);free(pos);free(q);return 0;}
  for(unsigned k=1;k<=p->bank.ns;k++){
    const X64RaObj *o=p->bank.obj+p->bank.seg[k].obj;
    if(o->slot>=0){
      unsigned w=o->vec_bytes?(unsigned)(o->vec_bytes/8u):1u;
      for(unsigned j=0;j<w;j++)++off[(unsigned)o->slot+j+1u];
    }
  }
  for(unsigned s=0;s<max_slot;s++)off[s+1u]+=off[s];
  memcpy(pos,off,(size_t)max_slot*sizeof *pos);
  for(unsigned k=1;k<=p->bank.ns;k++){
    const X64RaSeg seg=p->bank.seg[k];const X64RaObj *o=p->bank.obj+seg.obj;
    if(o->slot>=0){
      unsigned w=o->vec_bytes?(unsigned)(o->vec_bytes/8u):1u;
      for(unsigned j=0;j<w;j++)q[pos[(unsigned)o->slot+j]++]=(X64RaSlotCheck){seg.start,seg.end,seg.obj};
    }
  }
  int ok=1;
  for(unsigned s=0;s<max_slot&&ok;s++){
    unsigned lo=off[s],hi=off[s+1u],cnt=hi-lo;
    if(cnt<=1u)continue;
    x64ra_sort_slot_check(q+lo,cnt);
    for(unsigned i=lo+1u;i<hi;i++)if(q[i-1u].hi>q[i].lo){ok=0;break;}
  }
  free(off);free(pos);free(q);return ok;
}
static void x64ra_thread_empty(X64Ra *p){
  AirFunction *f=&p->l->out;
  for(unsigned j=0;j<f->nasms;j++)if(!air_x64_elf_label(f->asms+j))return;
  unsigned *target=calloc(f->nb,sizeof *target);
  if(!target)return;
  for(unsigned b=1;b<f->nb;b++){
    const AirBlock *bb=f->block+b;
    if(bb->exit!=AIR_JMP||bb->target>=f->nb||bb->target==b)continue;
    if(p->bind.index[b]||(p->bind.in_index&&p->bind.in_index[b]))continue;
    int empty=1;
    for(unsigned i=bb->start;i<bb->end;i++){
      const AirValue *v=f->v+i;
      if(v->op!=AIR_NOP&&v->op!=AIR_IMM&&!p->bind.skip[i]){empty=0;break;}
    }
    if(empty)target[b]=bb->target+1u;
  }
  for(unsigned b=1;b<f->nb;b++){
    if(!target[b])continue;
    unsigned t=target[b]-1u,hops=0;
    while(target[t]&&target[t]-1u!=b&&++hops<16u)t=target[t]-1u;
    target[b]=t+1u;
  }
  for(unsigned i=0;i<f->nb;i++){
    AirBlock *bb=f->block+i;
    if((bb->exit==AIR_JMP||bb->exit==AIR_JNZ)&&bb->target<f->nb&&target[bb->target])
      bb->target=target[bb->target]-1u;
    if(bb->exit==AIR_JNZ){
      unsigned orig_ft=air_jnz_false(bb,i);
      if(orig_ft<f->nb&&target[orig_ft]){
        unsigned nft=target[orig_ft]-1u;
        if(nft==i+1u)air_block_clear_jnz_false(bb);
        else air_block_set_jnz_false(bb,nft);
      }
    }
    if(bb->exit==AIR_SWITCH){
      AirSwitch *sw=f->switches+bb->target;
      if(sw->default_block<f->nb&&target[sw->default_block])
        sw->default_block=target[sw->default_block]-1u;
      for(unsigned j=0;j<sw->count;j++){
        AirSwitchCase *c=f->switch_cases+sw->start+j;
        if(c->block<f->nb&&target[c->block])c->block=target[c->block]-1u;
      }
    }
  }
  free(target);
}
static int x64ra_assign(void *ctx,const AirFunction *f,AirAllocation *a,X64Layout *L) {
  X64Ra *p=ctx;AirCross *x=p->x;unsigned slots=0;
  if(L->abi.explicit_profile||f->nvars<p->l->nlocations||!x64ra_fits_shape(f->nv,f->nb,f->nvars-p->l->nlocations,1))return 0;
  p->bank.budget=512ull*(f->nv+f->nb+x->ni+32u);
  p->bank.open_cost=2u*1024u;p->bank.trace=p->trace;
  if(!x64ra_shape(p,f,a,L)){if(p->trace)fprintf(stderr,"ssa-residency decline shape blocks=%u\n",f->nb);return 0;}
  if(!x64ra_slots(p,f,a,L)||!x64ra_bind_definitions(p,f,a,L)||!x64ra_fixed_endpoints(p,f,L)){if(p->trace)fprintf(stderr,"ssa-residency decline mutable liveness\n");return 0;}
  {uint64_t need=64ull*(p->bank.ns+p->bank.n+32u);if(p->bank.budget<need)p->bank.budget=need;}
  p->canonical=malloc((size_t)f->nv*sizeof *p->canonical);
  if(!p->canonical)return 0;memcpy(p->canonical,p->map,(size_t)f->nv*sizeof *p->canonical);
  if(f->frame_size>=8&&!f->nasms&&!f->has_setjmp&&!f->npins) {
    uint8_t *cache=calloc((size_t)2*f->nb,1);
    if(!cache)return 0;
    uint8_t *reachable=cache;
    AirFlow *g=&x->graph;
    for(unsigned b=0;b<g->n;b++){
      unsigned nb=p->l->block_map[b];reachable[nb]=g->reachable[b];
      for(unsigned e=g->off[b];e<g->off[b+1];e++){
        unsigned mid=p->l->split_map[e];if(mid){reachable[mid]=g->reachable[b];}
      }
    }
    AirFlow projected={.n=f->nb,.reachable=reachable,.queued=cache+f->nb,
                       .roff=p->roff,.from=p->from,.queue=p->queue};
    p->frame_bits=x64_frame_weights_cached(f,a,p->frame_weight,p->frame_off,&p->nf,&projected,p->freq_at);
    free(cache);
  }
  if(p->frame_bits){
    for(uint64_t bits=p->frame_bits;bits;bits&=bits-1){
      unsigned k=__builtin_ctzll(bits);
      p->bank.obj[p->frames+k].benefit=2ull*p->frame_weight[k];
      if(!x64ra_seg(&p->bank,p->frames+k,0,x64ra_endpos(f,f->nb-1)))return 0;
    }
  }
  x64ra_constraints(p,f,a,L,1);
  int vstage=0;
  AirX64RaPolicy policy=AIR_X64_WIN64?AIR_X64_RA_DEFAULT:air_x64_leaf_policy(x->f);
  int leaf_linear=policy>=AIR_X64_RA_LEAF_LINEAR&&air_x64_leaf_linear_eligible(f);
  /* A JIT explicit leaf request that acquires a helper after lowering
   * falls back to ordinary codegen. AOT retains the established auction. */
  if(policy>=AIR_X64_RA_LEAF_LINEAR&&!leaf_linear&&!x->f->is_aot)return 0;
  /* Scalar cheap tier retains canonical backing on pressure instead of
   * constructing speculative register copies. Concrete vector objects use
   * the established bounded leaf policy, never scalar-only transport. */
  int cheap=leaf_linear&&policy==AIR_X64_RA_LEAF_CHEAP;
  for(unsigned id=1;cheap&&id<=p->bank.n;id++)if(p->bank.obj[id].vec_bytes)cheap=0;
  if(!(leaf_linear?x64ra_place_all_leaf_linear_mode(&p->bank,cheap):x64ra_place_all(&p->bank)))vstage=1;
  else if(!x64ra_unbind_spilled_defs(p,f,a,L))vstage=2;
  else {x64ra_promote_fp_to_gpr(p,f);
  if(!cheap&&!x64ra_carriers(p,f,a,L))vstage=3;
  else if(!cheap&&!x64ra_islands(p,f,a,L))vstage=4;
  else if(!cheap&&!x64ra_region_children(p,f,a,L))vstage=5;
  else if(!x64ra_assign_slots(p,&slots))vstage=6;
  else if(!x64ra_verify_bank(p))vstage=7;
  else if(!x64ra_verify_webs(p,f,a))vstage=8;
  else if(!x64ra_verify_islands(p,f,a))vstage=9;
  else if(!x64ra_verify_carriers(p,f,a))vstage=10;
  else if(!x64ra_machine_places(p,f,a))vstage=11;
  else if(!x64ra_verify_definitions(p,f,a,L))vstage=12;}
  if(cheap&&p->trace)fprintf(stderr,"ssa-leaf-cheap canonical-home stage=%d\n",vstage);
  if(vstage){
    if(p->trace)fprintf(stderr,"ssa-residency decline interference verification stage=%d\n",vstage);return 0;
  }
  a->saved_gprs=0;a->saved_xmms=0;
  for(unsigned id=1;id<=p->bank.n;id++){
    X64RaObj *o=p->bank.obj+id;
    if(o->color>=0&&!o->cls&&(p->bank.saved&(1u<<o->color)))a->saved_gprs|=1u<<o->color;
    if(o->fp_gpr)a->saved_gprs|=1u<<(o->fp_gpr-1u);
#if AIR_X64_WIN64
    if(o->color>=0&&o->cls){
      for(unsigned j=0;j<(unsigned)x64_abi.n_saved_xmms;j++)
        if(x64_abi.saved_xmms[j]==o->color){a->saved_xmms|=1u<<o->color;break;}
    }
#endif
    if(p->trace>1&&o->first&&o->benefit)
      fprintf(stderr,"ssa-residency obj=%u kind=%u origin=%u benefit=%llu legal=%x reg=%d stack=%d bridge=%u\n",
        id,o->kind,o->origin,(unsigned long long)o->benefit,o->mask,o->color,o->slot,o->bridge);
  }
  L->registered_frame_slots=0;L->n_frame_slots=(uint8_t)p->nf;
  memcpy(L->frame_slot_offs,p->frame_off,sizeof p->frame_off);
  for(uint64_t bits=p->frame_bits;bits;bits&=bits-1){
    unsigned k=__builtin_ctzll(bits);int reg=p->bank.obj[p->frames+k].color;
    if(reg>=0){L->registered_frame_slots|=UINT64_C(1)<<k;L->frame_regs[k]=(uint8_t)reg;}
  }
  for(unsigned h=0;h<f->nvars;h++){
    unsigned id=p->var[h];if(!id)return 0;
    X64RaObj *o=p->bank.obj+id;
    a->var_reg[h]=o->color;
    a->var_slot[h]=o->fp_gpr?(X64_SPILL_FP_GPR_BASE-(int)(o->fp_gpr-1u)):o->slot;
    /* Unused/ineligible homes keep a private slot, including reads with
     * unknown entry contents. Never let a dead home alias a live slot. */
    if(o->color<0&&o->slot<0&&!o->fp_gpr){
      unsigned w=o->vec_bytes?(unsigned)(o->vec_bytes/8u):1u;
      if(w>1u)slots=(slots+w-1u)&~(w-1u);
      a->var_slot[h]=(int)slots;slots+=w;
    }
  }
  for(unsigned i=0;i<f->nv;i++){
    a->reg[i]=-1;unsigned id=p->map[i];if(!id||a->spill[i]<-1)continue;
    X64RaObj *o=p->bank.obj+id;if(o->color<0&&o->slot<0)continue;
    a->reg[i]=o->color;a->spill[i]=o->slot;
  }
  a->slots=a->var_slots=slots;
  p->bind.sole_local_read=x64ra_sole_local_read;
  p->bind.two_local_reads=x64ra_two_local_reads;
  p->bind.ids=p->map;p->bind.var_ids=p->var;p->bind.trace=p->trace;p->bind.loc_at=x64ra_location_at;p->bind.var_at=x64ra_var_at;
  if(!x64ra_commit_bridges(p,f,L)||!x64ra_resolve(p,f,L)){if(p->trace)fprintf(stderr,"ssa-residency decline edge proof\n");return 0;}
  /* Physical parallel semantics are mandatory. Threading the surviving
   * edge blocks is the optional direct-edge optimization and respects
   * the native feature veto, including last-switch precedence. */
  if(air_function_feature_enabled(f,AIR_OPT_FEATURE_CROSS_EDGE_TRANSFERS))x64ra_thread_empty(p);
  if(p->trace)fprintf(stderr,"ssa-transfers definitions=%u fixed=%u chain=%u webs=%u\n",p->ntransfer,p->bank.nfixed,p->bank.chain_moves,p->nwebs);
  if(p->trace)fprintf(stderr,"ssa-islands committed=%u selected_reads=%u phi_entries=%u canonical_elided=%u pair_recolors=%u\n",
    p->islands,p->island_reads,p->primed,p->eclipsed,p->bank.pair_moves);
  if(p->trace)fprintf(stderr,"ssa-residency applied blocks=%u selected=%u values=%u segments=%u slots=%u edges=%u steps=%u reload_regions=%u swaps=%llu rehomes=%llu call_bridges=%u materialized=%u dead_phis=%u remaining=%llu\n",
    x->f->nb,f->nb,p->bank.n,p->bank.ns,slots,p->ne,p->bind.used,p->regions,(unsigned long long)p->bank.exchanges,(unsigned long long)p->bank.relocations,p->bind.nbridge,p->materialized,p->dead_phis,(unsigned long long)p->bank.budget);
  return 1;
}
/* Distinguish data that really enters AND leaves a block without a
 * local redefinition from the local SSA values seen by the scheduler.
 * Analysis budget failure changes only a scheduling hint. */
static AirSchedResidency *x64ra_sched_pressure(const AirFunction *f,const AirAllocation *a,AirFlow *g,const X64RegionFreq *rf) {
  unsigned n=g->n,w=(f->nvars+63u)/64u;
  if(!n||(uint64_t)n*w>524288u)return NULL;
  size_t len=(size_t)n*w; uint64_t *bits=calloc(3*len+2*w+1,sizeof *bits);
  AirSchedResidency *out=calloc(n,sizeof *out);uint8_t *queued=calloc(n,1);
  uint64_t *demand=calloc((size_t)f->nvars+1,sizeof *demand);
  float *sf=x64ra_scale_freqs(rf,g);
  if(!bits||!out||!queued||!demand||!sf){free(out);free(bits);free(queued);free(demand);free(sf);return NULL;}
  uint64_t *def=bits+len,*liveout=def+len,*fp=liveout+len,*eligible=fp+w;
  for(unsigned j=0;j<f->nvars;j++)if(air_is_xmm_type(f->vars[j].type))fp[j/64]|=UINT64_C(1)<<(j%64);
  unsigned top=0;uint64_t budget=16ull*((uint64_t)f->nv+g->off[n]+n+16)*w;
  if(budget>(UINT64_C(64)<<20))budget=UINT64_C(64)<<20;
  for(unsigned b=0;b<n;b++){
    if(!g->reachable[b])continue;
    for(unsigned i=f->block[b].start;i<f->block[b].end;i++){
      const AirValue *v=f->v+i;if(!a->last[i]||(v->op!=AIR_VSET&&v->op!=AIR_VGET))continue;
      unsigned j=v->imm;demand[j]+=(v->op==AIR_VSET?2ull:1ull)*x64ra_weight(sf[b]);
      size_t k=(size_t)b*w+j/64;uint64_t bit=UINT64_C(1)<<(j%64);
      if(v->op==AIR_VSET)def[k]|=bit;else bits[k]|=bit&~def[k];
    }
    for(unsigned j=0;j<w;j++)if(bits[(size_t)b*w+j]){g->queue[top++]=b;queued[b]=1;break;}
  }
  uint8_t *is_jmpi=NULL,*is_hub_t=NULL;
  unsigned *jmpi_list=NULL,nj=0,nhub_t=0;
  uint64_t *hub_bits=NULL;
  if(n==f->nb && g->off[n]>4u*n+1024u){
    for(unsigned b=0;b<n;b++)if(g->reachable[b]&&f->block[b].exit==AIR_JMPI)++nj;
    if(nj>=8u){
      is_jmpi=calloc(n,1);is_hub_t=calloc(n,1);
      jmpi_list=malloc((size_t)nj*sizeof *jmpi_list);
      hub_bits=calloc(w,sizeof *hub_bits);
      if(is_jmpi&&is_hub_t&&jmpi_list&&hub_bits){
        unsigned ji=0;
        for(unsigned b=0;b<n;b++)if(g->reachable[b]&&f->block[b].exit==AIR_JMPI){is_jmpi[b]=1;jmpi_list[ji++]=b;}
        for(unsigned b=0;b<n;b++){
          if(!g->reachable[b])continue;
          unsigned cnt=0;
          for(unsigned e=g->roff[b];e<g->roff[b+1];e++)if(is_jmpi[g->from[e]])++cnt;
          if(cnt==nj){is_hub_t[b]=1;++nhub_t;}
        }
        if(nhub_t<8u){free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);is_jmpi=is_hub_t=NULL;jmpi_list=NULL;hub_bits=NULL;}
      }else{
        free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);
        is_jmpi=is_hub_t=NULL;jmpi_list=NULL;hub_bits=NULL;
      }
    }
  }
  while(top){
    unsigned b=g->queue[--top];queued[b]=0;
    if(is_hub_t&&is_hub_t[b]){
      int hchg=0;
      for(unsigned j=0;j<w;j++){
        uint64_t in=bits[(size_t)b*w+j];
        uint64_t add=in&~hub_bits[j];
        if(add){hub_bits[j]|=add;hchg=1;}
      }
      if(hchg){
        for(unsigned ji=0;ji<nj;ji++){
          unsigned pred=jmpi_list[ji],changed=0;
          if(budget<w){free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);free(out);out=NULL;goto done;}
          budget-=w;
          for(unsigned j=0;j<w;j++){
            size_t k=(size_t)pred*w+j;uint64_t in=hub_bits[j];
            liveout[k]|=in;uint64_t add=in&~def[k]&~bits[k];bits[k]|=add;changed|=!!add;
          }
          if(changed&&!queued[pred]){queued[pred]=1;g->queue[top++]=pred;}
        }
      }
      for(unsigned e=g->roff[b];e<g->roff[b+1];e++){
        unsigned pred=g->from[e],changed=0;if(!g->reachable[pred]||is_jmpi[pred])continue;
        if(budget<w){free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);free(out);out=NULL;goto done;}
        budget-=w;
        for(unsigned j=0;j<w;j++){
          size_t k=(size_t)pred*w+j;uint64_t in=bits[(size_t)b*w+j];
          liveout[k]|=in;uint64_t add=in&~def[k]&~bits[k];bits[k]|=add;changed|=!!add;
        }
        if(changed&&!queued[pred]){queued[pred]=1;g->queue[top++]=pred;}
      }
      continue;
    }
    for(unsigned e=g->roff[b];e<g->roff[b+1];e++){
      unsigned pred=g->from[e],changed=0;if(!g->reachable[pred])continue;
      if(budget<w){free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);free(out);out=NULL;goto done;}
      budget-=w;
      for(unsigned j=0;j<w;j++){
        size_t k=(size_t)pred*w+j;uint64_t in=bits[(size_t)b*w+j];
        liveout[k]|=in;uint64_t add=in&~def[k]&~bits[k];bits[k]|=add;changed|=!!add;
      }
      if(changed&&!queued[pred]){queued[pred]=1;g->queue[top++]=pred;}
    }
  }
  free(is_jmpi);free(is_hub_t);free(jmpi_list);free(hub_bits);
  /* A name carried through a region is a pressure claim only if its
   * function-wide access demand can amortize a callee-save open. This
   * estimate guides scheduling, never the legality of actual allocation. */
  for(unsigned j=0;j<f->nvars;j++)if(demand[j]>=2u*1024u)
    eligible[j/64]|=UINT64_C(1)<<(j%64);
  for(unsigned b=0;b<n;b++){
    unsigned ng=0,nf=0;
    for(unsigned j=0;j<w;j++){
      size_t k=(size_t)b*w+j;uint64_t through=bits[k]&liveout[k]&~def[k]&eligible[j];
      ng+=__builtin_popcountll(through&~fp[j]);nf+=__builtin_popcountll(through&fp[j]);
    }
    /* Leave a working local pool even under unavoidable spill pressure. */
    out[b].hot=rf->measured?(rf->freq[b]>=1.0f):(rf->depth[b]>0||rf->freq[b]>=1.0f);
    out[b].gpr=(uint8_t)(ng>6?6:ng);out[b].fpr=(uint8_t)(nf>8?8:nf);
  }
done:free(bits);free(queued);free(demand);free(sf);return out;
}
static int x64ra_can_run_ex(const AirFunction *f,int allow_non_aot) {
  if(!f||(!allow_non_aot&&!f->is_aot))return 0;
  /* Known unsupported metadata must retain its established allocator,
   * line map and rollback policy from before scheduling, not merely
   * fail a new trial and silently lose the old native request. */
  if(f->abi_profile||f->x64_gnu_setjmp||f->bc_fail_fn||x64_pair_returns(f))return 0;
  return 1;
}
static int x64ra_can_run(const AirFunction *f) {
  return x64ra_can_run_ex(f,0);
}
static int x64ra_requested(const AirFunction *f,const AirCrossRequest *req) {
  /* The producer's typed request is the policy. Environment variables must
   * not silently change the allocator selected for an otherwise identical TU. */
  return req&&req->native_scalar_residency&&x64ra_can_run(f);
}
static int x64ra_requested_simd(const AirFunction *f,const AirCrossRequest *req) {
  return req&&req->allocate&&x64ra_can_run(f);
}
