/* C23 atomics strengthen legal C memory orders to seq_cst. AMD64 provides
   aligned non-tearing loads, and XCHG/locked RMW operations serialize stores.
   Use an AIR opaque instruction for loads/exchange/fences, preserving the
   compiler barriers and avoiding unintended read-modify-write on const data. */
static void apin(Fn *s,unsigned r){
  for(int j=0;j<s->f.npins;j++)if((unsigned)s->f.pin_regs[j]==r)return;
  s->f.pin_regs[s->f.npins++]=(int)r;
}
static void araw(Fn *s,const uint8_t *bytes,unsigned n){
  AirFunction *f=&s->f;unsigned j=f->nasms;
  f->asms=more(f->asms,&f->asmcap,j+1,sizeof *f->asms);
  f->asms[j]=(AirRawAsm){.bytes=bytes,.len=n};f->nasms++;
  put(s,AIR_RAW_ASM,AIR_U64,0,0,(int)j,0);
}
static unsigned asize(Fn *s,CirType t,bool fp_ok){
  bool floating=fp_ok&&t.kind==CIR_FLOAT&&(t.bits==32||t.bits==64);
  if(t.align<t.size || (t.kind!=CIR_INT&&t.kind!=CIR_PTR&&!floating) ||
     (t.kind==CIR_INT&&!(t.flags&CIR_BOOL)&&t.bits!=t.size*8))
    fe_error(s->at,"unsupported scalar atomic size, type or alignment");
  return mem_width(s,t);
}
static unsigned aload(Fn *s,CirType t,unsigned address){
  static const uint8_t ops[4][4]={{0x45,0x0f,0xb6,0x12},{0x45,0x0f,0xb7,0x12},{0x45,0x8b,0x12},{0x4d,0x8b,0x12}};
  unsigned n=asize(s,t,true),k=n==1?0:n==2?1:n==4?2:3;
  apin(s,10);
  put(s,AIR_PIN_SET,AIR_U64,address,0,10,0);
  araw(s,ops[k],n<=2?4:3);
  unsigned old=put(s,AIR_PIN_GET,AIR_U64,0,0,10,0);
  return fp(t)?put(s,AIR_BITCAST_I2F,word(s,t),old,0,0,0):normalize(s,old,t);
}
static unsigned axchg(Fn *s,CirType t,unsigned address,unsigned value){
  /* xchg %r11{b,w,d},(%r10) is implicitly locked, without a LOCK prefix. */
  static const uint8_t ops[4][4]={{0x45,0x86,0x1a},{0x66,0x45,0x87,0x1a},{0x45,0x87,0x1a},{0x4d,0x87,0x1a}};
  unsigned n=asize(s,t,true),k=n==1?0:n==2?1:n==4?2:3;
  apin(s,10);apin(s,11);
  put(s,AIR_PIN_SET,AIR_U64,address,0,10,0);
  if(fp(t))value=put(s,AIR_BITCAST_F2I,AIR_U64,value,0,0,0);
  put(s,AIR_PIN_SET,AIR_U64,value,0,11,0);
  araw(s,ops[k],n==2?4:3);
  unsigned old=put(s,AIR_PIN_GET,AIR_U64,0,0,11,0);
  return fp(t)?put(s,AIR_BITCAST_I2F,word(s,t),old,0,0,0):normalize(s,old,t);
}
static unsigned lower_atomic(Fn *s,const CirInst *i,unsigned a,unsigned b){
  if(i->imm==C_ATOMIC_THREAD_FENCE || i->imm==C_ATOMIC_SIGNAL_FENCE){
    static const uint8_t mfence[]={0x0f,0xae,0xf0},barrier[]={0x90};
    if(i->imm==C_ATOMIC_THREAD_FENCE)araw(s,mfence,sizeof mfence);
    else araw(s,barrier,sizeof barrier); /* optimizer barrier only */
    return 0;
  }
  if(i->imm==C_ATOMIC_LOAD)return aload(s,i->type,a);
  if(i->imm==C_ATOMIC_EXCHANGE)return axchg(s,i->type,a,b);
  unsigned width=asize(s,i->type,false);
  if(i->imm==C_ATOMIC_COMPARE){
    unsigned desired=get(s,(CirId)i->hi);
    unsigned old=put(s,AIR_ATOMIC_CAS,AIR_U64,a,b,(int)width,0);
    s->f.v[old].c=desired;
    return normalize(s,old,i->type);
  }
  int op=(int)i->imm-C_ATOMIC_ADD;
  if(op<0||op>4)fe_error(s->at,"unknown CIR atomic RMW operation");
  int aux=(int)width | (op<<4) | (!uns(i->type)?256:0);
  return normalize(s,put(s,AIR_ATOMIC_RMW,AIR_U64,a,b,aux,0),i->type);
}
