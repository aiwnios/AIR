/* Compact only placed and patched intra-function machine branches. The
 * selector, edge programs and register decisions have already emitted their
 * exact sizes. Local intra-instruction branches and whole switch bodies
 * are opaque, never shortened; switch fixups replay at their new addresses.
 * An ineligible metadata contract leaves the original bytes untouched. */
#pragma once
typedef struct {unsigned site,target;} X64PgoFixup;
typedef struct {unsigned start,end,target,removed;uint8_t code,small,dead;} X64RaBranch;
static unsigned x64ra_before(const X64RaBranch *v,unsigned n,unsigned at){
  unsigned lo=0;while(lo<n){unsigned m=lo+(n-lo)/2u;if(v[m].end<=at)lo=m+1;else n=m;}return lo;
}
static unsigned x64ra_offset(const X64RaBranch *v,unsigned n,unsigned at){
  unsigned k=x64ra_before(v,n,at);return at-(k?v[k-1].removed:0);
}
static int x64ra_whole(const X64RaBranch *v,unsigned n,unsigned at,unsigned width,unsigned size){
  if(at>size||width>size-at)return 0;unsigned k=x64ra_before(v,n,at);
  if(k==n)return 1;
  return width?at+width<=v[k].start:at<=v[k].start;
}
static int32_t x64ra_disp(const uint8_t *p){
  uint32_t v=(uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
  return v<=INT32_MAX?(int32_t)v:(int32_t)((int64_t)v-INT64_C(4294967296));
}
static int x64ra_branch_add(const X64Stream *s,X64RaBranch *v,unsigned n,unsigned site,unsigned target,int kind){
  if(site<1||site>s->len||s->len-site<4||target>s->len)return 0;
  unsigned end=site+4u,start;uint8_t op;
  if((kind==0||kind==2)&&site>=2u&&s->bytes[site-2]==0x0f&&(s->bytes[site-1]&0xf0)==0x80){
    start=site-2u;op=0x70u|(s->bytes[site-1]&15u);
  }else if((kind==0||kind==1)&&s->bytes[site-1]==0xe9){
    start=site-1u;op=0xeb;
  }else return 0;
  if((n&&v[n-1].end>start)||(int64_t)end+x64ra_disp(s->bytes+site)!=target)return 0;
  v[n]=(X64RaBranch){start,end,target,0,op,0,0};return 1;
}
/* The pair-collapse pass has already fixed targets/anchors. Every surviving
 * machine branch contributes at least two bytes; a next-target edge can
 * disappear iff its forward interval contains only contiguous dead sites.
 * Resolve that width-independent, forward-only deletion closure backwards.
 * Once the live set is fixed, growth from all-short is monotone. */
static inline unsigned x64ra_width_prefix(X64RaBranch *v,unsigned n){
  unsigned removed=0;
  for(unsigned j=0;j<n;j++){
    unsigned width=v[j].end-v[j].start;
    removed+=v[j].dead?width:v[j].small?width-2u:0u;
    v[j].removed=removed;
  }
  return removed;
}
static inline int x64ra_width_g1(X64RaBranch *v,unsigned n,const unsigned *tidx,
    unsigned *q,unsigned *shorts,unsigned *deads,unsigned *dropped,unsigned *it){
  unsigned old_dead=*deads,run=0,new_dead=old_dead;
  for(unsigned j=n;j--;){
    unsigned end=(j+1u<n&&v[j].end==v[j+1u].start)?run:v[j].end;
    if(v[j].dead){v[j].dead=2;run=end;} /* mark original pair deletions for rollback */
    else if(v[j].target>=v[j].end&&v[j].target<=end){
      v[j].dead=1;run=end;++new_dead;
    }else{v[j].small=1;run=v[j].start;}
  }
  unsigned removed=x64ra_width_prefix(v,n),forced=0,m=0,rounds=0;
  /* All distances in this first scan use the same all-short prefix. */
  for(unsigned j=0;j<n;j++){
    if(v[j].dead)continue;
    unsigned k=tidx[j];
    int64_t d=(int64_t)v[j].target-(k?v[k-1].removed:0u)
             -(int64_t)v[j].start+(j?v[j-1].removed:0u)-2;
    if(d<INT8_MIN||d>INT8_MAX){v[j].small=0;++forced;}
    else if(n<8u||(k>j?d+4*(int64_t)(k-j-1u)>INT8_MAX:
                         d-4*(int64_t)(j-k)<INT8_MIN))q[m++]=j;
  }
  /* Sparse queue for normal layouts, bounded work for pathological chains.
   * Tiny layouts use caller's stack queue; no allocation in this helper.
   * On budget exhaustion restore exactly the existing post-pair state. */
  uint64_t work=0,budget=(uint64_t)n*12u;
  unsigned promoted=forced;
  while(promoted){
    if(work+n+m>budget)goto rollback;
    work+=n+m;
    removed=x64ra_width_prefix(v,n);++rounds;
    if(!m)break;
    promoted=0;
    unsigned rem=0;
    for(unsigned i=0;i<m;i++){
      unsigned j=q[i],k=tidx[j];
      int64_t d=(int64_t)v[j].target-(k?v[k-1].removed:0u)
               -(int64_t)v[j].start+(j?v[j-1].removed:0u)-2;
      if(d<INT8_MIN||d>INT8_MAX){v[j].small=0;++promoted;}
      else q[rem++]=j;
    }
    m=rem;
  }
  unsigned count=0;
  for(unsigned j=0;j<n;j++)if(v[j].small&&!v[j].dead)++count;
  *shorts=count+new_dead-old_dead;*deads=new_dead;*dropped=removed;*it=rounds;
  return 1;
rollback:
  for(unsigned j=0;j<n;j++){v[j].dead=v[j].dead==2;v[j].small=0;}
  (void)x64ra_width_prefix(v,n);
  return 0;
}
/* Returns 0 only for a failed postcondition AFTER editing the private trial;
 * the caller then discards its complete machine image. Every admission
 * veto is before edits and retains the original full-width branches. */
static inline int x64ra_finalize_branches_full(AirFunction *f,AirOffsets *off,X64Stream *s,X64FpPool *pool,
    const X64PgoFixup *physical,unsigned nf,unsigned trace,X64MetaBuf *meta,
    unsigned *switch_end,unsigned shared_epilogue){
  if(!f->nb||f->nb>65536||s->len>INT32_MAX||(!physical&&nf)||nf>2u*f->nb||
     f->x64_place_raw||f->has_setjmp||f->x64_gnu_setjmp)return 1;
  for(unsigned j=0;j<f->nasms;j++)if(!air_x64_elf_label(f->asms+j))return 1;
  unsigned size=s->len,n=0,shorts=0,it=0;int ok=1;
  X64RaBranch *v=calloc((physical?nf:f->nb)+1u,sizeof *v);if(!v)return 1;
  if(physical){
    for(unsigned j=0;j<nf;j++){
      unsigned t=physical[j].target;
      unsigned target_off;
      if(t<f->nb)target_off=off->block[t];
      else if(t==f->nb&&shared_epilogue<=size)target_off=shared_epilogue;
      else goto done;
      if(!x64ra_branch_add(s,v,n,physical[j].site,target_off,0))goto done;
      ++n;
    }
  }else for(unsigned k=0;k<f->nb;k++){
    const AirBlock *b=f->block+k;
    if(b->exit!=AIR_JNZ&&(b->exit!=AIR_JMP||b->target==k+1))continue;
    unsigned end=k+1<f->nb?off->block[k+1]:size;
    if(b->target>=f->nb||end<4||!x64ra_branch_add(s,v,n,end-4,off->block[b->target],b->exit==AIR_JNZ?2:1)||
       v[n].start<off->end[k])goto done;
    ++n;
  }
  const char *trial=getenv("AIR_BRANCH_G1_TRIAL");
  int use_g1=trial&&!strcmp(trial,"1");
  unsigned *tidx=malloc((size_t)(n+1u)*(use_g1&&n>=16u?2u:1u)*sizeof *tidx);
  if(!tidx)goto done;
  for(unsigned j=0;j<n;j++){
    if(v[j].target>size){free(tidx);goto done;}
    unsigned k=x64ra_before(v,n,v[j].target);
    if(k<n&&v[j].target>v[k].start){free(tidx);goto done;}
    tidx[j]=k;
  }
  for(unsigned k=0,cur=0;k<f->nb;k++){
    unsigned b0=off->block[k],e0=off->end[k];
    if(b0>size||e0>size){free(tidx);goto done;}
    if(switch_end&&switch_end[k]&&!x64ra_whole(v,n,switch_end[k],0,size)){free(tidx);goto done;}
    if(k&&b0<off->block[k-1]){
      if(!x64ra_whole(v,n,b0,0,size)||!x64ra_whole(v,n,e0,0,size)){free(tidx);goto done;}
      continue;
    }
    while(cur<n&&v[cur].end<=b0)++cur;
    if(cur<n&&b0>v[cur].start){free(tidx);goto done;}
    unsigned c2=cur;
    while(c2<n&&v[c2].end<=e0)++c2;
    if(c2<n&&e0>v[c2].start){free(tidx);goto done;}
  }
  for(unsigned j=0;j<off->nblob_refs;j++){
    const X64BlobRef *b=off->blob_refs+j;unsigned w=4; /* AIR’s ELF/x86 address and call relocation fields are 32-bit. */
    if(!x64ra_whole(v,n,b->site,w,size)){free(tidx);goto done;}
  }
  for(unsigned j=0;j<off->nladdr_refs;j++)if(!x64ra_whole(v,n,off->laddr_refs[j].site,4,size)){free(tidx);goto done;}
  for(unsigned j=0;j<pool->refs;j++)if(!x64ra_whole(v,n,pool->site[j],4,size)){free(tidx);goto done;}
  for(unsigned j=0;j<f->nasms;j++)if(f->asms[j].emit_off>size||
      !x64ra_whole(v,n,(unsigned)f->asms[j].emit_off,0,size)){free(tidx);goto done;}
  if(meta){
    for(unsigned j=0;j<meta->ncfi;j++)if(meta->cfi[j].at>size||
        !x64ra_whole(v,n,(unsigned)meta->cfi[j].at,0,size)){free(tidx);goto done;}
    for(unsigned j=0;j<meta->ndbg;j++)if(meta->dbg[j].at>size||
        !x64ra_whole(v,n,(unsigned)meta->dbg[j].at,0,size)){free(tidx);goto done;}
  }
  unsigned dropped=0,deads=0;
  /* Collapse adjacent `jcc Lnext; jmp Lother` where `Lnext` is the very next
   * byte after `jmp` and no block/label/metadata boundary lands between them. */
  for(unsigned j=0;j+1u<n;j++){
    if(v[j].code==0xeb||v[j+1u].code!=0xeb||v[j].end!=v[j+1u].start)continue;
    if(v[j].target!=v[j+1u].end)continue;
    unsigned mid=v[j+1u].start;
    int anchored=0;
    for(unsigned m=0;m<n&&!anchored;m++)if(v[m].target==mid)anchored=1;
    for(unsigned k=0;k<f->nb&&!anchored;k++)
      if(off->block[k]==mid||off->end[k]==mid||(switch_end&&switch_end[k]==mid))anchored=1;
    for(unsigned m=0;m<f->nasms&&!anchored;m++)if((unsigned)f->asms[m].emit_off==mid)anchored=1;
    if(meta){
      for(unsigned m=0;m<meta->ncfi&&!anchored;m++)if((unsigned)meta->cfi[m].at==mid)anchored=1;
      for(unsigned m=0;m<meta->ndbg&&!anchored;m++)if((unsigned)meta->dbg[m].at==mid)anchored=1;
    }
    if(anchored)continue;
    v[j].code^=1u;
    v[j].target=v[j+1u].target;
    tidx[j]=tidx[j+1u];
    v[j+1u].dead=1;
    ++deads;
  }
  if(deads){
    dropped=0;
    for(unsigned j=0;j<n;j++){if(v[j].dead)dropped+=v[j].end-v[j].start;v[j].removed=dropped;}
  }
  unsigned small_q[16];
  unsigned *queue=n<16u?small_q:tidx+n+1u;
  if(!(use_g1&&x64ra_width_g1(v,n,tidx,queue,&shorts,&deads,&dropped,&it)))
  for(;it<16;it++){
    unsigned newcount=0;
    for(unsigned j=0;j<n;j++){
      if(v[j].dead)continue;
      unsigned lo=v[j].start-(j?v[j-1].removed:0u);
      unsigned tk=tidx[j],to=v[j].target-(tk?v[tk-1].removed:0u);
      unsigned cur_w=v[j].small?2u:(v[j].end-v[j].start);
      if(v[j].target>=v[j].end&&to==lo+cur_w){
        v[j].dead=1;v[j].small=0;++deads;++newcount;continue;
      }
      if(!v[j].small){
        unsigned saving=v[j].end-v[j].start-2u;
        int64_t d=(int64_t)to-(v[j].target>=v[j].end?saving:0u)-lo-2;
        if(d>=INT8_MIN&&d<=INT8_MAX){v[j].small=1;++newcount;}
      }
    }
    if(!newcount)break;shorts+=newcount;dropped=0;
    for(unsigned j=0;j<n;j++){
      if(v[j].dead)dropped+=v[j].end-v[j].start;
      else if(v[j].small)dropped+=v[j].end-v[j].start-2u;
      v[j].removed=dropped;
    }
  }
  if(!shorts&&!deads){free(tidx);goto done;}
  unsigned r=0,w=0;
  for(unsigned j=0;j<n;j++){const X64RaBranch *b=v+j;unsigned k=b->start-r;
    memmove(s->bytes+w,s->bytes+r,k);w+=k;
    if(b->dead){r=b->end;continue;}
    unsigned tk=tidx[j],to=b->target-(tk?v[tk-1].removed:0u),width=b->small?2u:b->end-b->start;
    int64_t d=(int64_t)to-w-width;
    if(b->small){
      if(d<INT8_MIN||d>INT8_MAX){ok=0;free(tidx);goto done;}
      s->bytes[w]=b->code;s->bytes[w+1]=(uint8_t)d;
      if(trace>2)fprintf(stderr,"ssa-branch old=%u:%u new=%u:%u target=%u\n",b->start,b->end,w,w+2,to);
    }else{
      if(b->code==0xeb)s->bytes[w]=0xe9;else{s->bytes[w]=0x0f;s->bytes[w+1]=0x80u|(b->code&15u);}
      if(d<INT32_MIN||d>INT32_MAX||!x64_patch_rel32(s,w+width-4,(int32_t)d)){ok=0;free(tidx);goto done;}
    }
    w+=width;r=b->end;
  }
  memmove(s->bytes+w,s->bytes+r,size-r);s->len=w+size-r;
  for(unsigned j=0;j<n;j++){
    if(v[j].dead)continue;
    unsigned start=v[j].start-(j?v[j-1].removed:0u),end=v[j].end-v[j].removed;
    unsigned tk=tidx[j],to=v[j].target-(tk?v[tk-1].removed:0u);
    int64_t d=v[j].small?(int8_t)s->bytes[end-1]:x64ra_disp(s->bytes+end-4);
    if(start>=end||end>s->len||(int64_t)end+d!=to){ok=0;free(tidx);goto done;}
  }
  free(tidx);
#define X64RA_MAP(x) (x)=x64ra_offset(v,n,(unsigned)(x))
  for(unsigned k=0,cur=0,prev_b0=0;k<f->nb;k++){
    unsigned b0=off->block[k],e0=off->end[k];
    if(k&&b0<prev_b0)cur=x64ra_before(v,n,b0);
    else while(cur<n&&v[cur].end<=b0)++cur;
    prev_b0=b0;
    off->block[k]=b0-(cur?v[cur-1].removed:0u);
    unsigned c2=cur;
    while(c2<n&&v[c2].end<=e0)++c2;
    off->end[k]=e0-(c2?v[c2-1].removed:0u);
    if(switch_end&&switch_end[k])X64RA_MAP(switch_end[k]);
  }
  for(unsigned j=0;j<off->nblob_refs;j++)X64RA_MAP(off->blob_refs[j].site);
  for(unsigned j=0;j<off->nladdr_refs;j++)X64RA_MAP(off->laddr_refs[j].site);
  for(unsigned j=0;j<pool->refs;j++)X64RA_MAP(pool->site[j]);
  for(unsigned j=0;j<f->nasms;j++)X64RA_MAP(f->asms[j].emit_off);
  if(meta){
    for(unsigned j=0;j<meta->ncfi;j++)X64RA_MAP(meta->cfi[j].at);
    for(unsigned j=0;j<meta->ndbg;j++)X64RA_MAP(meta->dbg[j].at);
  }
#undef X64RA_MAP
  if(trace)fprintf(stderr,"ssa-branches branches=%u short=%u bytes_removed=%u rounds=%u\n",n,shorts,dropped,it);
done:free(v);return ok;
}
static inline int x64ra_finalize_branches_meta(AirFunction *f,AirOffsets *off,X64Stream *s,X64FpPool *pool,
    const X64PgoFixup *physical,unsigned nf,unsigned trace,X64MetaBuf *meta){
  return x64ra_finalize_branches_full(f,off,s,pool,physical,nf,trace,meta,NULL,UINT32_MAX);
}
static inline int x64ra_finalize_branches(AirFunction *f,AirOffsets *off,X64Stream *s,X64FpPool *pool,
    const X64PgoFixup *physical,unsigned nf,unsigned trace){
  return x64ra_finalize_branches_full(f,off,s,pool,physical,nf,trace,NULL,NULL,UINT32_MAX);
}
