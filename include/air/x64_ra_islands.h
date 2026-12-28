/* Clean multi-block register copies of a canonical immutable SSA value.
 * A region has a single proved entry: an ordinary selected reload or every
 * original incoming phi edge. Cross-block carry requires a unique reachable
 * predecessor (duplicate switch ordinals from that predecessor are fine).
 * No speculative cache state at a join, after a call or through indirect
 * control. Dead forks reserve no register. Canonical stack remains valid
 * unless one committed phi region covers *every* original selected read. */
#pragma once
typedef struct {
  unsigned stamp,lo,hi,read,tail,nread,anchor,demand,end;
  unsigned distinct,terms,id,phi;
  uint64_t units,total;
} X64RaIslandNode;
typedef struct {unsigned rank,b;} X64RaRank;
static int x64ra_rank_cmp(const void *pa,const void *pb){
  const X64RaRank *a=pa,*b=pb;return (a->rank>b->rank)-(a->rank<b->rank);
}
static unsigned x64ra_seg_block(const AirFunction *f,unsigned pos){
  unsigned lo=0,hi=f->nb;
  while(lo<hi){unsigned mid=lo+(hi-lo)/2u;
    if(x64ra_at(mid,f->block[mid].start)<=pos)lo=mid+1;else hi=mid;}
  return lo?lo-1:0;
}
static int x64ra_islands(X64Ra *p,const AirFunction *f,const AirAllocation *a,X64Layout *L){
  unsigned base=p->bank.n+1u,nb=f->nb,nv=f->nv;AirCross *x=p->x;int ok=0;
  unsigned *u=calloc(8ull*nb+4ull*base+3ull*nv+x->graph.off[x->graph.n]+8u,sizeof *u);
  X64RaIslandNode *node=calloc(nb,sizeof *node);
  X64RaRank *list=malloc((size_t)nb*sizeof *list);
  X64RaPriority *roots=malloc((size_t)base*sizeof *roots);
  p->phi_region=calloc(x->max_id+1u,sizeof *p->phi_region);
  p->only_region=calloc(x->max_id+1u,1);
  if(!u||!node||!list||!roots||!p->phi_region||!p->only_region)goto done;
  unsigned *pred=u,*head=pred+nb,*link=head+nb,*rank=link+nb,*order=rank+nb,
    *bar=order+nb,*reads=bar+nb,*outside=reads+base,*all=outside+base,*mapped=all+base,
    *rnext=mapped+base,*child=rnext+nv,*edge=child+nv;
  /* Include exactly the real projected edges. A block with a call is a
   * legal local region, but not a transparent carrier for these children. */
  unsigned no=0;
  for(unsigned b=0;b<nb;b++){
    for(unsigned i=f->block[b].start;i<f->block[b].end;i++)
      if(f->v[i].op==AIR_CALL||f->v[i].op==AIR_RAW_ASM)bar[b]=1;
    if(f->block[b].exit==AIR_JMPI)bar[b]=1;
  }
  for(unsigned b=0;b<nb;b++){
    unsigned q=0;
    for(unsigned j=p->roff[b];j<p->roff[b+1];j++){
      unsigned s=p->from[j]+1u;if(q&&q!=s){q=0;break;}q=s;
    }
    if(!b||!q||q==b+1u||bar[b]||bar[q-1]){order[no++]=b;continue;}
    pred[b]=q;link[b]=head[q-1];head[q-1]=b+1u;
  }
  for(unsigned j=0;j<no;j++){unsigned b=order[j];rank[b]=j+1;
    for(unsigned q=head[b];q;q=link[q-1])order[no++]=q-1;}
  /* A disconnected pure one-predecessor cycle has no establishing entry. */
  for(unsigned b=0;b<nb;b++)if(!rank[b]){pred[b]=0;rank[b]=++no;}
  for(unsigned k=0;k<p->ne;k++)edge[p->edge[k].edge]=k+1;
  for(unsigned i=0;i<nv;i++){
    unsigned id=p->map[i];if(!id||id>x->max_id||!x->value[id].home||p->bank.obj[id].color>=0)continue;
    const AirValue *v=f->v+i;
    if(v->op!=AIR_VGET||v->aux||!p->bind.skip[i]||p->edge_of[i]||
       p->edge_read[i]||!p->read_count[i]){outside[id]=1;continue;}
    rnext[i]=reads[id];reads[id]=i+1u;++all[id];
  }
  /* A canonical source consumed on a phi edge is not just a local VGET;
   * never eclipse it based on selector demand alone (including self phis). */
  for(unsigned j=0;j<x->ni;j++){
    const AirCrossInput *in=x->input+j;
    unsigned src[]={in->lhs?0:in->value,in->lhs,in->rhs};
    for(unsigned k=0;k<3;k++)if(src[k]&&src[k]<=x->max_id)outside[x->value[src[k]].root]=1;
  }
  unsigned nr=0;
  for(unsigned id=1;id<=x->max_id;id++)if(reads[id]&&p->bank.obj[id].first&&p->bank.obj[id].benefit)
    roots[nr++]=(X64RaPriority){p->bank.obj[id].benefit,id};
  qsort(roots,nr,sizeof *roots,x64ra_priority);
  uint64_t work=16ull*(nv+nb+x->ni+32u);
  for(unsigned j=0;j<nr&&work;j++){
    unsigned id=roots[j].id,n=0,db=p->def[id]-1u,phi=x->value[id].phi;
    if(db>=nb)goto done;
    for(unsigned k=p->bank.obj[id].first;k;k=p->bank.seg[k].next){
      X64RaSeg s=p->bank.seg[k];unsigned b=x64ra_seg_block(f,s.start);
      if(node[b].stamp==id||s.end>x64ra_endpos(f,b))goto done;
      node[b]=(X64RaIslandNode){.stamp=id,.lo=s.start,.hi=s.end};
      list[n++]=(X64RaRank){rank[b],b};
    }
    if(work<=n+all[id])break;work-=n+all[id];
    int prime=phi&&node[db].stamp==id&&!bar[db];
    if(prime){
      const AirCrossPhi *d=x->phi+phi;
      if(!d->count||d->count>work)prime=0;
      else{work-=d->count;for(unsigned z=0;z<d->count&&prime;z++){
        const AirCrossInput *in=x->input+d->first+z;
        prime=air_cross_move(x,d,in)&&edge[in->edge]&&p->edge[edge[in->edge]-1].target==db;
      }}
    }
    for(unsigned q=reads[id];q;q=rnext[q-1]){
      unsigned i=q-1,b=p->pb[i];X64RaIslandNode *t=node+b;
      unsigned until=x64ra_capture_bound(p,f,a,L,i);
      if(t->stamp!=id||until>t->hi||x64ra_at(b,i)<t->lo)goto done;
      if(!t->read||q<t->read)t->read=q;
      ++t->nread;t->units+=(uint64_t)p->read_units[i]*x64ra_w(p,b);
      if(until>t->tail)t->tail=until;
    }
    qsort(list,n,sizeof *list,x64ra_rank_cmp);
    for(unsigned z=0;z<n;z++){
      unsigned b=list[z].b,pr=pred[b];X64RaIslandNode *t=node+b;
      if(b==db&&prime){t->anchor=b+1;t->phi=1;}
      else if(pr&&node[pr-1].stamp==id&&node[pr-1].anchor&&
          node[pr-1].hi==x64ra_endpos(f,pr-1)&&t->lo==x64ra_at(b,f->block[b].start))
        t->anchor=node[pr-1].anchor;
      else if(t->read&&!bar[b])t->anchor=b+1u;
      if(t->read&&t->anchor){
        X64RaIslandNode *h=node+t->anchor-1u;++h->distinct;h->terms+=t->nread;h->total+=t->units;
        t->end=t->tail;t->demand=1;
      }
    }
    for(unsigned z=n;z--;){
      unsigned b=list[z].b;X64RaIslandNode *t=node+b;
      if(t->demand&&t->anchor!=b+1u){
        if(!pred[b]||node[pred[b]-1].anchor!=t->anchor)goto done;
        X64RaIslandNode *parent=node+pred[b]-1u;
        parent->end=x64ra_endpos(f,pred[b]-1u);parent->demand=1;
      }
    }
    for(unsigned z=0;z<n;z++){
      unsigned b=list[z].b;X64RaIslandNode *t=node+b;
      if(!t->demand||!t->anchor)continue;
      X64RaIslandNode *h=node+t->anchor-1u;
      unsigned entry=t->anchor-1u,start=x64ra_at(b,f->block[b].start);
      if(b==entry){
        if(!h->phi&&h->distinct<2)continue;
        if(!h->phi)start=x64ra_at(b,h->read-1u);
        int exclusive=h->phi&&!outside[id]&&(!p->loop_required||!p->loop_required[id])&&h->terms==all[id];
        uint64_t cost=(uint64_t)(exclusive?0u:2u)*x64ra_w(p,b);
        if(h->total<=cost||p->bank.n+1>=p->shape_cap||p->bank.n-base+1>=8192u)continue;
        unsigned c=++p->bank.n;h->id=c;p->def[c]=b+1;
        p->bank.obj[c]=(X64RaObj){.origin=id,.parent=id,.kind=6,.cls=p->bank.obj[id].cls,.benefit=h->total-cost};
        if(h->phi){
          p->phi_region[id]=c;p->only_region[id]=(uint8_t)exclusive;
          const AirCrossPhi *d=x->phi+phi;
          for(unsigned a0=0;a0<d->count;a0++){
            const AirCrossInput *in=x->input+d->first+a0;
            if(!in->lhs&&!air_cross_literal(x,in->value)){
              unsigned src=x->value[in->value].root;
              unsigned w=x64ra_weight(x64_region_edge_ordinal_freq(&x->graph,&p->freq,in->pred,in->edge));
              if(!x64ra_affinity(&p->bank,c,src,w))goto done;
            }
          }
        }else p->which[c]=h->read;
      }
      if(!h->id)continue;
      if(start<t->lo||t->end>t->hi||!x64ra_seg(&p->bank,h->id,start,t->end))goto done;
    }
    for(unsigned q=reads[id];q;q=rnext[q-1]){
      unsigned a0=node[p->pb[q-1]].anchor;if(a0){child[q-1]=node[a0-1].id;
        if(child[q-1]&&!x64ra_child_endpoints(p,child[q-1],q-1))goto done;}
    }
  }
  x64ra_constraints(p,f,a,L,base);if(!x64ra_place_range(&p->bank,base,1))goto done;
  for(unsigned i=0;i<nv;i++)if(child[i]&&p->bank.obj[child[i]].color>=0){
    unsigned c=child[i];p->map[i]=c;++mapped[p->bank.obj[c].parent];++p->island_reads;
    if(p->which[c]==i+1)p->bind.skip[i]=0;
  }
  for(unsigned c=base;c<=p->bank.n;c++)if(p->bank.obj[c].color>=0){
    /* All references are now rebound. A subsequent local auction may use
     * surrounding gaps, but must not evict this committed entry contract. */
    p->bank.obj[c].evicted=1;++p->islands;
  }
  for(unsigned id=1;id<=x->max_id;id++)if(p->phi_region[id]){
    if(p->bank.obj[p->phi_region[id]].color<0){p->phi_region[id]=0;p->only_region[id]=0;}
    else{++p->primed;if(p->only_region[id]){
      if(outside[id]||mapped[id]!=all[id])goto done;++p->eclipsed;
    }}
  }
  ok=1;
done:free(u);free(node);free(list);free(roots);return ok;
}

