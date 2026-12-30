/* GCC's mathematical overflow operation is signed, unbounded and does not
   apply the usual arithmetic conversions. To materialize its result we only
   need sign, low limbs, and whether any high bits exist above those limbs. */
static unsigned ov_nonzero(Fn *s,unsigned x){
  return wcmp(s,AIR_CC_NE,x,rawimm(s,0));
}
static unsigned ov_negative(Fn *s,unsigned x,CirType t){
  return uns(t)?rawimm(s,0):wcmp(s,AIR_CC_SLT,x,rawimm(s,0));
}
static unsigned ov_not(Fn *s,unsigned x){return wop(s,AIR_XOR,x,rawimm(s,1));}
static unsigned ov_neg(Fn *s,unsigned x){return wop(s,AIR_NEG,x,0);}
static unsigned ov_and(Fn *s,unsigned a,unsigned b){return wop(s,AIR_AND,a,b);}
static unsigned ov_or(Fn *s,unsigned a,unsigned b){return wop(s,AIR_OR,a,b);}
static unsigned ov_abslimit(Fn *s,unsigned neg,CirType t){
  if(uns(t))return rawimm(s,UINT64_MAX>>(64-t.bits));
  return wop(s,AIR_ADD,rawimm(s,UINT64_MAX>>(65-t.bits)),neg);
}
static unsigned ov_narrow(Fn *s,CirOverflow op,unsigned a,unsigned b,unsigned address,
                          CirType l,CirType r,CirType t){
  unsigned an=ov_negative(s,a,l),bn=ov_negative(s,b,r);
  unsigned ma=uns(l)?a:wsel(s,an,ov_neg(s,a),a),mb=uns(r)?b:wsel(s,bn,ov_neg(s,b),b);
  unsigned neg,mag,large;
  if(op==C_OV_MUL){
    mag=wop(s,AIR_MUL,ma,mb);
    large=ov_nonzero(s,wop(s,AIR_UMULHI,ma,mb));neg=wop(s,AIR_XOR,an,bn);
  }else{
    if(op==C_OV_SUB)bn=ov_not(s,bn);
    unsigned same=wcmp(s,AIR_CC_EQ,an,bn);
    unsigned sum=wop(s,AIR_ADD,ma,mb),smaller=wcmp(s,AIR_CC_ULT,ma,mb);
    unsigned dif_a=wop(s,AIR_SUB,mb,ma),dif_b=wop(s,AIR_SUB,ma,mb);
    unsigned dif=wsel(s,smaller,dif_a,dif_b);
    mag=wsel(s,same,sum,dif);
    neg=wsel(s,same,an,wsel(s,smaller,bn,an));
    large=ov_and(s,same,wcmp(s,AIR_CC_ULT,sum,ma));
  }
  neg=ov_and(s,neg,ov_or(s,large,ov_nonzero(s,mag))); /* signed-magnitude zero */
  unsigned out=wsel(s,neg,ov_neg(s,mag),mag);
  put(s,AIR_STORE,AIR_U64,address,normalize(s,out,t),(int)mem_width(s,t),0);
  unsigned exceeds=wcmp(s,AIR_CC_UGT,mag,ov_abslimit(s,neg,t));
  return ov_or(s,large,ov_or(s,exceeds,uns(t)?neg:rawimm(s,0)));
}
static WPair ov_pair(Fn *s,unsigned a,CirType type){
  if(awide(type))return wread(s,a);
  return (WPair){a,uns(type)?rawimm(s,0):wop(s,AIR_SAR,a,rawimm(s,63))};
}
static WPair ov_pair_mul(Fn *s,WPair a,WPair b,unsigned *large){
  unsigned x=wop(s,AIR_MUL,a.lo,b.hi), y=wop(s,AIR_MUL,a.hi,b.lo);
  unsigned low_hi=wop(s,AIR_UMULHI,a.lo,b.lo);
  unsigned half=wop(s,AIR_ADD,low_hi,x),high=wop(s,AIR_ADD,half,y);
  unsigned up_a=wop(s,AIR_UMULHI,a.lo,b.hi),up_b=wop(s,AIR_UMULHI,a.hi,b.lo);
  unsigned upper=ov_or(s,up_a,up_b);
  unsigned c_a=wcmp(s,AIR_CC_ULT,half,low_hi),c_b=wcmp(s,AIR_CC_ULT,high,half);
  unsigned carry=ov_or(s,c_a,c_b);
  unsigned nz_a=ov_nonzero(s,a.hi),nz_b=ov_nonzero(s,b.hi);
  unsigned both_hi=ov_and(s,nz_a,nz_b);
  unsigned nz_up=ov_nonzero(s,upper);
  *large=ov_or(s,both_hi,ov_or(s,nz_up,carry));
  return (WPair){wop(s,AIR_MUL,a.lo,b.lo),high};
}
static WPair ov_limit(Fn *s,unsigned neg,CirType t){
  if(t.bits<=64){unsigned lo=ov_abslimit(s,neg,t),hi=rawimm(s,0);return (WPair){lo,hi};}
  unsigned bits=t.bits-64-!uns(t);
  unsigned lo=rawimm(s,UINT64_MAX),hi=rawimm(s,bits?UINT64_MAX>>(64-bits):0);
  WPair limit={lo,hi};
  if(uns(t))return limit;
  WPair add={neg,rawimm(s,0)};return waddsub(s,false,limit,add);
}
static unsigned ov_wide(Fn *s,CirOverflow op,unsigned a,unsigned b,unsigned address,
                        CirType l,CirType r,CirType t){
  WPair x=ov_pair(s,a,l),y=ov_pair(s,b,r),mag;
  unsigned an=ov_negative(s,x.hi,l),bn=ov_negative(s,y.hi,r);
  WPair ma=uns(l)?x:wpsel(s,an,wneg(s,x),x),mb=uns(r)?y:wpsel(s,bn,wneg(s,y),y);
  unsigned neg,large;
  if(op==C_OV_MUL){
    mag=ov_pair_mul(s,ma,mb,&large);neg=wop(s,AIR_XOR,an,bn);
  }else{
    if(op==C_OV_SUB)bn=ov_not(s,bn);
    unsigned same=wcmp(s,AIR_CC_EQ,an,bn),smaller=wless(s,ma,mb,false);
    WPair sum=waddsub(s,false,ma,mb);
    WPair d_a=waddsub(s,true,mb,ma),d_b=waddsub(s,true,ma,mb);
    WPair dif=wpsel(s,smaller,d_a,d_b);
    mag=wpsel(s,same,sum,dif);
    neg=wsel(s,same,an,wsel(s,smaller,bn,an));
    large=ov_and(s,same,wless(s,sum,ma,false));
  }
  neg=ov_and(s,neg,ov_or(s,large,ov_nonzero(s,ov_or(s,mag.lo,mag.hi))));
  WPair out=wpsel(s,neg,wneg(s,mag),mag);
  if(awide(t))wwrite(s,address,wnorm(s,out,t));
  else put(s,AIR_STORE,AIR_U64,address,normalize(s,out.lo,t),(int)mem_width(s,t),0);
  unsigned exceeds=wless(s,ov_limit(s,neg,t),mag,false);
  return ov_or(s,large,ov_or(s,exceeds,uns(t)?neg:rawimm(s,0)));
}
static unsigned lower_overflow(Fn *s,const CirInst *i,unsigned a,unsigned b){
  CirType l=s->values[i->a].type,r=s->values[i->b].type,t=i->call->arg_types[0];
  if(!awide(l))a=widen_to_64(s,a,l);
  if(!awide(r))b=widen_to_64(s,b,r);
  unsigned dst=get(s,i->call->args[0]);
  CirOverflow op=(CirOverflow)i->subop;
  return awide(l)||awide(r)||awide(t)?ov_wide(s,op,a,b,dst,l,r,t):ov_narrow(s,op,a,b,dst,l,r,t);
}
