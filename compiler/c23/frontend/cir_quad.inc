/* x86-64 SysV binary128 uses one XMM register at the C and libgcc
   boundaries. CIR carries each immutable value in its own 16-byte object. */
static bool quad(CirType t){return t.kind==CIR_FLOAT&&t.bits==128;}
static const CirType quad_abi={.kind=CIR_AGG,.bits=128,.size=16,.align=16,.abi=CIR_ABI_SSE128};
static bool half(CirType t){return t.kind==CIR_FLOAT&&t.bits==16;}
/* A 16-bit binary16 scalar occupies the low 16 bits of one SSE slot. */
static const CirType half_abi={.kind=CIR_AGG,.bits=16,.size=2,.align=2,.abi=2};
static bool soft(CirType t){return quad(t)||ext(t)||half(t);}
static CirType abi_type(CirType t){return quad(t)?quad_abi:half(t)?half_abi:ext(t)?x87_abi:t;}
static CirType qinteger(unsigned bits,bool uns){
  return (CirType){.kind=CIR_INT,.bits=bits,.size=bits/8,.align=bits/8,.flags=uns?CIR_UNSIGNED:0};
}
static CirId quad_const(XL *x,uint64_t lo,uint64_t hi,CirId keep){
  unsigned char *b=fe_alloc(16);memcpy(b,&lo,8);memcpy(b+8,&hi,8);
  const char *name=freshname(x,"tf_literal");
  cir_add_data(x->m,(CirData){.name=name,.size=16,.align=16,.internal=true,.readonly=true,.bytes=b});
  return push(x,(CirInst){.op=CIR_SYMBOL,.type=pt,.sym=name},keep);
}
static CirId quad_cmp(XL *x,CirOp op,CirId a,CirId b,CirType t,CirId id){
  const char *name=op==CIR_EQ?"__eqtf2":op==CIR_NE?"__netf2":op==CIR_LT?"__lttf2":
                   op==CIR_LE?"__letf2":op==CIR_GT?"__gttf2":"__getf2";
  /* libgcc's result is a signed CMPtype, not a C boolean. Its unordered
     sentinel is chosen separately for greater-than and less-than helpers. */
  CirType cmp=qinteger(64,false);
  CirId r=call_typed(x,name,cmp,(CirId[]){a,b},(CirType[]){quad_abi,quad_abi},2,0);
  CirId z=push(x,(CirInst){.op=CIR_CONST,.type=cmp},0);
  return push(x,(CirInst){.op=op,.type=t,.a=r,.b=z},id);
}
static void quad_cast(XL *x,const CirInst *i,CirType a,CirType t){
  CirId src=i->a;
  if(quad(a)&&quad(t)){
    push(x,(CirInst){.op=CIR_CAST,.type=pt,.a=src},i->id);return;
  }
  if(quad(a)&&(t.flags&CIR_BOOL)){
    quad_cmp(x,CIR_NE,src,quad_const(x,0,0,0),t,i->id);return;
  }
  bool to=quad(t);
  CirType other=to?a:t, boundary=abi_type(other);const char *name=NULL;
  if(other.kind==CIR_FLOAT){
    if(other.bits==16)name=to?"__extendhftf2":"__trunctfhf2";
    if(other.bits==32)name=to?"__extendsftf2":"__trunctfsf2";
    if(other.bits==64)name=to?"__extenddftf2":"__trunctfdf2";
    if(other.bits==80)name=to?"__extendxftf2":"__trunctfxf2";
  }else if(other.kind==CIR_INT&&other.bits>0&&other.bits<=128){
    bool u=other.flags&CIR_UNSIGNED;unsigned bits=other.bits<=32?32:other.bits<=64?64:128;
    boundary=qinteger(bits,u);
    if(to)name=bits==32?(u?"__floatunsitf":"__floatsitf"):bits==64?(u?"__floatunditf":"__floatditf"):(u?"__floatuntitf":"__floattitf");
    else name=bits==32?(u?"__fixunstfsi":"__fixtfsi"):bits==64?(u?"__fixunstfdi":"__fixtfdi"):(u?"__fixunstfti":"__fixtfti");
    if(to&&other.bits!=bits)src=push(x,(CirInst){.op=CIR_CAST,.type=boundary,.a=src},0);
  }
  if(!name)fe_error(x->at,"unsupported binary128 conversion (%u bits, kind %u)",other.bits,other.kind);
  CirType arg=to?boundary:quad_abi;
  bool narrow=!to&&other.kind==CIR_INT&&boundary.bits!=other.bits;
  CirId r=call_typed(x,name,to?quad_abi:boundary,&src,&arg,1,narrow?0:i->id);
  if(narrow)push(x,(CirInst){.op=CIR_CAST,.type=t,.a=r},i->id);
}
static bool bf(CirType t){return half(t)&&(t.flags&CIR_BFLOAT16);}
static const CirType sf32={.kind=CIR_FLOAT,.bits=32,.size=4,.align=4};
static CirId short_to_sf(XL *x,CirId v,CirType t,CirId id){
  return call_typed(x,bf(t)?"__extendbfsf2":"__extendhfsf2",sf32,&v,&half_abi,1,id);
}
static CirId sf_to_short(XL *x,CirId v,CirType t,CirId id){
  return call_typed(x,bf(t)?"__truncsfbf2":"__truncsfhf2",half_abi,&v,&sf32,1,id);
}
static void short_cast(XL *x,const CirInst *i,CirType a,CirType t){
  CirId v=i->a;bool to=half(t);CirType other=to?a:t;
  if(half(a)&&half(t)){
    if(bf(a)==bf(t)){push(x,(CirInst){.op=CIR_CAST,.type=pt,.a=v},i->id);return;}
    if(bf(t))call_typed(x,"__trunchfbf2",half_abi,&v,&half_abi,1,i->id);
    else sf_to_short(x,short_to_sf(x,v,a,0),t,i->id);
    return;
  }
  if(other.kind==CIR_INT&&other.bits<=128){
    if(to){
      /* The wide libgcc entry points round directly, including int128 -> bf16. */
      bool u=other.flags&CIR_UNSIGNED;CirType w=qinteger(128,u);
      if(other.bits!=128)v=push(x,(CirInst){.op=CIR_CAST,.type=w,.a=v},0);
      call_typed(x,bf(t)?(u?"__floatuntibf":"__floattibf"):(u?"__floatuntihf":"__floattihf"),
                 half_abi,&v,&w,1,i->id);
    }else{
      v=short_to_sf(x,v,a,0);push(x,(CirInst){.op=CIR_CAST,.type=t,.a=v},i->id);
    }
    return;
  }
  if(other.kind!=CIR_FLOAT)fe_error(x->at,"unsupported binary16 scalar conversion");
  if(bf(a)){
    if(other.bits==32){short_to_sf(x,v,a,i->id);return;}
    v=short_to_sf(x,v,a,0);
    if(other.bits==64){push(x,(CirInst){.op=CIR_CAST,.type=t,.a=v},i->id);return;}
    if(other.bits==80){CirId dst=local(x,16,i->id);call_typed(x,from_scalar(x,sf32),vo,(CirId[]){dst,v},(CirType[]){pt,sf32},2,0);return;}
    if(other.bits==128){call_typed(x,"__extendsftf2",quad_abi,&v,&sf32,1,i->id);return;}
  }
  const char *name=NULL;
  if(other.bits==32)name=to?(bf(t)?"__truncsfbf2":"__truncsfhf2"):"__extendhfsf2";
  if(other.bits==64)name=to?(bf(t)?"__truncdfbf2":"__truncdfhf2"):"__extendhfdf2";
  if(other.bits==80)name=to?(bf(t)?"__truncxfbf2":"__truncxfhf2"):"__extendhfxf2";
  if(other.bits==128)name=to?(bf(t)?"__trunctfbf2":"__trunctfhf2"):"__extendhftf2";
  if(!name)fe_error(x->at,"unsupported binary16 conversion to/from %u bits",other.bits);
  CirType from=abi_type(a);call_typed(x,name,abi_type(t),&v,&from,1,i->id);
}
static bool quad_rewrite(XL *x,const CirInst *i,CirType a){
  CirType t=i->type;CirOp op=i->op;
  if(op==CIR_VA_ARG&&(quad(*i->va_type)||half(*i->va_type))){
    CirInst v=*i;v.va_type=half(*i->va_type)?&half_abi:&quad_abi;push(x,v,i->id);return true;
  }
  if(op==CIR_FCONST&&quad(t)){quad_const(x,i->imm,i->hi,i->id);return true;}
  if((quad(t)||half(t))&&(op==CIR_LOAD||op==CIR_STORE)){
    if(t.flags&(CIR_ATOMIC|CIR_SEG_MASK))fe_error(x->at,"unsupported atomic or segment-relative binary128");
    CirId dst=op==CIR_LOAD?local(x,16,i->id):i->a,src=op==CIR_LOAD?i->a:i->b;
    CirType ty=abi_type(t);ty.flags|=t.flags&CIR_VOLATILE;
    push(x,(CirInst){.op=CIR_COPY,.type=ty,.a=dst,.b=src},0);return true;
  }
  if(op==CIR_CAST&&(half(t)||half(a))){short_cast(x,i,a,t);return true;}
  if(op==CIR_CAST&&(quad(t)||quad(a))){quad_cast(x,i,a,t);return true;}
  if(op==CIR_FCONST&&half(t)){quad_const(x,i->imm&65535,0,i->id);return true;}
  if(half(t)&&(op==CIR_ADD||op==CIR_SUB||op==CIR_MUL||op==CIR_DIV)){
    CirId lhs=short_to_sf(x,i->a,a,0),rhs=short_to_sf(x,i->b,x->types[i->b],0);
    CirId r=push(x,(CirInst){.op=op,.type=sf32,.a=lhs,.b=rhs},0);
    sf_to_short(x,r,t,i->id);return true;
  }
  if(half(t)&&op==CIR_NEG){
    CirType u=qinteger(16,true);CirId dst=local(x,2,i->id);
    CirId w=push(x,(CirInst){.op=CIR_LOAD,.type=u,.a=i->a},0);
    CirId sign=push(x,(CirInst){.op=CIR_CONST,.type=u,.imm=32768},0);
    CirId bits=push(x,(CirInst){.op=CIR_XOR,.type=u,.a=w,.b=sign},0);
    push(x,(CirInst){.op=CIR_STORE,.type=u,.a=dst,.b=bits},0);return true;
  }
  if(half(a)&&op>=CIR_EQ&&op<=CIR_GE){
    CirId lhs=short_to_sf(x,i->a,a,0),rhs=short_to_sf(x,i->b,x->types[i->b],0);
    push(x,(CirInst){.op=op,.type=t,.a=lhs,.b=rhs},i->id);return true;
  }
  if(half(a)&&op==CIR_BRANCH){CirInst br=*i;br.a=short_to_sf(x,i->a,a,0);push(x,br,0);return true;}
  if(half(t)||half(a))fe_error(x->at,"unsupported binary16 CIR operation %u",op);
  if(quad(t)&&(op==CIR_ADD||op==CIR_SUB||op==CIR_MUL||op==CIR_DIV||op==CIR_NEG)){
    const char *name=op==CIR_ADD?"__addtf3":op==CIR_SUB?"__subtf3":op==CIR_MUL?"__multf3":op==CIR_DIV?"__divtf3":"__negtf2";
    call_typed(x,name,quad_abi,(CirId[]){i->a,i->b},(CirType[]){quad_abi,quad_abi},op==CIR_NEG?1:2,i->id);return true;
  }
  if(quad(a)&&op>=CIR_EQ&&op<=CIR_GE){quad_cmp(x,op,i->a,i->b,t,i->id);return true;}
  if(quad(a)&&op==CIR_BRANCH){CirInst br=*i;br.a=quad_cmp(x,CIR_NE,i->a,quad_const(x,0,0,0),boolean,0);push(x,br,0);return true;}
  if(quad(t)||quad(a))fe_error(x->at,"unsupported binary128 CIR operation %u",op);
  return false;
}
