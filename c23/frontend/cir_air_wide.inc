/* CIR integers wider than one machine word. A CIR value is immutable: its
   AIR representation is the address of an independent, normalized pair of
   little-endian 64-bit limbs, never a pointer into the user's object. */
typedef struct {unsigned lo,hi;} WPair;
static bool awide(CirType t){return t.kind==CIR_INT&&t.bits>64&&t.bits<=128;}
static bool llvm_i128_type(CirType t){return t.kind==CIR_INT&&t.bits==128&&t.size==16&&t.align==16&&!t.abi&&!(t.flags&~CIR_UNSIGNED);}
static unsigned wop(Fn *s,AirOp op,unsigned a,unsigned b){return put(s,op,AIR_U64,a,b,0,0);}
static unsigned wcmp(Fn *s,AirCc cc,unsigned a,unsigned b){return put(s,AIR_ICMP,AIR_U64,a,b,cc,0);}
static unsigned wsel(Fn *s,unsigned cond,unsigned x,unsigned y){
  unsigned v=put(s,AIR_SELECT,AIR_U64,cond,x,0,0);s->f.v[v].c=y;return v;
}
static WPair wpsel(Fn *s,unsigned cond,WPair a,WPair b){
  unsigned lo=wsel(s,cond,a.lo,b.lo),hi=wsel(s,cond,a.hi,b.hi);
  return (WPair){lo,hi};
}
static WPair wread(Fn *s,unsigned ptr){
  unsigned hi=wop(s,AIR_ADD,ptr,rawimm(s,8));
  unsigned lo_v=put(s,AIR_LOAD,AIR_U64,ptr,0,8,0),hi_v=put(s,AIR_LOAD,AIR_U64,hi,0,8,0);
  return (WPair){lo_v,hi_v};
}
static WPair wnorm(Fn *s,WPair pair,CirType t){
  unsigned bits=t.bits-64;
  if(bits<64){
    if(uns(t))pair.hi=wop(s,AIR_AND,pair.hi,rawimm(s,(UINT64_C(1)<<bits)-1));
    else{unsigned k=rawimm(s,64-bits);pair.hi=wop(s,AIR_SAR,wop(s,AIR_SHL,pair.hi,k),k);}
  }
  return pair;
}
static void wwrite(Fn *s,unsigned ptr,WPair pair){
  put(s,AIR_STORE,AIR_U64,ptr,pair.lo,8,0);
  put(s,AIR_STORE,AIR_U64,wop(s,AIR_ADD,ptr,rawimm(s,8)),pair.hi,8,0);
}
static unsigned whome(Fn *s,WPair pair,CirType t){
  unsigned addr=frame(s,16,16);wwrite(s,addr,wnorm(s,pair,t));return addr;
}
static unsigned wtruth(Fn *s,unsigned addr){
  WPair p=wread(s,addr);return wop(s,AIR_OR,p.lo,p.hi);
}
static WPair wbit(Fn *s,AirOp op,WPair x,WPair y){
  unsigned lo=wop(s,op,x.lo,y.lo),hi=wop(s,op,x.hi,y.hi);
  return (WPair){lo,hi};
}
static WPair waddsub(Fn *s,bool sub,WPair x,WPair y){
  AirOp op=sub?AIR_SUB:AIR_ADD;unsigned lo=wop(s,op,x.lo,y.lo);
  unsigned carry=sub?wcmp(s,AIR_CC_ULT,x.lo,y.lo):wcmp(s,AIR_CC_ULT,lo,x.lo);
  return (WPair){lo,wop(s,op,wop(s,op,x.hi,y.hi),carry)};
}
static WPair wneg(Fn *s,WPair x){
  unsigned z=rawimm(s,0);return waddsub(s,true,(WPair){z,z},x);
}
static unsigned wless(Fn *s,WPair x,WPair y,bool sign){
  unsigned h=wcmp(s,sign?AIR_CC_SLT:AIR_CC_ULT,x.hi,y.hi),eq=wcmp(s,AIR_CC_EQ,x.hi,y.hi);
  return wop(s,AIR_OR,h,wop(s,AIR_AND,eq,wcmp(s,AIR_CC_ULT,x.lo,y.lo)));
}
static WPair wshift(Fn *s,WPair x,unsigned count,bool right,bool sign){
  unsigned z=rawimm(s,0),sixty4=rawimm(s,64),k=wop(s,AIR_AND,count,rawimm(s,63));
  unsigned inv=wop(s,AIR_SUB,sixty4,k),nz=wcmp(s,AIR_CC_NE,k,z),large=wcmp(s,AIR_CC_UGE,count,sixty4);
  if(!right){
    unsigned cross=wsel(s,nz,wop(s,AIR_SHR,x.lo,inv),z),lo=wop(s,AIR_SHL,x.lo,k);
    unsigned rlo=wsel(s,large,z,lo);
    unsigned hi_sh=wop(s,AIR_SHL,x.hi,k),hi_or=wop(s,AIR_OR,hi_sh,cross);
    unsigned rhi=wsel(s,large,lo,hi_or);
    return (WPair){rlo,rhi};
  }
  AirOp shift=sign?AIR_SAR:AIR_SHR;
  unsigned fill=sign?wop(s,AIR_SAR,x.hi,rawimm(s,63)):z,hi=wop(s,shift,x.hi,k);
  unsigned cross=wsel(s,nz,wop(s,AIR_SHL,x.hi,inv),z),lo=wop(s,AIR_OR,wop(s,AIR_SHR,x.lo,k),cross);
  unsigned rlo=wsel(s,large,hi,lo),rhi=wsel(s,large,fill,hi);
  return (WPair){rlo,rhi};
}
/* IEEE binary32/64 conversions, done in limbs to avoid double rounding.
   In particular, converting the upper and lower words separately through
   f64 before adding can lose a sticky bit and round a tie the wrong way. */
