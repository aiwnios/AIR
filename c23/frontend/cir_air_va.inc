/* Native SysV variadic traversal. GP/SSE registers are independent banks;
   if either cannot hold the complete argument, neither cursor advances. */
static unsigned va_pick(Fn *s,unsigned yes,unsigned a,unsigned b) {
  unsigned i=put(s,AIR_SELECT,AIR_U64,yes,a,0,0);
  s->f.v[i].c=b;return i;
}
static unsigned va_load(Fn *s,unsigned p,unsigned bytes) {
  return put(s,AIR_LOAD,AIR_U64,p,0,(int)bytes,0);
}
static void va_store(Fn *s,unsigned p,unsigned value,unsigned bytes) {
  put(s,AIR_STORE,AIR_U64,p,value,(int)bytes,0);
}
static unsigned va_regabi(CirType t) {
  unsigned a=reg_abi(t);
  if(a==CIR_ABI_X87||air_x64_vec_abi_bytes(a)>16||bymemory(t))return 0;
  if(a)return a;
  if(t.kind==CIR_FLOAT)return t.bits<=64?AIR_ABI_SSE:0;
  if(t.kind==CIR_INT||t.kind==CIR_PTR)return AIR_ABI_INTEGER;
  return 0;
}
static unsigned va_arg_address(Fn *s,unsigned cursor,CirType t) {
  if(!t.size)return frame(s,1,t.align);
  if(air_x64_vec_abi_bytes(t.abi))t.align=air_x64_vec_abi_bytes(t.abi);
  if(!air_sysv_stack_arg_valid((AirStackArg){.size=t.size,.align=t.align}) ||
     (t.align>16 && (s->target!=CIR_TARGET_X86_64 || s->llvm_module)))
    fe_error(s->at,"unsupported size or alignment for SysV va_arg");
  unsigned abi=va_regabi(t),ngp=0;
  bool whole_xmm=abi==AIR_ABI_SSE128;
  unsigned nsse=whole_xmm;
  for(unsigned cls=whole_xmm?0:abi;cls;cls>>=2){
    ngp+=(cls&3)==AIR_ABI_INTEGER;nsse+=(cls&3)==AIR_ABI_SSE;
  }
  unsigned stack_slot=byte_offset(s,cursor,8), old_stack=va_load(s,stack_slot,8), stack=old_stack;
  unsigned align=whole_xmm?16:t.align>8?t.align:8;
  if(align>8){
    unsigned add=rawimm(s,align-1);
    unsigned top=put(s,AIR_ADD,AIR_U64,stack,add,0,0);
    unsigned mask=rawimm(s,~(uint64_t)(align-1));
    stack=put(s,AIR_AND,AIR_U64,top,mask,0,0);
  }
  unsigned next=byte_offset(s,stack,(t.size+7)&~7u);
  if(!abi){va_store(s,stack_slot,next,8);return stack;}
  unsigned gp=0,sse=0,fit=0;
  unsigned sse_slot=byte_offset(s,cursor,4);
  if(ngp){
    gp=va_load(s,cursor,4);
    unsigned cap=rawimm(s,48-8*ngp);
    fit=put(s,AIR_ICMP,AIR_U64,gp,cap,AIR_CC_ULE,0);
  }
  if(nsse){
    sse=va_load(s,sse_slot,4);
    unsigned cap=rawimm(s,176-16*nsse);
    unsigned f=put(s,AIR_ICMP,AIR_U64,sse,cap,AIR_CC_ULE,0);
    fit=ngp?put(s,AIR_AND,AIR_U64,fit,f,0,0):f;
  }
  unsigned pick=va_pick(s,fit,old_stack,next);va_store(s,stack_slot,pick,8);
  if(ngp){unsigned advanced=byte_offset(s,gp,8*ngp);
    unsigned upd=va_pick(s,fit,advanced,gp);va_store(s,cursor,upd,4);}
  if(nsse){unsigned advanced=byte_offset(s,sse,16*nsse);
    unsigned upd=va_pick(s,fit,advanced,sse);va_store(s,sse_slot,upd,4);}
  unsigned registers=byte_offset(s,cursor,16);registers=va_load(s,registers,8);
  if(whole_xmm||!(abi>>2)){
    unsigned offset=(abi&3)==AIR_ABI_INTEGER?gp:sse;
    unsigned addr=put(s,AIR_ADD,AIR_U64,registers,offset,0,0);
    return va_pick(s,fit,addr,stack);
  }
  unsigned home=frame(s,16,8),i_gp=0,i_sse=0;
  for(unsigned i=0;abi;abi>>=2,i++){
    unsigned cls=abi&3;
    if(!cls)continue;
    unsigned pos=cls==AIR_ABI_INTEGER?byte_offset(s,gp,8*i_gp++):byte_offset(s,sse,16*i_sse++);
    unsigned from_regs=put(s,AIR_ADD,AIR_U64,registers,pos,0,0);
    unsigned from_stack=byte_offset(s,stack,i*8);
    unsigned chosen=va_pick(s,fit,from_regs,from_stack);
    /* The select is on the address, so the exhausted register bank is
       never touched and trailing partial eightbytes are not over-read. */
    unsigned word=read_abi_word(s,chosen,0,t.size-i*8,AIR_ABI_INTEGER);
    unsigned part=byte_offset(s,home,i*8);
    va_store(s,part,word,8);
  }
  return home;
}
