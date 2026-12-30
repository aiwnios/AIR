/* Proved clean register carriers for immutable roots across cyclic CFGs.
 * Canonical backing is never elided here. An outside edge loads it, or
 * mirrors the ORIGINAL defining phi input in parallel with the canonical
 * write; a self-input carries the old token. Ordinary outgoing cuts cost
 * nothing. Repairs run at a real unique-successor site or at successor
 * entry after EVERY predecessor establishes the canonical token. */
#pragma once
static int x64ra_cut_push(X64RaCut **a,unsigned *n,unsigned *cap,unsigned *head,
                          unsigned child,unsigned src) {
  if(*n>=65535u)return 0;
  if(*n+1>=*cap){unsigned nc=*cap?2u*(*cap):32u;void *z=realloc(*a,(size_t)nc*sizeof **a);
    if(!z)return 0;*a=z;*cap=nc;}
  unsigned k=++*n;(*a)[k]=(X64RaCut){child,*head,src};*head=k;return 1;
}
/* Zero: canonical token already denotes the successor value. Nonzero:
 * one plus ORIGINAL phi input index. Never infer this from adapter MOVs. */
static unsigned x64ra_carry_input(const X64Ra *p,unsigned id,unsigned edge1){
  if(!edge1||!p->x->value[id].phi)return 0;
  const AirCrossPhi *d=p->x->phi+p->x->value[id].phi;unsigned e=edge1-1u;
  if(e>=p->x->graph.off[p->x->graph.n])return UINT_MAX;
  if(p->x->graph.to[e]!=d->block)return 0;
  unsigned j=p->ordinal[e];if(j>=d->count)return UINT_MAX;
  unsigned k=d->first+j;
  const AirCrossInput *in=p->x->input+k;if(in->edge!=e||in->lhs||!in->value||in->value>p->x->max_id)return UINT_MAX;
  if(p->x->value[in->value].root==id)return 0;
  return air_cross_move(p->x,d,in)?k+1u:UINT_MAX;
}
typedef struct {unsigned member,bar,parent,lo,hi,visit,end;} X64RaCarryNode;
typedef struct {unsigned pred,source;} X64RaSeed;
static int x64ra_carriers(X64Ra *p,const AirFunction *f,const AirAllocation *a,X64Layout *L){
  AirCross *x=p->x;AirFlow *g=&x->graph;unsigned nb=f->nb,cap=x->max_id+1u;
  if(!g->idom||!p->freq.header)return 1;
  X64RaCarryNode *v=calloc(nb,sizeof *v);unsigned *u=calloc(2ull*cap+3ull*f->nv+3ull*nb+g->n+1u,sizeof *u);
  if(!v||!u){free(v);free(u);return 0;}
  unsigned *head=u,*roots=head+cap,*next=roots+cap,*bind=next+f->nv,*reads=bind+f->nv,
    *q=reads+f->nv,*members=q+nb,*headers=members+nb,*orig=headers+nb;
  unsigned eligible=0,offered=0,cyclic=0,missing_site=0,missing_range=0,cheap=0,nh=0,tick=0,loops=32u*(g->off[g->n]+g->n+1u);
  uint64_t budget=48ull*(f->nv+nb+x->ni+32u);
  for(unsigned b=0;b<nb;b++){
    v[b].bar=f->block[b].exit==AIR_JMPI;
    for(unsigned i=f->block[b].start;!v[b].bar&&i<f->block[b].end;i++)
      v[b].bar=f->v[i].op==AIR_CALL||f->v[i].op==AIR_RAW_ASM;
  }
  /* Prefer true nested loops before an outer scope, not lexical order.
   * Already committed child reads are never rebound a second time. */
  for(unsigned depth=7;depth--;)for(unsigned h=0;h<g->n;h++)
    if(p->freq.header[h]&&p->freq.depth[h]==depth)headers[nh++]=h;
  for(unsigned z=0;z<nh&&budget&&loops;z++){
    unsigned h=headers[z],nr=0,nmem=0,nreads=0,first=p->bank.n+1u,epoch=z+1;
    AirBlockId pre;unsigned count=0;if(!air_flow_loop(g,h,&loops,&count,&pre)||count>384u)continue;
    ++cyclic;for(unsigned j=0;j<count;j++)orig[g->queue[j]]=epoch;
    for(unsigned j=0;j<count;j++){
      unsigned o=g->queue[j],b=p->l->block_map[o];if(v[b].bar)continue;
      v[b].member=epoch;members[nmem++]=b;
      for(unsigned e=g->off[o];e<g->off[o+1];e++){
        unsigned m=p->l->split_map[e];
        if(m&&orig[g->to[e]]==epoch&&!v[m].bar){v[m].member=epoch;members[nmem++]=m;}
      }
    }
    unsigned hb=p->l->block_map[h];if(v[hb].member!=epoch)continue;
    for(unsigned j=0;j<nmem;j++){
      unsigned b=members[j];
      for(unsigned i=f->block[b].start;i<f->block[b].end;i++){
        unsigned id=p->map[i];const AirValue *t=f->v+i;
        if(!id||id>=cap||!x->value[id].home||p->bank.obj[id].color>=0||p->bank.obj[id].fp_gpr||
           t->op!=AIR_VGET||t->aux||!p->bind.skip[i]||p->edge_of[i]||p->edge_read[i]||!p->read_count[i])continue;
        unsigned db=x->value[id].block;
        if(db>=g->n||(!x->value[id].phi&&db==h)||
           (db!=h&&(orig[db]==epoch||!air_flow_dominates(g,db,h))))continue;
        if(!head[id])roots[nr++]=id;next[i]=head[id];head[id]=i+1;reads[nreads++]=i;bind[i]=0;
      }
    }
    for(unsigned j=0;j<nr;j++){
      unsigned id=roots[j],r=head[id],n=0,cuts=0;head[id]=0;++eligible;
      if(!budget||p->bank.n+1u>=p->shape_cap||p->bank.n+1u-first>=512u)continue;
      if(budget<=1u+p->bank.obj[id].nseg){budget=0;continue;}
      budget-=1u+p->bank.obj[id].nseg;++tick;
      for(unsigned k=p->bank.obj[id].first;k;k=p->bank.seg[k].next){
        X64RaSeg s=p->bank.seg[k];unsigned b=x64ra_seg_block(f,s.start);
        if(v[b].parent==tick)goto reject;v[b].parent=tick;v[b].lo=s.start;v[b].hi=s.end;
      }
      uint64_t gain=0,cost=0;unsigned joins=0,carried=0,entry[64];int latch=0;X64RaSeed seed[64];
      for(unsigned t=r;t;t=next[t-1]){
        unsigned i=t-1,b=p->pb[i],end=x64ra_capture_bound(p,f,a,L,i);
        if(v[b].visit!=tick){v[b].visit=tick;v[b].end=0;q[n++]=b;}
        if(end>v[b].end)v[b].end=end;gain+=(uint64_t)p->read_units[i]*x64ra_w(p,b);
      }
      for(unsigned t=0;t<n;t++){
        unsigned b=q[t];
        if(v[b].parent!=tick||v[b].lo!=x64ra_at(b,f->block[b].start)||!b||p->roff[b]==p->roff[b+1]){++missing_range;goto reject;}
        /* Some critical ingress has no unique execution site. A load at
         * successor entry costs its ENTIRE block frequency, not just the
         * missing ordinal; it requires backing from every predecessor. */
        int unavailable=0;uint64_t edge_cost=0;
        for(unsigned k=p->roff[b];k<p->roff[b+1];k++){
          if(!budget)goto reject;--budget;
          unsigned pred=p->from[k],oe=p->original_edge[k],in=x64ra_carry_input(p,id,oe);
          if(in==UINT_MAX)goto reject;
          if(!in&&v[pred].member==epoch)continue;
          unavailable|=!oe||p->site[pred].edge!=oe;
          edge_cost+=(uint64_t)(in?1u:2u)*x64ra_w(p,pred)+1u;
        }
        uint64_t local=2ull*x64ra_w(p,b)+1u;
        if(unavailable||local<edge_cost){
          if(joins>=64||v[b].hi<=x64ra_at(b,f->block[b].start))goto reject;
          for(unsigned k=p->roff[b];k<p->roff[b+1];k++){
            unsigned pred=p->from[k],in=x64ra_carry_input(p,id,p->original_edge[k]);
            if(!in&&(v[pred].parent!=tick||v[pred].hi!=x64ra_endpos(f,pred)))goto reject;
          }
          cost+=local;entry[joins++]=b;continue;
        }
        for(unsigned k=p->roff[b];k<p->roff[b+1];k++){
          if(!budget)goto reject;--budget;
          unsigned pred=p->from[k],oe=p->original_edge[k],in=x64ra_carry_input(p,id,oe);
          if(in==UINT_MAX)goto reject;
          if(!in&&v[pred].member==epoch){
            if(v[pred].visit!=tick){v[pred].visit=tick;q[n++]=pred;}
            v[pred].end=x64ra_endpos(f,pred);
            ++carried;latch|=b==hb&&oe&&p->freq.back[oe-1];continue;
          }
          if(!oe||p->site[pred].edge!=oe||cuts>=64){++missing_site;goto reject;}
          if(!in&&(v[pred].parent!=tick||v[pred].hi!=x64ra_endpos(f,pred))){++missing_range;goto reject;}
          unsigned val=0;
          if(in){
            unsigned row=p->site[pred].row;if(!row)goto reject;const X64RaEdge *e=p->edge+row-1;
            for(unsigned vi=e->lo;vi<e->hi;vi++)if(f->v[vi].op==AIR_VSET&&p->var[f->v[vi].imm]==id){
              if(val)goto reject;val=f->v[vi].a+1;
            }
            if(!val)goto reject;
          }
          cost+=(uint64_t)(in?1u:2u)*x64ra_w(p,pred)+1u;
          seed[cuts++]=(X64RaSeed){pred,val};
        }
      }
      if((!cuts&&!joins)||(!latch&&(!carried||n<2))||gain<=cost){++cheap;continue;}
      for(unsigned t=0;t<n;t++)if(v[q[t]].end>v[q[t]].hi)goto reject;
      unsigned c=++p->bank.n;p->def[c]=hb+1;++offered;
      p->bank.obj[c]=(X64RaObj){.origin=id,.parent=id,.kind=7,.cls=p->bank.obj[id].cls,.vec_bytes=p->bank.obj[id].vec_bytes,.benefit=gain-cost};
      for(unsigned t=0;t<n;t++){
        unsigned b=q[t];if(!x64ra_seg(&p->bank,c,x64ra_at(b,f->block[b].start),v[b].end))goto fail;
      }
      for(unsigned t=0;t<cuts;t++)if(seed[t].source){
        unsigned ref=seed[t].source-1u;
        if(!x64ra_affinity(&p->bank,c,p->map[ref],x64ra_w(p,seed[t].pred)))goto fail;
      }
      for(unsigned t=0;t<cuts;t++)if(!x64ra_cut_push(&p->cut,&p->ncut,&p->ccut,
            &p->site[seed[t].pred].head,c,seed[t].source))goto fail;
      for(unsigned t=0;t<joins;t++)if(!x64ra_cut_push(&p->cut,&p->ncut,&p->ccut,
           &p->site[entry[t]].reload,c,0))goto fail;
      for(unsigned t=r;t;t=next[t-1]){bind[t-1]=c;if(!x64ra_child_endpoints(p,c,t-1))goto fail;}
reject:;
    }
    if(first<=p->bank.n){
      x64ra_constraints(p,f,a,L,first);if(!x64ra_place_range(&p->bank,first,1))goto fail;
      for(unsigned c=first;c<=p->bank.n;c++)if(p->bank.obj[c].color>=0){
        p->bank.obj[c].evicted=2;p->loop_required[p->bank.obj[c].parent]=1;++p->loop_pieces;
      }
      for(unsigned j=0;j<nreads;j++){
        unsigned i=reads[j],c=bind[i];
        if(c&&p->bank.obj[c].color>=0){p->map[i]=c;++p->loop_reads;}
      }
    }
  }
  /* Materialize otherwise-empty original edges only if an actual assigned
   * child needs them. Never run repair on the untaken arm of a branch. */
  for(unsigned b=0;b<nb;b++)for(unsigned k=p->site[b].reload;k;k=p->cut[k].next)
    if(p->bank.obj[p->cut[k].child].color>=0)++p->loop_entries;
  for(unsigned b=0;b<nb;b++)for(unsigned k=p->site[b].head;k;k=p->cut[k].next){
    if(p->bank.obj[p->cut[k].child].color<0)continue;
    X64RaSite *s=p->site+b;++p->loop_entries;
    if(!s->row){
      if(!s->edge)goto fail;unsigned e=s->edge-1,to=p->l->block_map[g->to[e]];
      if(p->ne==p->ecap){unsigned nc=p->ecap?2u*p->ecap:16u;void *v0=realloc(p->edge,(size_t)nc*sizeof *p->edge);
        if(!v0)goto fail;p->edge=v0;p->ecap=nc;}
      unsigned end=f->block[b].end;p->edge[p->ne++]=(X64RaEdge){e,s->ord,b,to,end,end};s->row=p->ne;
    }
  }
  if(p->trace)fprintf(stderr,"ssa-carriers regions=%u reads=%u entries=%u loops=%u roots=%u offered=%u site_veto=%u range_veto=%u cheap=%u\n",p->loop_pieces,p->loop_reads,p->loop_entries,cyclic,eligible,offered,missing_site,missing_range,cheap);
  free(v);free(u);return 1;
fail:free(v);free(u);return 0;
}

