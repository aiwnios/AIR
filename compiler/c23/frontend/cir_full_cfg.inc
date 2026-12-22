/* Included by cir_full_artifact.c: wire tags/record shapes for v1 stay put.
 * v2 validation never assumes numerical or physical order is dominance. */
typedef struct { unsigned block,index; } Site;
typedef struct { uint64_t bits[(N_BLOCK+63)/64]; } CFGSet;
static void insert(CFGSet *s,unsigned b){s->bits[b/64]|=UINT64_C(1)<<(b%64);}
static bool contains(CFGSet s,unsigned b){return (s.bits[b/64]>>(b%64))&1;}
static void intersect(CFGSet *s,CFGSet t){
  for(size_t j=0;j<sizeof s->bits/sizeof *s->bits;j++)s->bits[j]&=t.bits[j];
}
static bool available(const Site *def,const CFGSet *dom,unsigned use_block,unsigned use_index,CirId v){
  if(!v)return true;
  return def[v].block&&(def[v].block==use_block?def[v].index<use_index:
    contains(dom[use_block-1],def[v].block-1));
}
static void validate_cfg(IO *s,const CirFn *f){
  Site *defs=calloc(f->next_id,sizeof *defs);CirType *types=calloc(f->next_id,sizeof *types);
  if(!defs||!types){bad(s,"cannot allocate full CIR CFG validation tables");goto done;}
  unsigned queue[N_BLOCK]={1};
  bool live[N_BLOCK]={true};
  unsigned pred[N_BLOCK]={0},from[2*N_BLOCK+1],next_edge[2*N_BLOCK+1];
  CFGSet dom[N_BLOCK]={0},all={0};
  size_t used=1;unsigned edges=0;
  for(size_t k=0;k<used;k++){
    unsigned b=queue[k];const CirBlock *blk=&f->blocks[b-1];const CirInst *i=&blk->inst[blk->len-1];
    if(edge(i->op)){
      unsigned dst[2]={i->yes,i->no};
      for(unsigned j=0;j<(i->op==CIR_BRANCH?2u:1u);j++){
        unsigned d=dst[j]-1;++edges;
        from[edges]=b-1;next_edge[edges]=pred[d];pred[d]=edges;
        if(!live[d]){live[d]=true;queue[used++]=dst[j];}
      }
    }
    insert(&all,b-1);
  }
  for(size_t b=0;b<f->len;b++){
    const CirBlock *blk=&f->blocks[b];
    if(!live[b]&&(blk->len!=1||blk->inst[0].op!=CIR_UNREACHABLE)){
      bad(s,"dead full CIR block contains instructions");goto done;
    }
    for(size_t k=0;k<blk->len;k++){
      const CirInst *i=&blk->inst[k];
      if(i->op==CIR_PARAM&&b){bad(s,"full CIR parameter outside entry");goto done;}
      if(i->id){
        if(defs[i->id].block){bad(s,"duplicate full CIR value definition");goto done;}
        defs[i->id]=(Site){(unsigned)b+1,(unsigned)k};types[i->id]=i->type;
      }
    }
  }
  insert(&dom[0],0);
  for(size_t k=1;k<used;k++)dom[queue[k]-1]=all;
  /* Each pass monotonically removes bits. Put a fixed upper bound on
   * adversarial CFG work in addition to the size bounds on each function. */
  bool changed=true;
  for(size_t pass=0;changed&&pass<used;pass++){
    changed=false;
    for(size_t k=1;k<used;k++){
      unsigned b=queue[k]-1;CFGSet next=all;
      for(unsigned e=pred[b];e;e=next_edge[e])intersect(&next,dom[from[e]]);
      insert(&next,b);
      if(memcmp(&next,&dom[b],sizeof next)){dom[b]=next;changed=true;}
    }
  }
  if(changed){bad(s,"full CIR CFG dominance work limit");goto done;}
  for(size_t k=0;k<used&&!s->error;k++){
    unsigned b=queue[k];const CirBlock *blk=&f->blocks[b-1];
    for(size_t j=0;j<blk->len&&!s->error;j++){
      const CirInst *i=&blk->inst[j];bool valid=available(defs,dom,b,(unsigned)j,i->a)&&
        available(defs,dom,b,(unsigned)j,i->b);
      for(size_t n=0;valid&&n<cir_nargs(i);n++)valid=available(defs,dom,b,(unsigned)j,cir_arg(i,n));
      if(!valid){bad(s,"full CIR operand does not dominate its use");goto done;}
      operands(s,i,f,types);
    }
  }
done:
  free(defs);free(types);
}
static void function_cfg(IO *s,CirFn *f){
  f->next_id=(unsigned)number(s,f->next_id,N_OP+1,"next value ID");
  f->len=number(s,f->len,N_BLOCK,"block count");
  if(!f->len||!f->next_id){bad(s,"empty full CIR CFG");return;}
  if(!s->writing){f->cap=f->len;f->blocks=take(s,f->len,sizeof *f->blocks);}
  size_t total=0,frame=0;
  for(size_t b=0;b<f->len&&!s->error;b++){
    CirBlock *blk=f->blocks+b;size_t len=number(s,blk->len,N_OP-total,"block instruction count");
    if(!len){bad(s,"empty full CIR CFG block");return;}
    total+=len;
    if(!s->writing){blk->len=blk->cap=len;blk->inst=take(s,len,sizeof *blk->inst);}
    for(size_t k=0;k<len&&!s->error;k++){
      CirInst i=insn(s,s->writing?blk->inst[k]:(CirInst){0},f,NULL,NULL,k+1==len);
      if(s->error)break;
      if(i.op==CIR_LOCAL){frame+=(size_t)i.imm+16;if(frame>1024*1024)bad(s,"full CIR local frame exceeds profile");}
      if(!s->writing)blk->inst[k]=i;
    }
  }
  if(!s->error)validate_cfg(s,f);
}