static unsigned wtop(Fn *s,unsigned value){
  unsigned n=rawimm(s,0),zero=rawimm(s,0);
  for(unsigned k=32;k;k>>=1){
    unsigned step=rawimm(s,k),hi=wop(s,AIR_SHR,value,step);
    unsigned has=wcmp(s,AIR_CC_NE,hi,zero);
    n=wop(s,AIR_ADD,n,wsel(s,has,step,zero));value=wsel(s,has,hi,value);
  }
  return n; /* highest index; zero maps to zero */
}
static unsigned wtofp(Fn *s,WPair value,CirType source,CirType target){
  if(target.bits!=32&&target.bits!=64)fe_error(s->at,"wide integer conversion to non-IEEE scalar");
  unsigned fraction=target.bits==32?23:52,bias=target.bits==32?127:1023;
  unsigned z=rawimm(s,0),one=rawimm(s,1),fb=rawimm(s,fraction);
  unsigned negative=uns(source)?z:wcmp(s,AIR_CC_SLT,value.hi,z);
  if(!uns(source))value=wpsel(s,negative,wneg(s,value),value);
  unsigned hi_nonzero=wcmp(s,AIR_CC_NE,value.hi,z);
  unsigned top_a=wtop(s,wsel(s,hi_nonzero,value.hi,value.lo));
  unsigned top_b=wsel(s,hi_nonzero,rawimm(s,64),z);
  unsigned top=wop(s,AIR_ADD,top_a,top_b);
  unsigned cut=wcmp(s,AIR_CC_UGT,top,fb);
  unsigned delta=wsel(s,cut,wop(s,AIR_SUB,top,fb),z);
  unsigned sig=wshift(s,value,delta,true,false).lo;
  WPair kept=wshift(s,(WPair){sig,z},delta,false,false);
  WPair rest=waddsub(s,true,value,kept);
  WPair halfway=wshift(s,(WPair){one,z},wsel(s,cut,wop(s,AIR_SUB,delta,one),z),false,false);
  WPair dif=wbit(s,AIR_XOR,rest,halfway);
  unsigned tie=wcmp(s,AIR_CC_EQ,wop(s,AIR_OR,dif.lo,dif.hi),z);
  unsigned round_a=wless(s,halfway,rest,false);
  unsigned round_b=wop(s,AIR_AND,tie,wop(s,AIR_AND,sig,one));
  unsigned round=wop(s,AIR_OR,round_a,round_b);
  round=wop(s,AIR_AND,round,cut);
  unsigned rounded=wop(s,AIR_ADD,sig,round);
  unsigned overflow=wcmp(s,AIR_CC_EQ,rounded,rawimm(s,UINT64_C(1)<<(fraction+1)));
  unsigned small_sh=wop(s,AIR_SUB,fb,top),small_m=rawimm(s,63);
  unsigned small=wop(s,AIR_SHL,sig,wop(s,AIR_AND,small_sh,small_m));
  unsigned mantissa=wsel(s,cut,wsel(s,overflow,wop(s,AIR_SHR,rounded,one),rounded),small);
  mantissa=wop(s,AIR_AND,mantissa,rawimm(s,(UINT64_C(1)<<fraction)-1));
  unsigned exp_a=wop(s,AIR_ADD,top,overflow),exp_b=rawimm(s,bias);
  unsigned exponent=wop(s,AIR_SHL,wop(s,AIR_ADD,exp_a,exp_b),fb);
  unsigned bits=wop(s,AIR_OR,exponent,mantissa);
  bits=wsel(s,wcmp(s,AIR_CC_EQ,wop(s,AIR_OR,value.lo,value.hi),z),z,bits);
  bits=wop(s,AIR_OR,bits,wop(s,AIR_SHL,negative,rawimm(s,target.bits-1)));
  return put(s,AIR_BITCAST_I2F,word(s,target),bits,0,0,0);
}
static WPair wfromfp(Fn *s,unsigned f,CirType source){
  if(source.bits!=32&&source.bits!=64)fe_error(s->at,"non-IEEE scalar conversion to wide integer");
  unsigned fraction=source.bits==32?23:52,bias=source.bits==32?127:1023;
  unsigned z=rawimm(s,0),fb=rawimm(s,fraction),em=rawimm(s,2*bias+1);
  unsigned bits=put(s,AIR_BITCAST_F2I,AIR_U64,f,0,0,0);
  unsigned exponent=wop(s,AIR_AND,wop(s,AIR_SHR,bits,fb),em);
  unsigned ge_b=wcmp(s,AIR_CC_UGE,exponent,rawimm(s,bias));
  unsigned lt_b=wcmp(s,AIR_CC_ULT,exponent,rawimm(s,bias+128));
  unsigned valid_exp=wop(s,AIR_AND,ge_b,lt_b);
  unsigned pos=wop(s,AIR_SUB,exponent,rawimm(s,bias));
  unsigned sig_m=wop(s,AIR_AND,bits,rawimm(s,(UINT64_C(1)<<fraction)-1));
  unsigned sig_hi=rawimm(s,UINT64_C(1)<<fraction);
  unsigned sig=wop(s,AIR_OR,sig_m,sig_hi);
  unsigned right=wcmp(s,AIR_CC_ULT,pos,fb);
  WPair lo={wop(s,AIR_SHR,sig,wop(s,AIR_SUB,fb,pos)),z};
  WPair hi=wshift(s,(WPair){sig,z},wop(s,AIR_SUB,pos,fb),false,false);
  WPair mag=wpsel(s,right,lo,hi);
  mag=wpsel(s,valid_exp,mag,(WPair){z,z});
  unsigned sign=wop(s,AIR_SHR,bits,rawimm(s,source.bits-1));
  return wpsel(s,sign,wneg(s,mag),mag);
}
/* Restoring division in two limbs. At each bit, rem < divisor; shifting
   in one numerator bit and conditionally subtracting produces the next
   quotient bit. No wider AIR integer or host/runtime helper is assumed. */
