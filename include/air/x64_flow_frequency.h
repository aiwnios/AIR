/* Conservative block/ordinal visit rates for one execution of entry.
 * The posterior edge flows, not a second loop-depth formula, are the source
 * of all edge prices. A bounded residual follows real escape edges; only a
 * genuinely closed positive-probability class has a finite-horizon sink. */
#pragma once

static int x64_flow_frequency(const AirFunction *f,const AirFlow *g,X64RegionFreq *r) {
  enum { SWEEPS=48 };
  const unsigned n=g->n,edges=g->off[n],none=UINT_MAX;
  if(n!=f->nb)return 0;
  unsigned *u=calloc(12ull*n+edges+1,sizeof *u);
  double *v=calloc(3ull*n+2ull*edges+1,sizeof *v);
  if(!u||!v){free(u);free(v);return 0;}
  unsigned *dups=u,*seen=dups+n,*stack=seen+n,*iter=stack+n,*post=iter+n,
    *head=post+n,*tail=head+n,*next=tail+n,*comps=next+n,*dist=comps+n,
    *rhead=dist+n,*src=rhead+n,*rlink=src+n;
  double *pending=v,*visits=pending+n,*prev=visits+n,*prob=prev+n,*flow=prob+edges;
  int ok=0;
  r->consistent=1;r->measured=f->block_counts&&f->block_counts[0];
  /* SWITCH ordinal multiplicity is not evidence that a shared case body
   * runs more often. Each distinct destination has one unprofiled vote.
   * In a loop, one exit decision gets an exit prior, not one per case. */
  for(unsigned b=0;b<n;b++){
    unsigned l=g->off[b],h=g->off[b+1];if(l==h)continue;
    if(f->branch_prob&&f->block[b].exit==AIR_JNZ&&h-l==2){
      /* AIR's CSR ordinal zero is fallthrough, even for equal destinations. */
      double taken=f->branch_prob[b]/65535.;prob[l]=1.-taken;prob[l+1]=taken;continue;
    }
    unsigned hint=!r->measured&&h-l==2?air_source_taken_hint(f,b):0;
    if(hint){
      /* A source guess never certifies unreachable code. Profile rows
       * above remain exact, including their zero-probability ordinals. */
      double taken=(hint-1)*.001;if(taken<.001)taken=.001;if(taken>.999)taken=.999;
      prob[l]=1.-taken;prob[l+1]=taken;continue;
    }
    for(unsigned e=l;e<h;e++)dups[g->to[e]]++;
    double w[2]={0,0},anchored=0,unanchored=0;
    for(unsigned e=l;e<h;e++){
      unsigned s=g->to[e],exit=g->cyclic[b]&&
        (g->component[b]!=g->component[s]||r->depth[s]<r->depth[b]);
      prob[e]=(double)r->branch_w[s]/dups[s];w[exit]+=prob[e];
    }
    for(unsigned e=l;e<h;e++){
      unsigned s=g->to[e],exit=g->cyclic[b]&&
        (g->component[b]!=g->component[s]||r->depth[s]<r->depth[b]);
      prob[e]=prob[e]/w[exit]*(w[!exit]>0?(exit?0.125:0.875):1.);
      if(r->measured&&f->block_counts[b]&&s!=0&&g->roff[s+1]-g->roff[s]==dups[s])
        anchored+=(double)f->block_counts[s]/((double)f->block_counts[b]*dups[s]);
      else unanchored+=prob[e];
    }
    if(r->measured&&f->block_counts[b]&&anchored<=1.000000001&&(unanchored>0||anchored>0.999999999)){
      for(unsigned e=l;e<h;e++){
        unsigned s=g->to[e];
        if(s!=0&&g->roff[s+1]-g->roff[s]==dups[s])
          prob[e]=(double)f->block_counts[s]/((double)f->block_counts[b]*dups[s]);
        else if(unanchored>0)prob[e]*=(anchored>=1?0:1.-anchored)/unanchored;
      }
    }
    for(unsigned e=l;e<h;e++)dups[g->to[e]]=0;
  }
  if(r->measured){
    /* Preserve measured rows and exact branch probabilities. Block counts
     * needn't identify individual incoming edges. Fit the remaining switch/
     * branch ordinals to measured successor marginals with bounded sparse
     * proportional updates. Measured numbers are never overwritten, even for
     * inconsistent/rounded profiles; expose the maximum remaining mismatch. */
    double calls=0;
    for(unsigned b=0;b<n;b++){
      double m=(double)f->block_counts[b]/f->block_counts[0];
      r->freq[b]=(float)m;r->loop_freq[b]=(float)(m>1?1:m);visits[b]=m;
      if(g->off[b]==g->off[b+1])calls+=m;
      unsigned l=g->off[b],h=g->off[b+1];
      seen[b]=(h-l<=1)||(f->branch_prob&&f->block[b].exit==AIR_JNZ);
      for(unsigned e=l;e<h;e++)flow[e]=m*prob[e];
    }
    /* Entry can itself be a loop header: completed invocations rather than
     * all entry-block visits supply external inflow in that case. */
    double inject=g->roff[1]==g->roff[0]?1.:(calls>1?1:calls);
    visits[0]-=inject;
    for(unsigned b=0;b<n;b++)if(seen[b])
      for(unsigned e=g->off[b];e<g->off[b+1];e++)visits[g->to[e]]-=flow[e];
    for(unsigned it=0;it<SWEEPS;it++){
      memset(pending,0,n*sizeof *pending);
      for(unsigned b=0;b<n;b++)if(!seen[b])
        for(unsigned e=g->off[b];e<g->off[b+1];e++)pending[g->to[e]]+=flow[e];
      double err=0;
      for(unsigned b=0;b<n;b++){
        double target=visits[b]>0?visits[b]:0;
        double delta=fabs(pending[b]-target)/(1+target);if(delta>err)err=delta;
        prev[b]=pending[b]>0?target/pending[b]:1.;
      }
      if(err<1e-8)break;
      for(unsigned b=0;b<n;b++)if(!seen[b]){
        unsigned l=g->off[b],h=g->off[b+1];double sum=0;
        for(unsigned e=l;e<h;e++){flow[e]*=prev[g->to[e]];sum+=flow[e];}
        double m=(double)f->block_counts[b]/f->block_counts[0];
        for(unsigned e=l;e<h;e++)flow[e]=m*(sum>0?flow[e]/sum:prob[e]);
      }
    }
    memset(pending,0,n*sizeof *pending);pending[0]=inject;
    for(unsigned b=0;b<n;b++)for(unsigned e=g->off[b];e<g->off[b+1];e++){
      double m=(double)f->block_counts[b]/f->block_counts[0];
      r->edge_share[e]=(float)(m>0?flow[e]/m:prob[e]);pending[g->to[e]]+=flow[e];
    }
    for(unsigned b=0;b<n;b++){
      double m=(double)f->block_counts[b]/f->block_counts[0],err=fabs(m-pending[b])/(1+m);
      if(err>r->profile_residual)r->profile_residual=err;
    }
    ok=1;goto done;
  }
  /* RPO supplies a useful order within each SCC and orders component first
   * occurrences topologically (Kosaraju). No recursion at the CFG limit. */
  unsigned sp=1,np=0,nc=0;stack[0]=0;seen[0]=1;
  memcpy(iter,g->off,n*sizeof *iter);memset(head,255,n*sizeof *head);
  memset(next,255,n*sizeof *next);memset(dist,255,n*sizeof *dist);
  memset(rhead,255,n*sizeof *rhead);
  while(sp){
    unsigned b=stack[sp-1];
    if(iter[b]==g->off[b+1]){post[np++]=b;--sp;continue;}
    unsigned s=g->to[iter[b]++];if(!seen[s]){seen[s]=1;stack[sp++]=s;}
  }
  for(unsigned k=np;k--;){
    unsigned b=post[k],c=g->component[b];
    if(head[c]==none){head[c]=b;comps[nc++]=c;}else next[tail[c]]=b;
    tail[c]=b;
    for(unsigned e=g->off[b];e<g->off[b+1];e++)if(prob[e]>0){
      unsigned s=g->to[e];rlink[e]=rhead[s];rhead[s]=e;
    }
  }
  /* Reverse CSR with exact ordinals (zero probability branches must not
   * leak mass). The forward predecessor for an ordinal is recovered once. */
  unsigned *owner=malloc(((size_t)edges+1)*sizeof *owner);
  if(!owner)goto done;
  for(unsigned b=0;b<n;b++)for(unsigned e=g->off[b];e<g->off[b+1];e++)owner[e]=b;
  pending[0]=1.;
  for(unsigned j=0;j<nc;j++){
    unsigned c=comps[j];
    double entry=0;
    for(unsigned b=head[c];b!=none;b=next[b])entry+=pending[b];
    if(entry==0)continue;
    unsigned sweeps=g->cyclic[c]?SWEEPS:1;
    double rem=entry;
    for(unsigned k=0;k<sweeps;k++){
      unsigned seeds=0,seed=none;
      if(sweeps>1)for(unsigned b=head[c];b!=none;b=next[b]){
        prev[b]=visits[b];if(pending[b]){++seeds;seed=b;}
      }
      double before=rem;
      for(unsigned b=head[c];b!=none;b=next[b]){
        double m=pending[b];if(m==0)continue;pending[b]=0;
        double self=0;
        for(unsigned e=g->off[b];e<g->off[b+1];e++)if(g->to[e]==b)self+=prob[e];
        int eliminate=self>0&&self<1.-1e-8;
        if(eliminate)m/=1.-self;
        visits[b]+=m;
        for(unsigned e=g->off[b];e<g->off[b+1];e++){
          double t=m*prob[e];flow[e]+=t;if(!eliminate||g->to[e]!=b)pending[g->to[e]]+=t;
        }
      }
      rem=0;unsigned unfinished=0;
      for(unsigned b=head[c];b!=none;b=next[b])if(pending[b]){rem+=pending[b];++unfinished;}
      /* One returning frontier is a renewal state. The next sweep is the
       * same linear traversal scaled by rem/before: sum its geometric
       * series exactly, charging every internal and external ordinal. */
      if(seeds==1&&unfinished==1&&pending[seed]&&rem<before*(1.-1e-8)){
        double extra=rem/(before-rem);
        pending[seed]=0;
        for(unsigned b=head[c];b!=none;b=next[b]){
          double add=(visits[b]-prev[b])*extra;visits[b]+=add;
          for(unsigned e=g->off[b];e<g->off[b+1];e++){
            unsigned s=g->to[e];double t=add*prob[e];flow[e]+=t;
            if(g->component[s]!=c)pending[s]+=t;
          }
        }
        rem=0;
      }
      if(rem<=entry*1e-9)break;
    }
    if(rem==0)continue;
    unsigned count=0;
    for(unsigned b=head[c];b!=none;b=next[b]){
      if(!pending[b]&&!g->cyclic[c])continue;
      int escapes=g->off[b]==g->off[b+1];
      for(unsigned e=g->off[b];e<g->off[b+1];e++)
        if(prob[e]>0&&g->component[g->to[e]]!=c){escapes=1;break;}
      if(escapes){dist[b]=0;src[count++]=b;}
    }
    for(unsigned h=0;h<count;h++){
      unsigned b=src[h];
      for(unsigned e=rhead[b];e!=none;e=rlink[e]){
        unsigned p=owner[e];if(g->component[p]==c&&dist[p]==none){
          dist[p]=dist[b]+1;src[count++]=p;
        }
      }
    }
    for(unsigned b=head[c];b!=none;b=next[b]){
      r->tail_mass+=pending[b];
      if(dist[b]==none&&pending[b]){
        visits[b]+=pending[b];r->sink[b]=(float)pending[b];pending[b]=0;
      }
    }
    while(count){
      unsigned b=src[--count];double m=pending[b];if(!m)continue;
      pending[b]=0;visits[b]+=m;double weights=0;
      for(unsigned e=g->off[b];e<g->off[b+1];e++){
        unsigned s=g->to[e];if(g->component[s]!=c||dist[s]<dist[b])weights+=prob[e];
      }
      if(weights>0)for(unsigned e=g->off[b];e<g->off[b+1];e++){
        unsigned s=g->to[e];if(g->component[s]!=c||dist[s]<dist[b]){
          double t=m*prob[e]/weights;flow[e]+=t;pending[s]+=t;
        }
      }
    }
  }
  free(owner);
  /* Independently reconcile each published node with its incoming and
   * outgoing real ordinals. This also catches an erroneous SCC order. */
  memset(pending,0,n*sizeof *pending);pending[0]=1.;
  for(unsigned b=0;b<n;b++)for(unsigned e=g->off[b];e<g->off[b+1];e++)pending[g->to[e]]+=flow[e];
  for(unsigned b=0;b<n;b++){
    double m=visits[b],out=r->sink[b],tol=1e-7*(1.+m);
    if(!(m>=0)||fabs(pending[b]-m)>tol)goto done;
    for(unsigned e=g->off[b];e<g->off[b+1];e++){
      out+=flow[e];r->edge_share[e]=(float)(m>0?flow[e]/m:prob[e]);
    }
    if(g->off[b]!=g->off[b+1]&&fabs(m-out)>tol)goto done;
    r->freq[b]=(float)m;r->loop_freq[b]=(float)(m>1?1:m);
  }
  ok=1;
done:free(u);free(v);return ok;
}