/* Independent must-state proof over final physical pieces. Do not consult
 * the construction forest, its anchors, ranks or profitability estimates.
 * At every non-materializing entry ALL real predecessors must carry the
 * same child to exit. Normal reads must lie inside a proved segment. */
static int x64ra_verify_islands(const X64Ra *p,const AirFunction *f,const AirAllocation *alloc){
  if(p->loop_required&&p->only_region)for(unsigned i=1;i<=p->x->max_id;i++)
    if(p->loop_required[i]&&p->only_region[i])return 0;
  if(!p->islands)return 1;
  unsigned nb=f->nb,nv=f->nv,edges=p->roff[nb],oe=p->ne?p->x->graph.off[p->x->graph.n]:0;
  unsigned *u=calloc(8ull*nb+p->bank.n+3ull+nv+edges+oe,sizeof *u);if(!u)return 0;
  unsigned *seen=u,*lo=seen+nb,*hi=lo+nb,*visited=hi+nb,*queue=visited+nb,*pos=queue+nb,
    *off=pos+nb,*succ=off+nb+1u,*index=succ+edges,*head=index+oe,*link=head+p->bank.n+1u;
  int ok=0;
  /* Independent forward projection, not the chooser's predecessor forest. */
  for(unsigned j=0;j<edges;j++){if(p->from[j]>=nb)goto done;++off[p->from[j]+1u];}
  for(unsigned b=0;b<nb;b++)off[b+1]+=off[b];
  memcpy(pos,off,nb*sizeof *pos);
  for(unsigned b=0;b<nb;b++)for(unsigned j=p->roff[b];j<p->roff[b+1];j++)succ[pos[p->from[j]]++]=b;
  for(unsigned k=0;k<p->ne;k++){
    unsigned e=p->edge[k].edge;if(e>=oe||index[e])goto done;index[e]=k+1;
  }
  /* Revisit ORIGINAL phi operands, including PRE and aliases. The selected
   * copy list can lack an input altogether, so cannot prove stack elision. */
  for(unsigned k=1;k<=p->x->np;k++){
    const AirCrossPhi *d=p->x->phi+k;unsigned id=p->x->value[d->id].root;
    if(id!=d->id||!p->selected_demand[id])continue;
    for(unsigned j=0;j<d->count;j++){
      const AirCrossInput *in=p->x->input+d->first+j;
      unsigned src[]={in->lhs?0:in->value,in->lhs,in->rhs};
      for(unsigned z=0;z<3;z++)if(src[z]){
        if(src[z]>p->x->max_id)goto done;
        unsigned r=p->x->value[src[z]].root;if(r>p->x->max_id||p->only_region[r])goto done;
      }
    }
  }
  for(unsigned i=0;i<nv;i++){
    unsigned id=p->map[i];const AirValue *v=f->v+i;
    if(id<=p->x->max_id&&p->only_region[id])goto done;
    if((v->op==AIR_VGET||v->op==AIR_VSET)&&v->imm<f->nvars){
      unsigned r=p->var[v->imm];
      if(r<=p->x->max_id&&p->only_region[r]&&(alloc->last[i]||p->read_count[i])){
        if(v->op==AIR_VGET){if(id!=p->phi_region[r])goto done;}
        else if(!p->edge_of[i]||!p->bind.skip[i])goto done;
      }
    }
    if(!id||p->bank.obj[id].kind!=6)continue;
    link[i]=head[id];head[id]=i+1;
  }
  for(unsigned c=1;c<=p->bank.n;c++){
    const X64RaObj *o=p->bank.obj+c;
    if(o->kind!=6||o->color<0)continue;
    unsigned parent=o->parent,db=p->def[c]-1u,anchor=p->which[c],pieces=0;
    if(db>=nb||!parent||parent>p->x->max_id||!head[c])goto done;
    for(unsigned k=o->first;k;k=p->bank.seg[k].next){
      X64RaSeg s=p->bank.seg[k];unsigned b=x64ra_seg_block(f,s.start);
      if(seen[b]==c||s.end>x64ra_endpos(f,b))goto done;
      seen[b]=c;lo[b]=s.start;hi[b]=s.end;++pieces;
    }
    if(seen[db]!=c)goto done;
    if(anchor){
      if(anchor>nv||p->pb[anchor-1]!=db||p->map[anchor-1]!=c||p->bind.skip[anchor-1]||
         lo[db]!=x64ra_at(db,anchor-1))goto done;
    }else{
      unsigned phi=p->x->value[parent].phi;
      if(!phi||p->phi_region[parent]!=c||p->x->phi[phi].id!=parent||
         p->l->block_map[p->x->phi[phi].block]!=db||lo[db]!=x64ra_at(db,f->block[db].start))goto done;
      const AirCrossPhi *d=p->x->phi+phi;
      if(!d->count||d->count!=p->roff[db+1]-p->roff[db])goto done;
      for(unsigned j=0;j<d->count;j++){
        const AirCrossInput *in=p->x->input+d->first+j;
        if(!air_cross_move(p->x,d,in)||in->edge>=oe||!index[in->edge])goto done;
        const X64RaEdge *e=p->edge+index[in->edge]-1;
        if(e->target!=db||e->ord!=j||p->x->graph.to[in->edge]!=d->block)goto done;
      }
    }
    for(unsigned k=o->first;k;k=p->bank.seg[k].next){
      unsigned b=x64ra_seg_block(f,p->bank.seg[k].start);
      if(b==db)continue;
      if(!b||lo[b]!=x64ra_at(b,f->block[b].start)||p->roff[b]==p->roff[b+1])goto done;
      for(unsigned j=p->roff[b];j<p->roff[b+1];j++){
        unsigned pred=p->from[j];
        if(seen[pred]!=c||hi[pred]!=x64ra_endpos(f,pred))goto done;
      }
    }
    /* A disconnected cycle can satisfy the backwards local property
     * vacuously. Prove that ALL pieces are established from this entry. */
    unsigned tail=1;queue[0]=db;visited[db]=c;
    for(unsigned j=0;j<tail;j++){
      unsigned b=queue[j];if(hi[b]!=x64ra_endpos(f,b))continue;
      for(unsigned e=off[b];e<off[b+1];e++){
        unsigned q=succ[e];if(seen[q]!=c||visited[q]==c)continue;
        if(lo[q]!=x64ra_at(q,f->block[q].start))goto done;
        visited[q]=c;queue[tail++]=q;
      }
    }
    if(tail!=pieces)goto done;
    for(unsigned q=head[c];q;q=link[q-1]){
      unsigned i=q-1,b=p->pb[i];const AirValue *v=f->v+i;
      if(b>=nb||v->op!=AIR_VGET||v->aux||v->imm>=f->nvars||p->var[v->imm]!=parent||
         (q!=anchor&&!p->bind.skip[i])||seen[b]!=c||x64ra_at(b,i)<lo[b]||
         !p->read_end[i]||p->read_end[i]-1u>f->block[b].end||
         x64ra_at(b,p->read_end[i]-1u)>=hi[b])goto done;
    }
  }
  ok=1;
done:free(u);return ok;
}
