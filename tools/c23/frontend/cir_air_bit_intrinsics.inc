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
  /* cir_emit_air targets x86-64 SysV. The native operation also keeps our
     original count-for-zero behavior, including the 32-bit spelling. */
  if(op==FE_BIT_CTZ)return put(s,AIR_X64_CTZ,AIR_U64,x,0,(int)n/8,0);
  if(op==FE_BIT_BSR32||op==FE_BIT_BSR64){
    bool wide=op==FE_BIT_BSR64;
    if(n!=(wide?64:32))fe_error(s->at,"CIR backend: mismatched x86 reverse-scan width");
    return put(s,wide?AIR_X64_BSR64:AIR_X64_BSR32,AIR_U64,x,0,0,0);
  }
  if(op==FE_BIT_BSWAP){
    /* Swap adjacent byte groups, then adjacent 16- and 32-bit groups. */
    const uint64_t masks[]={UINT64_C(0x00ff00ff00ff00ff),UINT64_C(0x0000ffff0000ffff),UINT64_C(0x00000000ffffffff)};
    for(unsigned shift=8,i=0;shift<n;shift*=2,i++){
      unsigned lo=bit_bin(s,AIR_AND,x,masks[i]);
      unsigned hi=bit_bin(s,AIR_AND,bit_bin(s,AIR_SHR,x,shift),masks[i]);
      x=put(s,AIR_OR,AIR_U64,bit_bin(s,AIR_SHL,lo,shift),hi,0,0);
    }
    return x;
  }
  unsigned ffs_nonzero=0;
  if(op==FE_BIT_FFS)ffs_nonzero=put(s,AIR_ICMP,AIR_U64,x,rawimm(s,0),AIR_CC_NE,0);
  if(op==FE_BIT_CLRSB){
    unsigned sign=bit_bin(s,AIR_SHR,x,n-1);
    x=put(s,AIR_XOR,AIR_U64,x,put(s,AIR_NEG,AIR_U64,sign,0,0,0),0,0);
    if(n==32)x=bit_bin(s,AIR_AND,x,UINT32_MAX);
  }
  if(op==FE_BIT_CLZ||op==FE_BIT_CLRSB){
    /* After propagating the top set bit downward, only leading zeroes
       remain. Complement and count within the original type width. */
    for(unsigned shift=1;shift<n;shift*=2)
      x=put(s,AIR_OR,AIR_U64,x,bit_bin(s,AIR_SHR,x,shift),0,0);
    x=put(s,AIR_BNOT,AIR_U64,x,0,0,0);
  }else if(op==FE_BIT_FFS){
    /* Only bits below the bottom set bit survive ~(x | -x). */
    unsigned neg=put(s,AIR_NEG,AIR_U64,x,0,0,0);
    x=put(s,AIR_BNOT,AIR_U64,put(s,AIR_OR,AIR_U64,x,neg,0,0),0,0,0);
  }
  if(n==32)x=bit_bin(s,AIR_AND,x,UINT32_MAX);
  /* Build per-pair, per-nibble, then per-byte counts; multiply by a
     repeated byte of 1 to sum every byte count into the high byte. */
  unsigned hi=bit_bin(s,AIR_AND,bit_bin(s,AIR_SHR,x,1),UINT64_C(0x5555555555555555));
  x=put(s,AIR_SUB,AIR_U64,x,hi,0,0);
  hi=bit_bin(s,AIR_AND,bit_bin(s,AIR_SHR,x,2),UINT64_C(0x3333333333333333));
  x=put(s,AIR_ADD,AIR_U64,bit_bin(s,AIR_AND,x,UINT64_C(0x3333333333333333)),hi,0,0);
  x=put(s,AIR_ADD,AIR_U64,x,bit_bin(s,AIR_SHR,x,4),0,0);
  x=bit_bin(s,AIR_AND,x,UINT64_C(0x0f0f0f0f0f0f0f0f));
  x=bit_bin(s,AIR_SHR,bit_bin(s,AIR_MUL,x,UINT64_C(0x0101010101010101)),56);
  if(op==FE_BIT_PARITY)return bit_bin(s,AIR_AND,x,1);
  if(op==FE_BIT_CLRSB)return bit_bin(s,AIR_SUB,x,1);
  if(op==FE_BIT_FFS)return put(s,AIR_MUL,AIR_U64,bit_bin(s,AIR_ADD,x,1),ffs_nonzero,0,0);
  return x;
}
