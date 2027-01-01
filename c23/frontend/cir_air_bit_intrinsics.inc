/* For the word operations not selected natively, standard-operation
   expansion avoids a nonbaseline POPCNT/LZCNT assumption,
   external C runtime calls, and pinning unrelated native registers. */
static unsigned bit_bin(Fn *s,AirOp op,unsigned a,uint64_t imm) {
  return put(s,op,AIR_U64,a,rawimm(s,imm),0,0);
}
static unsigned bit_word(Fn *s,FeBitOp op,unsigned x,CirType input) {
  unsigned n=input.bits;
  if(input.kind!=CIR_INT||!uns(input)||(n!=16&&n!=32&&n!=64)||(n==16&&op!=FE_BIT_BSWAP))
    fe_error(s->at,"CIR backend: unsupported bit intrinsic input");
  if(air_int_width(s->f.v[x].type)==32)x=put(s,AIR_ZEXT,AIR_U64,x,0,4,0);
#if AIR_CIR_ARITH_IDIOM_TRIAL
  /* The authoritative native popcount opcode has a feature-gated x64
   * emitter. Input is already word-width (u32 zero-extended above).
   * Other target/feature combinations retain the shared portable recipe. */
  if(op==FE_BIT_POPCOUNT && s->target==CIR_TARGET_X86_64 &&
     (s->f.target_features&AIR_FEATURE_X64_POPCNT))
    return put(s,AIR_WORD_BUILTIN,AIR_U64,x,0,air_word_builtin_mode(AIR_WORD_OP_POPCNT,8,0),0);
#endif
  if(op==FE_BIT_BSR32||op==FE_BIT_BSR64){
    if(s->target!=CIR_TARGET_X86_64)fe_error(s->at,"x86 BSR intrinsic is only supported on x86-64");
    bool wide=op==FE_BIT_BSR64;
    if(n!=(wide?64:32))fe_error(s->at,"CIR backend: mismatched x86 reverse-scan width");
    return put(s,AIR_WORD_BUILTIN,AIR_U64,x,0,air_word_builtin_mode(AIR_WORD_OP_BSR,n/8,0),0);
  }
  if(op==FE_BIT_BSWAP){
    unsigned result;
    if(!air_lower_word_bswap(s,cir_emit_scalar,n,x,&result))
      fe_error(s->at,"CIR backend: unsupported byte-swap width");
    return result;
  }
  unsigned ffs_nonzero=0;
  if(op==FE_BIT_FFS)ffs_nonzero=put(s,AIR_ICMP,AIR_U64,x,rawimm(s,0),AIR_CC_NE,0);
  if(op==FE_BIT_CLRSB){
    unsigned sign=bit_bin(s,AIR_SHR,x,n-1);
    x=put(s,AIR_XOR,AIR_U64,x,put(s,AIR_NEG,AIR_U64,sign,0,0,0),0,0);
    if(n==32)x=bit_bin(s,AIR_AND,x,UINT32_MAX);
  }
  AirWordCount count=op==FE_BIT_CLZ||op==FE_BIT_CLRSB?AIR_WORD_LEADING_ZEROS:
                     op==FE_BIT_CTZ||op==FE_BIT_FFS?AIR_WORD_TRAILING_ZEROS:
                     op==FE_BIT_PARITY?AIR_WORD_PARITY:AIR_WORD_POPCOUNT;
  /* Baseline x86-64 scans have explicit repair for leading/trailing zero.
     FFS uses that same scan, keeping its nonzero predicate so FFS(0)==0.
     Other targets and pop/parity keep portable expansion. */
  AirWordCapabilities caps=((op==FE_BIT_CTZ||op==FE_BIT_FFS||count==AIR_WORD_LEADING_ZEROS)&&
                            s->target==CIR_TARGET_X86_64)?AIR_WORD_BASELINE_X64:AIR_WORD_PORTABLE;
  if(!air_lower_word_count(s,cir_emit_scalar,count,caps,n,x,&x))
    fe_error(s->at,"CIR backend: unsupported bit count width");
  if(op==FE_BIT_CLRSB)return bit_bin(s,AIR_SUB,x,1);
  if(op==FE_BIT_FFS)return put(s,AIR_MUL,AIR_U64,bit_bin(s,AIR_ADD,x,1),ffs_nonzero,0,0);
  return x;
}