static WPair wdivide(Fn *s,WPair n,WPair d,bool sign,bool remainder,unsigned bits){
  unsigned z=rawimm(s,0),one=rawimm(s,1),sn=z,sd=z;
  if(sign){
    sn=wcmp(s,AIR_CC_SLT,n.hi,z);sd=wcmp(s,AIR_CC_SLT,d.hi,z);
    n=wpsel(s,sn,wneg(s,n),n);d=wpsel(s,sd,wneg(s,d),d);
  }
  WPair q={z,z},r={z,z};unsigned top=rawimm(s,63);
  for(unsigned j=bits;j-- >0;){
    unsigned src=j>=64?n.hi:n.lo;
    unsigned bit=wop(s,AIR_AND,wop(s,AIR_SHR,src,rawimm(s,j%64)),one);
    unsigned rhi_a=wop(s,AIR_SHL,r.hi,one),rhi_b=wop(s,AIR_SHR,r.lo,top);
    r.hi=wop(s,AIR_OR,rhi_a,rhi_b);
    r.lo=wop(s,AIR_OR,wop(s,AIR_SHL,r.lo,one),bit);
    unsigned ge=wop(s,AIR_XOR,wless(s,r,d,false),one);
    r=wpsel(s,ge,waddsub(s,true,r,d),r);
    if(!remainder){unsigned *limb=j>=64?&q.hi:&q.lo;
      *limb=wop(s,AIR_OR,*limb,wop(s,AIR_SHL,ge,rawimm(s,j%64)));}
  }
  WPair out=remainder?r:q;
  if(sign){
    unsigned neg_cond=remainder?sn:wop(s,AIR_XOR,sn,sd);
    WPair neg_out=wneg(s,out);
    out=wpsel(s,neg_cond,neg_out,out);
  }
  return out;
}
/* 16-byte atomics have no AIR instruction. Use the same libatomic entry
   points GCC calls when the target has no inline 16-byte primitive; the AIR
   call ABI already passes a two-eightbyte integer as a register pair and
   captures a two-eightbyte result in a frame slot. */
