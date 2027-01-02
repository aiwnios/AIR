/* Prove a true, mutable assignment boundary before forming its local web.
 * A preference cannot coalesce two live objects if the RHS is read again
 * after the store. A whole-width assignment establishes identical bits on
 * that suffix. The generally safe transform is to execute the producer in
 * the destination's home, but ONLY after the old bits have died and until
 * every selected use of the immutable result precedes the next overwrite.
 * No global SSA name, split-edge live-in, or source syntax is merged here. */
#pragma once
typedef struct {unsigned id,lo,k;} X64RaOrder;
#define X64RA_ORDER_LESS(a,b) ((a).id!=(b).id?(a).id<(b).id:(a).lo<(b).lo)
AIR_DEFINE_SORT(x64ra_sort_order,X64RaOrder,X64RA_ORDER_LESS)
static int x64ra_transfer_form(const X64Ra *p,const AirFunction *f,const AirAllocation *a,
                               unsigned i,unsigned *ref,unsigned *home){
  const AirValue *v=f->v+i;if(v->op!=AIR_VSET||v->aux||!a->last[i]||v->a>=i||
    v->imm>=f->nvars||v->imm<p->l->nlocations||p->edge_of[i]||
    f->vars[v->imm].type!=f->v[v->a].type||v->type!=f->v[v->a].type||
    air_var_vec_bytes(&f->vars[v->imm])!=air_val_vec_bytes(&f->v[v->a]))return 0;
  unsigned r=v->a,h=x64ra_var_obj(p,i,v->imm);const AirValue *s=f->v+r;
  if(!h||p->bank.obj[h].kind!=1||p->pb[r]!=p->pb[i]||p->edge_read[r]||p->edge_of[r]||
     p->bind.skip[r]||!a->last[r]||a->spill[r]<-1||s->op==AIR_VGET||s->op==AIR_ARG||
     s->op==AIR_CALL||s->op==AIR_IMM||s->op==AIR_RAW_ASM)return 0;
  *ref=r;*home=h;return 1;
}
static int x64ra_bind_definitions(X64Ra *p,const AirFunction *f,const AirAllocation *a,const X64Layout *L){
  unsigned ns=p->bank.ns,nv=f->nv;
  X64RaOrder *q=malloc(((size_t)ns+1u)*sizeof *q);
  unsigned *u=calloc(2ull*(ns+1u)+p->bank.n+1u,sizeof *u);if(!u||!q){free(u);free(q);return 0;}
  unsigned *prev=u,*next=prev+ns+1u,*alias=next+ns+1u,n=0;
  for(unsigned k=1;k<=ns;k++){X64RaSeg s=p->bank.seg[k];if(p->bank.obj[s.obj].kind==1)
    q[n++]=(X64RaOrder){s.obj,s.start,k};}
  x64ra_sort_order(q,n);
  for(unsigned j=1;j<n;j++)if(q[j].id==q[j-1].id){
    next[q[j-1].k]=q[j].k;prev[q[j].k]=q[j-1].k;}
  unsigned barrier=0;
  for(unsigned i=0;i<nv;i++){
    if(f->v[i].op==AIR_CALL||f->v[i].op==AIR_RAW_ASM)barrier=i+1u;
    unsigned ref,h;if(!x64ra_transfer_form(p,f,a,i,&ref,&h)||ref<barrier||p->bind.skip[i])continue;
    unsigned id=p->map[ref],w=p->write_seg[i];if(!id||!w||id>p->x->max_id||
       p->x->value[id].root!=id||p->x->value[id].home||p->count[id]!=1u||
       p->which[id]!=ref+1u||p->def[id]!=p->pb[i]+1u)continue;
    X64RaObj *from=p->bank.obj+id,*to=p->bank.obj+h;
    if(from->nseg!=1||!from->first||from->cls!=to->cls||from->kind)continue;
    X64RaSeg src=p->bank.seg[from->first],*dst=p->bank.seg+w;
    unsigned b=p->pb[i],at=x64ra_at(b,i),hi=x64ra_capture_bound(p,f,a,L,ref);
    if(dst->obj!=h||dst->start!=at+1u||src.start!=p->start[id]||
       src.end<at+1u||src.end!=hi||hi>x64ra_endpos(f,b))continue;
    /* The DEF interval expands only into a hole or its own equal bits.
     * Its neighbours summarize every old snapshot of this mutable name,
     * including operands selected through folded trees past their AIR use. */
    if((prev[w]&&p->bank.seg[prev[w]].end>src.start)||
       (next[w]&&p->bank.seg[next[w]].start<hi))continue;
    uint64_t cut=3ull*x64ra_w(p,b);
    if(to->benefit+from->benefit<cut)continue;
    dst->start=src.start;if(dst->end<hi)dst->end=hi;
    /* The result store already defines the canonical home (a register OR
     * the one physical frame bank). Do not price a second store / source
     * reload or leave a stale allocator resident for the abandoned SSA id. */
    to->benefit+=from->benefit;to->benefit-=cut;
    if(p->transfer_seg)p->transfer_seg[i]=from->first;
    from->first=from->nseg=0;from->benefit=0;alias[id]=h;p->map[ref]=h;
    p->bind.skip[i]=1;p->transfer_src[i]=id;++p->ntransfer;
  }
  int ok=!p->ntransfer||x64ra_rebind_links(&p->bank,alias);
  free(u);free(q);return ok;
}
/* Independent forward replay of mutable read/write events, not an interval-
 * neighbor check. Old snapshots must stop observing the preceding version
 * before the producer writes; after the assignment the new version is
 * protected from ALL later writes through its last selected capture. */