/* Reconstruct physical ingress from the FINAL intervals and ORIGINAL phi
 * operands. Do not read the proposal's source values, seeds, header walk,
 * selected loop membership, cost estimates or cut list. */
static int x64ra_verify_carriers(X64Ra *p,const AirFunction *f,const AirAllocation *a){
  if(!p->loop_pieces)return 1;
  p->nproof=0;for(unsigned b=0;b<f->nb;b++)p->site[b].proof=p->site[b].established=0;
  unsigned nb=f->nb,ne=p->roff[nb],nv=f->nv;AirCross *x=p->x;AirFlow *g=&x->graph;int ok=0;
  unsigned *u=calloc(12ull*nb+ne+nv+p->bank.n+7u,sizeof *u);if(!u)return 0;
  unsigned *lo=u,*hi=lo+nb,*seen=hi+nb,*live=seen+nb,*tail=live+nb,*visit=tail+nb,
    *q=visit+nb,*off=q+nb,*cursor=off+nb+1u,*bar=cursor+nb,*owner=bar+nb,
    *succ=owner+nb,*head=succ+ne,*link=head+p->bank.n+1u;
  for(unsigned k=0;k<ne;k++){if(p->from[k]>=nb)goto done;++off[p->from[k]+1];}
  for(unsigned b=0;b<nb;b++)off[b+1]+=off[b];memcpy(cursor,off,nb*sizeof *cursor);
  for(unsigned b=0;b<nb;b++){
    for(unsigned k=p->roff[b];k<p->roff[b+1];k++)succ[cursor[p->from[k]]++]=b;
    bar[b]=f->block[b].exit==AIR_JMPI;
    for(unsigned i=f->block[b].start;i<f->block[b].end;i++){
      bar[b]|=f->v[i].op==AIR_RAW_ASM||f->v[i].op==AIR_CALL;
      unsigned c=p->map[i];if(c&&p->bank.obj[c].kind==7){link[i]=head[c];head[c]=i+1;}
    }
  }
  for(unsigned b=0;b<g->n;b++){owner[p->l->block_map[b]]=b;
    for(unsigned e=g->off[b];e<g->off[b+1];e++)if(p->l->split_map[e])owner[p->l->split_map[e]]=b;
  }
  unsigned proved=0,expected=0;
  for(unsigned b=0;b<nb;b++)for(unsigned k=p->site[b].reload;k;k=p->cut[k].next){
    unsigned c=p->cut[k].child;if(c>p->bank.n||p->cut[k].source||p->bank.obj[c].kind!=7)goto done;
    if(p->bank.obj[c].color>=0)++expected;
  }
  for(unsigned c=1;c<=p->bank.n;c++){
    const X64RaObj *o=p->bank.obj+c;if(o->kind!=7||o->color<0)continue;
    unsigned id=o->parent;if(!id||id>x->max_id||!x->value[id].home||!head[c]||
      !p->loop_required[id]||p->only_region[id]||p->bank.obj[id].color>=0||p->bank.obj[id].slot<0)goto done;
    unsigned nq=0,n=0;
    for(unsigned k=p->bank.obj[id].first;k;k=p->bank.seg[k].next){
      X64RaSeg s=p->bank.seg[k];unsigned b=x64ra_seg_block(f,s.start);
      if(live[b]==c)goto done;live[b]=c;tail[b]=s.end;
    }
    for(unsigned k=o->first;k;k=p->bank.seg[k].next){
      X64RaSeg s=p->bank.seg[k];unsigned b=x64ra_seg_block(f,s.start);
      if(!b||bar[b]||seen[b]==c||live[b]!=c||s.start!=x64ra_at(b,f->block[b].start)||
         s.end>tail[b]||s.end>x64ra_endpos(f,b))goto done;
      seen[b]=c;lo[b]=s.start;hi[b]=s.end;++n;
    }
    const AirCrossPhi *d=x->value[id].phi?x->phi+x->value[id].phi:NULL;
    for(unsigned k=o->first;k;k=p->bank.seg[k].next){
      unsigned b=x64ra_seg_block(f,p->bank.seg[k].start);
      if(p->roff[b]==p->roff[b+1])goto done;
      unsigned loads=0;for(unsigned t=p->site[b].reload;t;t=p->cut[t].next)loads+=p->cut[t].child==c;
      if(loads>1)goto done;
      for(unsigned j=p->roff[b];j<p->roff[b+1];j++){
        unsigned pred=p->from[j],in=0;
        if(d&&p->l->block_map[d->block]==b){
          unsigned oe=p->original_edge[j];if(!oe)goto done;
          unsigned ordinal=p->ordinal[oe-1];if(ordinal>=d->count)goto done;
          const AirCrossInput *arg=x->input+d->first+ordinal;
          if(arg->edge+1!=oe||arg->lhs||!arg->value||arg->value>x->max_id||arg->pred!=owner[pred]||g->to[oe-1]!=d->block)goto done;
          if(x->value[arg->value].root!=id)in=d->first+ordinal+1;
        }
        if(!loads&&!in&&seen[pred]==c&&hi[pred]==x64ra_endpos(f,pred))continue;
        if(!in&&(live[pred]!=c||tail[pred]!=x64ra_endpos(f,pred)||
           !air_flow_dominates(g,x->value[id].block,owner[pred])))goto done;
        if(loads&&!in)continue;
        /* A local register reload on a changed phi arm is valid ONLY if
         * this exact predecessor first establishes its canonical stack
         * token. The physical solver verifies all rows it sees; require
         * the original ordinal's row here so an omitted row cannot pass. */
        const X64RaSite *site=p->site+pred;
        if(!site->edge||site->edge!=p->original_edge[j]||!site->row||site->row>p->ne)goto done;
        const X64RaEdge *edge=p->edge+site->row-1;unsigned e=edge->edge;if(e>=g->off[g->n])goto done;
        unsigned t=g->to[e],m=p->l->split_map[e];
        if(edge->target!=b||edge->block!=pred||p->l->block_map[t]!=b||e+1!=site->edge||
           edge->ord>=g->roff[t+1]-g->roff[t]||x->edge[g->roff[t]+edge->ord]!=e||
           (m?m!=pred:g->off[owner[pred]+1]!=g->off[owner[pred]]+1)||
           (f->block[pred].exit==AIR_JMP?f->block[pred].target!=b:f->block[pred].exit!=AIR_NEXT||pred+1!=b))goto done;
        if(in){
          if(!p->selected_demand[id]||edge->lo<f->block[pred].start||edge->hi>f->block[pred].end||edge->lo>=edge->hi)goto done;
          unsigned writes=0;for(unsigned i=edge->lo;i<edge->hi;i++){
            const AirValue *v=f->v+i;if(v->op!=AIR_VSET||v->imm>=p->l->nlocations||p->var[v->imm]!=id)continue;
            if(!p->bind.skip[i]||v->aux||v->a>=i||p->edge_of[i]!=site->row)goto done;++writes;
          }
          if(writes!=1)goto done;
        }
        if(loads)continue;
        if(!x64ra_cut_push(&p->proof,&p->nproof,&p->cproof,&p->site[pred].proof,c,in))goto done;
        if(visit[b]!=c){visit[b]=c;q[nq++]=b;}
      }
      if(loads){
        if(!x64ra_cut_push(&p->proof,&p->nproof,&p->cproof,&p->site[b].established,c,id))goto done;
        ++proved;if(visit[b]!=c){visit[b]=c;q[nq++]=b;}
      }
    }
    /* Every live-in predecessor established the same token; additionally
     * exclude a disconnected cycle without any establishing transfer. */
    for(unsigned j=0;j<nq;j++){unsigned b=q[j];if(hi[b]!=x64ra_endpos(f,b))continue;
      for(unsigned k=off[b];k<off[b+1];k++){unsigned v=succ[k];if(seen[v]!=c||visit[v]==c)continue;
        visit[v]=c;q[nq++]=v;}}
    if(nq!=n)goto done;
    for(unsigned t=head[c];t;t=link[t-1]){
      unsigned i=t-1,b=p->pb[i];const AirValue *v=f->v+i;
      if(!p->bind.skip[i]||v->op!=AIR_VGET||v->aux||v->imm>=f->nvars||p->var[v->imm]!=id||
         seen[b]!=c||x64ra_at(b,i)<lo[b]||!p->read_end[i]||p->read_end[i]-1u>f->block[b].end||
         x64ra_at(b,p->read_end[i]-1u)>=hi[b]||(a->last[i]&&x64ra_at(b,a->last[i]-1u)>=hi[b]))goto done;
    }
  }
  ok=proved==expected;
done:free(u);return ok;
}
