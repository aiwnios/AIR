/* Native A/B only. Unlike relaxing mem2reg's must-def rule, this removes
   the actual dead use before promotion. Source block numbers never change.
   Requires ordinary direct C control flow. Every opaque/indirect entry
   and operand representation must be known, including in the dead blocks. */
static bool cir_scrub_push(CirId dst,size_t n,unsigned char *reach,CirId *todo,size_t *top){
  if(!dst||dst>n)return false;
  if(!reach[dst]){reach[dst]=1;todo[(*top)++]=dst;}
  return true;
}
static unsigned cir_scrub_unreachable(CirFn *fn){
  if(!fn||fn->len<2||fn->len>4096||!fn->next_id||fn->next_id>16384||
     fn->gnu_setjmp||fn->has_musttail||fn->has_alloca)return 0;
  size_t n=fn->len;
  for(size_t b=0;b<n;b++){
    CirBlock *bb=&fn->blocks[b];if(!bb->len)return 0;
    for(size_t j=0;j<bb->len;j++){
      CirInst *i=&bb->inst[j];
      if(!(i->op<=CIR_UNREACHABLE||i->op==CIR_SWITCH||i->op==CIR_SOURCE_UNREACHABLE||
           i->op==CIR_SELECT||i->op==CIR_OVERFLOW))return 0;
      if(i->op==CIR_CALL&&(cir_returns_twice(i)||(i->call_flags&CIR_CALL_MUSTTAIL)))return 0;
    }
  }
  unsigned char *reach=calloc(n+1,1),*discard=calloc(fn->next_id,1);
  CirId *todo=malloc(n*sizeof(*todo));unsigned count=0;
  if(!reach||!discard||!todo)goto done;
  size_t top=1,seen=0;todo[0]=1;reach[1]=1;
  while(top){
    CirBlock *b=&fn->blocks[todo[--top]-1];const CirInst *i=&b->inst[b->len-1];++seen;
    switch(i->op){
    case CIR_BRANCH:if(!cir_scrub_push(i->no,n,reach,todo,&top))goto done;
      /* fall through */
    case CIR_JUMP:if(!cir_scrub_push(i->yes,n,reach,todo,&top))goto done;break;
    case CIR_SWITCH:
      if(!i->dispatch||(!i->dispatch->cases&&i->dispatch->count)||
         !cir_scrub_push(i->dispatch->fallback,n,reach,todo,&top))goto done;
      for(size_t j=0;j<i->dispatch->count;j++)
        if(!cir_scrub_push(i->dispatch->cases[j].target,n,reach,todo,&top))goto done;
      break;
    case CIR_RETURN:case CIR_UNREACHABLE:case CIR_SOURCE_UNREACHABLE:break;
    default:goto done;
    }
  }
  if(seen==n)goto done;
  for(size_t b=0;b<n;b++)if(!reach[b+1]){
    CirBlock *bb=&fn->blocks[b];for(size_t j=0;j<bb->len;j++){
      const CirInst *i=&bb->inst[j];if(i->id)discard[i->id]=1;
    }
  }
  /* Layout-based lowering still visits every block. Do not remove any
     definition that a surviving operand or source metadata refers to. */
  for(size_t j=0;j<fn->ninline_homes;j++)if(discard[fn->inline_homes[j]])goto done;
  for(size_t b=0;b<n;b++)if(reach[b+1]){
    CirBlock *bb=&fn->blocks[b];for(size_t j=0;j<bb->len;j++){
      const CirInst *i=&bb->inst[j];
      if(discard[i->a]||discard[i->b]||(i->op==CIR_SELECT&&discard[i->yes]))goto done;
      for(size_t k=0;k<cir_nargs(i);k++)if(discard[cir_arg(i,k)])goto done;
    }
  }
  for(size_t b=1;b<n;b++)if(!reach[b+1]){
    CirBlock *bb=&fn->blocks[b];const CirInst *t=&bb->inst[bb->len-1];
    if(bb->len==1&&(t->op==CIR_UNREACHABLE||t->op==CIR_SOURCE_UNREACHABLE))continue;
    bb->inst[0]=(CirInst){.op=CIR_UNREACHABLE,.loc=t->loc};bb->len=1;++count;
  }
done:
  free(todo);free(discard);free(reach);return count;
}