static int x64ra_verify_definitions(const X64Ra *p,const AirFunction *f,const AirAllocation *a,const X64Layout *L){
  if(!p->ntransfer){
    for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_VSET&&a->last[i]&&f->v[i].imm>=p->l->nlocations&&p->bind.skip[i])return 0;
    return 1;
  }
  unsigned *buf=calloc(3ull*(p->bank.n+1u)+f->nv+1u,sizeof *buf);if(!buf)return 0;
  unsigned *epoch=buf,*observed=epoch+p->bank.n+1u,*locked=observed+p->bank.n+1u,*claimed=locked+p->bank.n+1u;
  unsigned count=0;int ok=0;
  for(unsigned b=0;b<f->nb;b++){
    unsigned barrier=f->block[b].start;for(unsigned i=barrier;i<f->block[b].end;i++){
      const AirValue *v=f->v+i;if(v->op==AIR_CALL||v->op==AIR_RAW_ASM)barrier=i+1;
      if(!a->last[i]||(v->op!=AIR_VGET&&v->op!=AIR_VSET)||v->imm<p->l->nlocations)continue;
      unsigned h=x64ra_var_obj(p,i,v->imm),at=x64ra_at(b,i);
      if(!h||h>p->bank.n)goto done;
      if(epoch[h]!=b+1u){epoch[h]=b+1u;observed[h]=locked[h]=0;}
      if(v->op==AIR_VGET){
        unsigned end=at+3u;
        if(!v->aux&&p->canonical[i]==h)end=x64ra_capture_bound(p,f,a,L,i);
        if(observed[h]<end)observed[h]=end;continue;
      }
      unsigned id=p->transfer_src[i],start=at+!!(x64ra_dying(f,v->a,i,L)==1u);
      if(!!id!=!!p->bind.skip[i])goto done;
      if(id){
        unsigned ref,dst;
        if(!x64ra_transfer_form(p,f,a,i,&ref,&dst)||dst!=h||ref<barrier||!p->bind.skip[i]||
           id>p->x->max_id||p->x->value[id].home||p->x->value[id].root!=id||
           p->count[id]!=1||p->which[id]!=ref+1u||p->def[id]!=b+1u||
           p->map[ref]!=h||p->canonical[ref]!=h||claimed[ref]++)goto done;
        start=x64ra_at(b,ref)+!!x64ra_lhs(f->v[ref].op);
        if(observed[h]>start||locked[h]>start)goto done;
        locked[h]=x64ra_capture_bound(p,f,a,L,ref);
        if(locked[h]<at+1u||locked[h]>x64ra_endpos(f,b))goto done;
        ++count;
      }else if(locked[h]>start)goto done;
      observed[h]=at+1u;
    }
  }
  for(unsigned i=0;i<f->nv;i++)if(p->map[i]&&p->bank.obj[p->map[i]].kind==1&&
     f->v[i].op!=AIR_VGET&&!claimed[i])goto done;
  ok=count==p->ntransfer;