static CirType wscalar_type(unsigned bits){
  return (CirType){.kind=CIR_INT,.bits=bits,.size=bits/8,.align=bits/8,.flags=CIR_UNSIGNED};
}
static WPair watomic_wpair(Fn *s,const char *name,unsigned *args,CirType *types,
                           size_t argc,CirType ret){
  unsigned slot=call(s,name,0,args,types,argc,ret,false,0);
  return wread(s,slot);
}
/* Typed LLVM receives whole i128 arithmetic without rediscovering the
 * source type from two words. Retain the same immutable address-carried
 * representation and exact ABI transport as native wide lowering. */
static bool wllvm(Fn *s,const CirInst *i,unsigned *result){
  if(!s->llvm_module||i->op==CIR_CALL||i->op==CIR_PARAM)return false;
  CirType t=i->type,l=i->a?s->values[i->a].type:(CirType){0},r=i->b?s->values[i->b].type:(CirType){0};
  bool tw=llvm_i128_type(t),lw=llvm_i128_type(l),rw=llvm_i128_type(r);
  if(!tw&&!lw&&!rw)return false;
  unsigned a=i->a?get(s,i->a):0,b=i->b?get(s,i->b):0,d,v;
  switch(i->op){
  case CIR_CONST:{unsigned lo=rawimm(s,i->imm),hi=rawimm(s,i->hi);*result=whome(s,(WPair){lo,hi},t);return true;}
  case CIR_LOAD:d=frame(s,16,16);*result=put(s,AIR_MEMORY,AIR_U64,d,a,air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0),16);return true;
  case CIR_STORE:put(s,AIR_MEMORY,AIR_U64,a,b,air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0),16);*result=0;return true;
  case CIR_CAST:
    if(tw){
      d=frame(s,16,16);
      *result=lw?put(s,AIR_MEMORY,AIR_U64,d,a,air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0),16):
        put(s,AIR_I128_FROM,AIR_U64,d,a,fp(l)?(uns(t)?AIR_I128_FP_UNSIGNED:AIR_I128_FP_SIGNED):
            uns(l)?AIR_I128_UNSIGNED:AIR_I128_SIGNED,0);
    }else{
      *result=normalize(s,put(s,AIR_I128_TO,(t.flags&CIR_BOOL)?AIR_U64:word(s,t),a,0,
          (t.flags&CIR_BOOL)?AIR_I128_TRUTH:fp(t)?(uns(l)?AIR_I128_FP_UNSIGNED:AIR_I128_FP_SIGNED):AIR_I128_TRUNC,0),t);
    }
    return true;
  case CIR_ADD:case CIR_SUB:case CIR_MUL:case CIR_DIV:case CIR_MOD:case CIR_AND:case CIR_OR:case CIR_XOR:case CIR_NEG:case CIR_BNOT:
    d=frame(s,16,16);v=put(s,AIR_I128_BIN,AIR_U64,d,a,
      i->op==CIR_ADD?AIR_I128_ADD:i->op==CIR_SUB?AIR_I128_SUB:i->op==CIR_MUL?AIR_I128_MUL:
      i->op==CIR_DIV?(uns(t)?AIR_I128_UDIV:AIR_I128_SDIV):i->op==CIR_MOD?(uns(t)?AIR_I128_UREM:AIR_I128_SREM):
      i->op==CIR_AND?AIR_I128_AND:i->op==CIR_OR?AIR_I128_OR:i->op==CIR_XOR?AIR_I128_XOR:
      i->op==CIR_NEG?AIR_I128_NEG:AIR_I128_NOT,0);
    s->f.v[v].c=i->op==CIR_NEG||i->op==CIR_BNOT?a:b;*result=v;return true;
  case CIR_SHL:case CIR_SHR:
    if(!lw){ /* Defined C word shifts have a word-sized, in-range count. */
      unsigned count=put(s,AIR_I128_TO,AIR_U64,b,0,AIR_I128_TRUNC,0);
      *result=normalize(s,wop(s,i->op==CIR_SHL?AIR_SHL:uns(t)?AIR_SHR:AIR_SAR,a,count),t);return true;
    }
    d=frame(s,16,16);v=put(s,AIR_I128_SHIFT,AIR_U64,d,a,
       (i->op==CIR_SHL?AIR_I128_SHL:uns(t)?AIR_I128_LSHR:AIR_I128_ASHR)|(rw?0:AIR_I128_SHIFT_WORD),0);
    s->f.v[v].c=b;*result=v;return true;
  case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:
    *result=put(s,AIR_I128_CMP,AIR_U64,a,b,i->op==CIR_EQ?AIR_CC_EQ:i->op==CIR_NE?AIR_CC_NE:
         (int)(uns(l)?AIR_CC_ULT:AIR_CC_SLT)+(int)(i->op-CIR_LT),0);return true;
  default:fe_error(i->loc,"unsupported typed i128 CIR instruction");
  }
}
/* Returns true when all instruction effects and the result are handled. */
static bool wlower(Fn *s,const CirInst *i,unsigned *result){
  CirType t=i->type,l=i->a?s->values[i->a].type:(CirType){0},r=i->b?s->values[i->b].type:(CirType){0};
  if(i->op==CIR_CALL||i->op==CIR_PARAM)return false; /* ABI adapter owns both boundaries */
  if(!awide(t)&&!awide(l)&&!awide(r))return false;
  unsigned a=i->a?get(s,i->a):0,b=i->b?get(s,i->b):0,z=rawimm(s,0);
  if(i->a&&!awide(l))a=widen_to_64(s,a,l);
  if(i->b&&!awide(r))b=widen_to_64(s,b,r);
  WPair x={0},y={0},out={z,z};
  if(awide(l))x=wread(s,a);
  if(awide(r))y=wread(s,b);
  switch(i->op){
  case CIR_CONST:{unsigned lo=rawimm(s,i->imm),hi=rawimm(s,i->hi);out=(WPair){lo,hi};break;}
  case CIR_LOAD:
    if(t.flags&CIR_ATOMIC){
      CirType types[]={ptr_type(),wscalar_type(32)};
      unsigned args[]={a,rawimm(s,5)}; /* __ATOMIC_SEQ_CST */
      out=watomic_wpair(s,"__atomic_load_16",args,types,2,t);
    }else out=wread(s,a);
    break;
  case CIR_STORE:
    if(t.flags&CIR_ATOMIC){
      CirType types[]={ptr_type(),t,wscalar_type(32)};
      unsigned args[]={a,b,rawimm(s,5)};
      (void)call(s,"__atomic_store_16",0,args,types,3,(CirType){.kind=CIR_VOID},false,0);
      *result=0;return true;
    }
    wwrite(s,a,wnorm(s,y,t));*result=0;return true;
  case CIR_ATOMIC_OP:{
    CirType ord=wscalar_type(32);unsigned order=rawimm(s,5);
    if(i->imm==C_ATOMIC_LOAD){
      CirType types[]={ptr_type(),ord};unsigned args[]={a,order};
      out=watomic_wpair(s,"__atomic_load_16",args,types,2,t);
    }else if(i->imm==C_ATOMIC_EXCHANGE){
      CirType types[]={ptr_type(),t,ord};unsigned args[]={a,b,order};
      out=watomic_wpair(s,"__atomic_exchange_16",args,types,3,t);
    }else if(i->imm==C_ATOMIC_COMPARE){
      /* libatomic's CAS takes the expected value by pointer and leaves the
         actual value there on failure; the CIR result is that old value. */
      unsigned exp=frame(s,16,16),desired=get(s,(CirId)i->hi);
      wwrite(s,exp,wread(s,b));
      CirType types[]={ptr_type(),ptr_type(),t,ord,ord};
      unsigned args[]={a,exp,desired,order,order};
      (void)call(s,"__atomic_compare_exchange_16",0,args,types,5,ord,false,0);
      out=wread(s,exp);
    }else{
      const char *name=i->imm==C_ATOMIC_ADD?"__atomic_fetch_add_16":
                       i->imm==C_ATOMIC_SUB?"__atomic_fetch_sub_16":
                       i->imm==C_ATOMIC_AND?"__atomic_fetch_and_16":
                       i->imm==C_ATOMIC_OR ?"__atomic_fetch_or_16":
                       i->imm==C_ATOMIC_XOR?"__atomic_fetch_xor_16":NULL;
      if(!name)fe_error(s->at,"unsupported wide atomic operation");
      CirType types[]={ptr_type(),t,ord};unsigned args[]={a,b,order};
      out=watomic_wpair(s,name,args,types,3,t);
    }
    break;
  }
  case CIR_CAST:
    if(fp(t)){*result=wtofp(s,x,l,t);return true;}
    if(fp(l)){out=wfromfp(s,a,l);break;}
    if(!awide(t)){
      unsigned v=t.flags&CIR_BOOL?wop(s,AIR_OR,x.lo,x.hi):x.lo;
      *result=normalize(s,v,t);return true;
    }
    out=awide(l)?x:(WPair){a,uns(l)?z:wop(s,AIR_SAR,a,rawimm(s,63))};break;
  case CIR_ADD:case CIR_SUB:out=waddsub(s,i->op==CIR_SUB,x,y);break;
  case CIR_AND:case CIR_OR:case CIR_XOR:out=wbit(s,i->op==CIR_AND?AIR_AND:i->op==CIR_OR?AIR_OR:AIR_XOR,x,y);break;
  case CIR_BNOT:{unsigned ones=rawimm(s,UINT64_MAX);out=wbit(s,AIR_XOR,x,(WPair){ones,ones});break;}
  case CIR_NEG:out=wneg(s,x);break;
  case CIR_MUL:{
    out.lo=wop(s,AIR_MUL,x.lo,y.lo);
    unsigned umh=wop(s,AIR_UMULHI,x.lo,y.lo);
    unsigned m1=wop(s,AIR_MUL,x.hi,y.lo);
    unsigned m2=wop(s,AIR_MUL,x.lo,y.hi);
    unsigned cross=wop(s,AIR_ADD,m1,m2);
    out.hi=wop(s,AIR_ADD,umh,cross);
    break;
  }
  case CIR_DIV:case CIR_MOD:
    if(s->wide_div_helper){
      /* Inputs are already normalized limb pairs. Return the requested result
       * in the standard RDX:RAX integer-pair ABI and reuse its private home. */
      unsigned mode=(i->op==CIR_MOD?1u:0u)|(uns(t)?0u:2u);
      unsigned args[]={x.lo,x.hi,y.lo,y.hi,rawimm(s,mode)};
      CirType u=wscalar_type(64),types[]={u,u,u,u,u};
      *result=call(s,s->wide_div_helper,0,args,types,5,wscalar_type(128),false,0);
      return true;
    }
    out=wdivide(s,x,y,!uns(t),i->op==CIR_MOD,t.bits);break;
  case CIR_SHL:case CIR_SHR:
    if(!awide(l)){*result=normalize(s,wop(s,i->op==CIR_SHL?AIR_SHL:uns(t)?AIR_SHR:AIR_SAR,a,y.lo),t);return true;}
    out=wshift(s,x,awide(r)?y.lo:b,i->op==CIR_SHR,!uns(t));break;
  case CIR_EQ:case CIR_NE:{
    WPair dif=wbit(s,AIR_XOR,x,y);*result=wcmp(s,i->op==CIR_EQ?AIR_CC_EQ:AIR_CC_NE,wop(s,AIR_OR,dif.lo,dif.hi),z);return true;
  }
  case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:{
    bool reverse=i->op==CIR_GT||i->op==CIR_LE,flip=i->op==CIR_LE||i->op==CIR_GE;
    unsigned lt=wless(s,reverse?y:x,reverse?x:y,!uns(l));*result=flip?wop(s,AIR_XOR,lt,rawimm(s,1)):lt;return true;
  }
  case CIR_PARAM:fe_error(s->at,"wide integer parameter requires SysV two-eightbyte ABI lowering");
  default:fe_error(s->at,"unhandled wide integer instruction %d",i->op);
  }
  *result=whome(s,out,t);return true;
}