done: free(buf);return ok;
}
/* If a mutable destination web spilled after placement, leaving a local
 * producer bound to that stack home forces store-then-reload STLF stalls
 * for every post-VSET read of the producer. Unbind such definitions when
 * a free legal register (caller-saved or already-opened callee-saved) is
 * available for the producer's short live interval. */
static int x64ra_unbind_spilled_defs(X64Ra *p,const AirFunction *f,const AirAllocation *a,const X64Layout *L){
  if(!p->ntransfer||!p->transfer_seg)return 1;
  for(unsigned i=0;i<f->nv;i++){
    unsigned id=p->transfer_src[i];if(!id)continue;
    const AirValue *v=f->v+i;unsigned h=x64ra_var_obj(p,i,v->imm),ref=v->a;
    if(p->bank.obj[h].color>=0)continue;
    unsigned b=p->pb[i],at=x64ra_at(b,i),hi=x64ra_capture_bound(p,f,a,L,ref);
    if(hi<=at+1u)continue;
    unsigned lo=p->start[id];if(lo>=hi)continue;
    X64RaObj *o=p->bank.obj+id;
    unsigned allowed=p->mask[o->cls],hard=0;
    for(unsigned r=0;r<16;r++)if(lo<p->lastarg[o->cls][r])hard|=1u<<r;
    unsigned z=x64g_lower_bound(p->bar_pos,p->nbars,lo>=3?lo-3:0);
    for(;z<p->nbars&&p->bar_pos[z]<hi;z++){
      unsigned vi=p->bar_id[z];int call=f->v[vi].op==AIR_CALL;
      if(call?p->bar_pos[z]<lo:p->bar_pos[z]+3u<=lo)continue;
      hard|=o->cls?p->bar_x[z]:p->bar_g[z];
    }
    unsigned legal=allowed&~hard;
    if(!legal)continue;
    /* Prefer caller-saved registers, then already-opened callee-saved. */
    unsigned tiers[2]={o->cls?legal:(legal&~p->bank.saved),
                       o->cls?0u:(legal&p->bank.opened)};
    int pick=-1;
    uint64_t sb=p->bank.occ_ready?x64ra_seg_bits(lo,hi,p->bank.occ_shift):0;
    for(unsigned t=0;t<2&&pick<0;t++)for(unsigned m=tiers[t];m;m&=m-1u){
      unsigned r=__builtin_ctz(m);
      if((p->bank.occ_ready&&!(sb&p->bank.occ[o->cls][r]))||
         x64ra_clear_seg(&p->bank,p->bank.tree[o->cls][r],lo,hi)){pick=(int)r;break;}
    }
    if(pick<0)continue;
    unsigned sk=p->transfer_seg[i];if(!sk||p->bank.seg[sk].obj!=id)return 0;
    p->bank.seg[sk].start=lo;p->bank.seg[sk].end=hi;p->bank.seg[sk].max_end=hi;p->bank.seg[sk].next=0;
    o->first=sk;o->nseg=1;o->span=sb;
    o->mask=(uint16_t)legal;o->bridge_mask=0;o->bridge=0;
    o->benefit=(1ull+p->read_units[ref])*x64ra_w(p,b);
    x64ra_color(&p->bank,id,pick);
    unsigned w=p->write_seg[i];
    if(w&&p->bank.seg[w].obj==h){
      p->bank.seg[w].start=at+1u;
      if(p->bank.seg[w].end<=at+1u)p->bank.seg[w].end=at+3u;
    }
    p->map[ref]=id;p->canonical[ref]=id;p->bind.skip[i]=0;
    p->transfer_src[i]=0;p->transfer_seg[i]=0;--p->ntransfer;
  }
  return 1;
}
/* A spill-born child replaces only the selected reads actually inside it.
 * The unassigned canonical root earns no credit for a move the child
 * performs. Do not copy every preference from a root into every piece. */
static int x64ra_child_endpoints(X64Ra *p,unsigned child,unsigned ref){
  if(!p->fixed_head)return 1;
  for(unsigned j=p->fixed_head[ref];j;j=p->lane_use[j].next){
    X64RaOperand e=p->operand[p->lane_use[j].operand];if(e.producer!=ref||!e.lane||e.lane>16||
      !x64ra_fixed(&p->bank,child,e.lane-1u,x64ra_w(p,p->pb[e.consumer])))return 0;
  }
  return 1;
}
static int x64ra_fixed_endpoints(X64Ra *p,const AirFunction *f,const X64Layout *L){
  unsigned lanes=0,used=0;for(unsigned j=0;j<p->noperand;j++)lanes+=p->operand[j].lane!=0;
  if(lanes){p->fixed_head=calloc(f->nv+1u,sizeof *p->fixed_head);p->lane_use=calloc(lanes+1u,sizeof *p->lane_use);
    if(!p->fixed_head||!p->lane_use)return 0;}
  for(unsigned j=0;j<p->noperand;j++){X64RaOperand e=p->operand[j];if(!e.lane)continue;
    p->lane_use[++used]=(X64RaLaneUse){j,p->fixed_head[e.producer]};p->fixed_head[e.producer]=used;
    if(e.lane>16||f->v[e.consumer].op!=AIR_CALL||!p->map[e.producer]||
       p->bank.obj[p->map[e.producer]].cls||!x64ra_fixed(&p->bank,p->map[e.producer],e.lane-1u,
         x64ra_w(p,p->pb[e.consumer])))return 0;
  }
  /* The SysV mover can call through a loaded pointer in any free lane.
   * Bid for the last integer argument lane when unused to avoid staging the
   * pointer before the outgoing shuffle. This is only a color preference. */
  if(!AIR_X64_WIN64 && !L->abi.explicit_profile && !L->classic_pop)
    for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_CALL && p->parallel_call[i]){
      const AirValue *v=f->v+i;
      const AirCall *c=f->calls+v->aux;
      if(c->is_short || !x64_ordinary_call_pack(c,c->is_sibling_tail||c->musttail) ||
         f->v[v->a].op!=AIR_LOAD || !p->map[v->a] || c->nargs>=L->abi.n_int_args)continue;
      unsigned reg=L->abi.int_args[L->abi.n_int_args-1u];
      if(!x64ra_fixed(&p->bank,p->map[v->a],reg,x64ra_w(p,p->pb[i])))return 0;
    }
  /* Incoming ARG has its hardware source independently of the colors of
   * its later users. The hard first-use mask still prevents clobbering
   * any not-yet-consumed distinct entry argument. */
  for(unsigned i=f->block[0].start;i<f->block[0].end;i++)if(f->v[i].op==AIR_ARG&&p->map[i]&&
      f->v[i].imm<f->argc&&L->arg_is_reg[f->v[i].imm]&&L->arg_loc[f->v[i].imm]>=0&&
      !x64ra_fixed(&p->bank,p->map[i],(unsigned)L->arg_loc[f->v[i].imm],x64ra_w(p,0)))return 0;
  return 1;
}
