#include "emit_cir_lvalues.inc"
#include "emit_cir_math.inc"
#include "emit_cir_atomic.inc"
#include "emit_cir_memory.inc"
#include "emit_cir_expr_choices.inc"
static CV cexpr(CL *c,const Expr *e) {
  check_vector_value(c,e->type,e->loc);
  if (e->type->kind==TY_VECTOR&&e->type->is_volatile)
  fe_error(e->loc,"native volatile V4SF accesses are not implemented");
  Type *t = e->type;
  SrcLoc l = e->loc;
  CV a, b, p;
  switch (e->kind) {
    case X_INT : if (t->bits>64&&e->int_bytes) {
      uint64_t lo, hi;
      p_const_words(NULL,(Expr*)e,&lo,&hi);
      return ci(c,(CirInst){.op=CIR_CONST,.type=cir_type(t),.imm=lo,.hi=hi,.loc=l});
    }
    return cint(c,t,e->integer,l);
    case X_VLA_SIZE :
    ceval_extent_operand(c,e->a);
    return cextent(c,e->of_type,t,l);
    case X_VLA_COUNT :
    if (e->of_type->vla_star)fe_error(l,"unspecified prototype array bound cannot be evaluated");
    ceval_extent_operand(c,e->a);
    ctypeof_eval(c,fe_type_typeof_operand(e->of_type));
    return ccast(c,c->u64,cbound(c,fe_type_vla_count(e->of_type),false),t,l);
    case X_COMPLEX_VALUE :
    p = ctmp(c,t,l);
    a = cexpr(c,e->a);
    b = cexpr(c,e->b);
    cstore(c,t->base,p,a,l);
    cstore(c,t->base,cptroff(c,p,cint(c,c->i64,t->base->size,l),l),b,l);
    return p;
    case X_ABS : {
      /* Unsigned bit operations implement the absolute value without adding
       a signed overflow or duplicating the argument. ABS(MIN) has C UB. */
      a = cexpr(c,e->a);
      Type *u = fe_integer(t->bits,true,t->rank);
      CV ux = ccast(c,t,a,u,l), neg = cbinary(c,X_LT,t,a,cint(c,t,0,l),l);
      CV zero_u = cint(c,u,0,l), neg_u = ccast(c,c->sint,neg,u,l);
      CV mask = cbinary(c,X_SUB,u,zero_u,neg_u,l);
      return ccast(c,u,cbinary(c,X_SUB,u,cbinary(c,X_XOR,u,ux,mask,l),mask,l),t,l);
    }
    case X_FABS : {
      /* Clear just the sign, without quieting an sNaN or changing its payload. */
      unsigned width = t->bits;
      Type *word = width == 32 ? fe_integer(32,true,3) : width == 80
          ? fe_integer(16,true,2) : c->u64;
      a = cexpr(c,e->a);
      p = ctmp(c,t,l);
      cstore(c,t,p,a,l);
      CV addr = width == 80 ? cptroff(c,p,cint(c,c->i64,8,l),l) : p;
      CV cur_w = cload(c,word,addr,l);
      CV mask_w = cint(c,word,(UINT64_C(1)<<(word->bits-1))-1,l);
      CV bits = cbinary(c,X_AND,word,cur_w,mask_w,l);
      cstore(c,word,addr,bits,l);
      return cload(c,t,p,l);
    }
    case X_FPCLASSIFY : {
      Type scalar = *e->a->type;
      scalar.is_volatile = scalar.is_atomic = false;
      const FeFloatShape s = fe_float_shape(&scalar);
      a = cexpr(c,e->a);
      p = ctmp(c,&scalar,l);
      cstore(c,&scalar,p,a,l);
      Type *word = s.word_bits == 16 ? fe_integer(16,true,2) : s.word_bits == 32
          ? fe_integer(32,true,3) : c->u64;
      CV addr = s.offset ? cptroff(c,p,cint(c,c->i64,s.offset,l),l) : p;
      CV raw = cload(c,word,addr,l);
      CV emask = cint(c,word,s.exponent,l), ex = cbinary(c,X_AND,word,raw,emask,l);
      CV zero = cint(c,c->sint,0,l), exp_zero = cequal(c,word,ex,cint(c,word,0,l),l),
          exp_max = cequal(c,word,ex,emask,l);
      CV frac = zero;
      if (s.fraction) {
        CV fm = cbinary(c,X_AND,word,raw,cint(c,word,s.fraction,l),l);
        CV fz = cint(c,word,0,l);
        frac = cbinary(c,X_NE,word,fm,fz,l);
      }
      if (s.low_fraction) {
        CV low = cload(c,c->u64,p,l);
        if (s.low_fraction!=UINT64_MAX)low = cbinary(c,X_AND,c->u64,low,cint(c,c->u64,s.low_fraction,l),l);
        frac = cbinary(c,X_OR,c->sint,frac,cbinary(c,X_NE,c->u64,low,cint(c,c->u64,0,l),l),l);
      }
      CV nofrac = cequal(c,c->sint,frac,zero,l);
      CV tests[FE_FPCOUNT];
      tests[FE_FPNAN] = cbinary(c,X_AND,c->sint,exp_max,frac,l);
      tests[FE_FPINF] = cbinary(c,X_AND,c->sint,exp_max,nofrac,l);
      tests[FE_FPNORMAL] = cequal(c,c->sint,cbinary(c,X_OR,c->sint,exp_max,exp_zero,l),zero,l);
      tests[FE_FPSUBNORMAL] = cbinary(c,X_AND,c->sint,exp_zero,frac,l);
      tests[FE_FPZERO] = cbinary(c,X_AND,c->sint,exp_zero,nofrac,l);
      CV result = zero;
      for (unsigned j=0;j<FE_FPCOUNT;j++)if (e->fpclasses[j]) {
        CV mask = cbinary(c,X_SUB,c->sint,zero,tests[j],l);
        CV code = cint(c,c->sint,e->fpclasses[j],l);
        result = cbinary(c,X_OR,c->sint,result,cbinary(c,X_AND,c->sint,mask,code,l),l);
      }
      return result;
    }
    case X_ISINF : {
      Type scalar = *e->a->type;
      scalar.is_volatile = scalar.is_atomic = false;
      a = cexpr(c,e->a);
      p = ctmp(c,&scalar,l);
      cstore(c,&scalar,p,a,l);
      unsigned width = scalar.bits;
      Type *word = width == 32 ? fe_integer(32,true,3) : width == 80
          ? fe_integer(16,true,2) : c->u64;
      CV addr = width == 80 ? cptroff(c,p,cint(c,c->i64,8,l),l) : p,
          raw = cload(c,word,addr,l);
      CV sign = cbinary(c,X_SHR,word,raw,cint(c,word,word->bits-1,l),l);
      CV mag = cbinary(c,X_AND,word,raw,cint(c,word,(UINT64_C(1)<<(word->bits-1))-1,l),l);
      uint64_t pattern = width == 32 ? UINT32_C(0x7f800000) :
      width == 64 ? UINT64_C(0x7ff0000000000000) : 0x7fff;
      CV inf = cequal(c,word,mag,cint(c,word,pattern,l),l);
      if (width==80) {
        CV lo_w = cload(c,c->u64,p,l), hi_bit = cint(c,c->u64,UINT64_C(1)<<63,l);
        inf = cbinary(c,X_AND,c->sint,inf,cequal(c,c->u64,lo_w,hi_bit,l),l);
      }
      CV sg = ccast(c,word,sign,c->sint,l);
      CV inf_sg = cbinary(c,X_AND,c->sint,inf,sg,l), one_s = cint(c,c->sint,1,l);
      return cbinary(c,X_SUB,c->sint,inf,cbinary(c,X_SHL,c->sint,inf_sg,one_s,l),l);
    }
    case X_SIGNBIT : {
      /* A negative zero or NaN is not less than zero. Use the sign bit of
       the value's representation; a volatile source is read only once. */
      Type scalar = *e->a->type;
      scalar.is_volatile = scalar.is_atomic = false;
      a = cexpr(c,e->a);
      p = ctmp(c,&scalar,l);
      cstore(c,&scalar,p,a,l);
      const FeFloatShape shape = fe_float_shape(&scalar);
      unsigned shift = shape.word_bits-1;
      Type *word = shape.word_bits == 16 ? fe_integer(16,true,2) :
      shape.word_bits == 32 ? fe_integer(32,true,3) : c->u64;
      if (shape.offset)p = cptroff(c,p,cint(c,c->i64,shape.offset,l),l);
      CV raw_w = cload(c,word,p,l), sh_w = cint(c,word,shift,l);
      return ccast(c,word,cbinary(c,X_SHR,word,raw_w,sh_w,l),t,l);
    }
    case X_FP_QUIET_CMP : {
      Type *operand = e->a->type;
      a = cexpr(c,e->a);
      b = cexpr(c,e->b);
      /* Both operands evaluated once. Native scalar comparisons use
       unordered-aware floating comparisons; the ordered relations
       all return false on NaN. */
      unsigned r = e->integer&~(FE_FCMP_GUARD | FE_FCMP_NAN_BITS);
      bool guarded = (e->integer&FE_FCMP_GUARD) && r != FE_FCMP_UNORDERED;
      CV unordered = 0, dst = 0;
      CB end = 0;
      if (guarded||r==FE_FCMP_UNORDERED) {
        bool raw = (e->integer&FE_FCMP_NAN_BITS) != 0;
        CV x = raw ? cquiet_nan_bits(c,operand,a,l) : cbinary_values(c,X_NE,operand,operand,a,a,t,l);
        CV y = raw ? cquiet_nan_bits(c,operand,b,l) : cbinary_values(c,X_NE,operand,operand,b,b,t,l);
        unordered = cbinary(c,X_OR,t,x,y,l);
        if (!guarded)return unordered;
        dst = ctmp(c,t,l);
        end = cblock(c);
        CB nan = cblock(c), ordered = cblock(c);
        cbranch(c,unordered,nan,ordered,l);
        cplace(c,nan,l);
        cstore(c,t,dst,cint(c,t,0,l),l);
        cjump(c,end,l);
        cplace(c,ordered,l);
      }
      CV result;
      if (r==FE_FCMP_LG) {
        CV x = cbinary_values(c,X_LT,operand,operand,a,b,t,l);
        CV y = cbinary_values(c,X_GT,operand,operand,a,b,t,l);
        result = cbinary(c,X_OR,t,x,y,l);
      } else {
        ExprKind k = r == FE_FCMP_GT ? X_GT : r == FE_FCMP_GE
            ? X_GE : r == FE_FCMP_LT ? X_LT : X_LE;
        result = cbinary_values(c,k,operand,operand,a,b,t,l);
      }
      if (guarded) {
        cstore(c,t,dst,result,l);
        cjump(c,end,l);
        cplace(c,end,l);
        return cload(c,t,dst,l);
      }
      return result;
    }
    case X_ISFINITE : {
      /* Do not use a floating comparison: classifying an sNaN must not
       signal an exception. Only the integer exponent bits are relevant. */
      Type scalar = *e->a->type;
      scalar.is_volatile = scalar.is_atomic = false;
      a = cexpr(c,e->a);
      p = ctmp(c,&scalar,l);
      cstore(c,&scalar,p,a,l);
      Type *word = scalar.bits == 32 ? fe_integer(32,true,3) : c->u64;
      uint64_t mask = scalar.bits == 32 ? UINT32_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
      if (scalar.bits==80) {
        word = fe_integer(16,true,2);
        mask = 0x7fff;
        p = cptroff(c,p,cint(c,c->i64,8,l),l);
      }
      CV all = cint(c,word,mask,l);
      CV exp = cbinary(c,X_AND,word,cload(c,word,p,l),all,l);
      return cbinary(c,X_NE,word,exp,all,l);
    }
    case X_ISNAN : {
      /* Inspect the stored IEEE representation without comparing a signaling
       NaN in the FPU. The source expression is evaluated exactly once. */
      Type *ft = e->a->type;
      unsigned width = ft->bits;
      a = cexpr(c,e->a);
      p = ctmp(c,ft,l);
      cstore(c,ft,p,a,l);
      Type *u = width == 32 ? fe_integer(32,true,3) : c->u64;
      CV word = cload(c,u,p,l);
      uint64_t mask = width == 32 ? UINT32_C(0x7fffffff) : UINT64_C(0x7fffffffffffffff);
      CV magnitude = cbinary(c,X_AND,u,word,cint(c,u,mask,l),l);
      if (width==80) {
        Type *half = fe_integer(16,true,2);
        CV exp = cload(c,half,cptroff(c,p,cint(c,c->i64,8,l),l),l);
        CV all = cint(c,half,0x7fff,l);
        exp = cbinary(c,X_AND,half,exp,all,l);
        return cbinary(c,X_AND,c->sint,cequal(c,half,exp,all,l),
                     cbinary(c,X_NE,u,magnitude,cint(c,u,0,l),l),l);
      }
      uint64_t inf = width == 32 ? UINT32_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
      return cbinary(c,X_GT,u,magnitude,cint(c,u,inf,l),l);
    }
    case X_FLOAT :
    return ci(c,(CirInst){.op=CIR_FCONST,.type=cir_type(t),.imm=e->integer,
        .hi=t->bits==128?e->real_hi:e->real_exponent,.loc=l});
    case X_ATOMIC : return catomic_expr(c,e);
    case X_VECTOR_MOVNTDQ :
    a = cexpr(c,e->a);
    b = cexpr(c,e->b);
    ci(c,(CirInst){.op=CIR_VECTOR_MOVNTDQ,.a=a,.b=b,.loc=l});
    return 0;
    case X_VECTOR_LANE :
    a = cexpr(c,e->a);
    b = e->b ? cexpr(c,e->b) : 0;
    return ci(c,(CirInst){.op=CIR_VECTOR_LANE,.type=cir_type(t),.a=a,.b=b,
                          .imm=e->integer&0xffu,
                          .hi=(uint64_t)t->base->size|(e->integer&~UINT64_C(0xff)),.loc=l});
    case X_VECTOR_BLENDV : {
      a = cexpr(c,e->a);
      b = cexpr(c,e->b);
      p = cexpr(c,e->c);
      CirCall *bc = cir_call_alloc(1,0,true);
      bc->args[0] = p;
      bc->arg_types[0] = cir_type(e->c->type);
      return ci(c,(CirInst){.op=CIR_VECTOR_BLENDV,.type=cir_type(t),
                          .subop=(uint8_t)t->base->size,.a=a,.b=b,.call=bc,.loc=l});
    }
    case X_VECTOR_PACK4 : {
      /* Build a by-value qword vector from four scalar SSA inputs, without
       * ever taking its address. Each initializer executes once. These are
       * bitwise shuffles of 64-bit lanes, never floating-point arithmetic. */
      if (!c->m->inline_small)
        return cexpr(c,e->a);
      const Expr *lanes[4]={0};unsigned n=0;
      for (const Expr *v=e->a->a;v;v=v->next) {
        if(n>=4||fe_expr_index(v)!=n) return cexpr(c,e->a);
        lanes[n++]=v;
      }
      CirType vec=cir_type(t); CV packed[4];
      for(unsigned j=0;j<4;++j) {
        CV x=lanes[j]?cexpr(c,lanes[j]):cint(c,t->base,0,l);
        packed[j]=ci(c,(CirInst){.op=CIR_VECTOR_SPLAT,.id=0,.a=x,.type=vec,.imm=8,.loc=l});
      }
      CV lo=ci(c,(CirInst){.op=CIR_VECTOR_LANE,.type=vec,.a=packed[0],.b=packed[1],
                           .imm=AIR_LANE_UNPACKLO,.hi=8,.loc=l});
      CV hi=ci(c,(CirInst){.op=CIR_VECTOR_LANE,.type=vec,.a=packed[2],.b=packed[3],
                           .imm=AIR_LANE_UNPACKLO,.hi=8,.loc=l});
      return ci(c,(CirInst){.op=CIR_VECTOR_LANE,.type=vec,.a=lo,.b=hi,
                            .imm=AIR_LANE_PERMUTE2F128,.hi=8|(0x20u<<8),.loc=l});
    }
    case X_VECTOR_SPLAT :
    a = cexpr(c,e->a);
    return ci(c,(CirInst){.op=CIR_VECTOR_SPLAT,.type=cir_type(t),.a=a,
                          .imm=e->integer,.loc=l});
    case X_VECTOR_LOAD :
    a = cexpr(c,e->a);
    return ci(c,(CirInst){.op=CIR_VECTOR_MEM,.type=cir_type(t),.a=a,
                          .imm=e->integer,.loc=l});
    case X_VECTOR_STORE :
    a = cexpr(c,e->a);
    b = cexpr(c,e->b);
    ci(c,(CirInst){.op=CIR_VECTOR_MEM,.a=a,.b=b,.imm=e->integer,
                   .hi=e->b->type->size,.loc=l});
    return 0;
    case X_VECTOR_CMP : case X_VECTOR_MOVEMASK : case X_VECTOR_SHR_BYTES : case X_VECTOR_BITWISE :
    a = cexpr(c,e->a);
    b = e->b ? cexpr(c,e->b) : 0;
    return ci(c,(CirInst){
      .op=e->kind==X_VECTOR_CMP?CIR_VECTOR_CMP:e->kind==X_VECTOR_MOVEMASK?CIR_VECTOR_MOVEMASK:
          e->kind==X_VECTOR_BITWISE?CIR_VECTOR_BITWISE:CIR_VECTOR_SHR_BYTES,
      .type=cir_type(t),.a=a,.b=b,.imm=e->integer,.loc=l});
    case X_VA_START : case X_VA_COPY : case X_VA_END : {
      a = cexpr(c,e->a);
      b = e->b ? cexpr(c,e->b) : 0;
      CirOp op = e->kind == X_VA_START ? CIR_VA_START : e->kind == X_VA_COPY
          ? CIR_VA_COPY : CIR_VA_END;
      return ci(c,(CirInst){.op=op,.a=a,.b=b,.loc=l});
    }
    case X_VA_ARG : {
      a = cexpr(c,e->a);
      CirType *requested = fe_alloc(sizeof(*requested));
      *requested = cir_type(t);
      p = ci(c,(CirInst){.op=CIR_VA_ARG,.type=cir_type(c->ptr),.va_type=requested,.a=a,.loc=l});
      return crecord(t) ? p : cload(c,t,p,l);
    }
    case X_X64_CARRY : {
      bool sub = (e->integer&16) != 0;
      const Expr *carry = e->a, *lhs = carry->next, *rhs = lhs->next,
          *ptr = rhs->next;
      Type *word = lhs->type;
      CV cin = cexpr(c,carry), x = cexpr(c,lhs), y = cexpr(c,rhs), dst = cexpr(c,ptr);
      CV inc = cbinary(c,X_NE,t,cin,cint(c,t,0,l),l);
      inc = ccast(c,c->sint,inc,word,l);
      CV base = cbinary(c,sub?X_SUB:X_ADD,word,x,y,l);
      CV value = cbinary(c,sub?X_SUB:X_ADD,word,base,inc,l);
      CV first = cbinary(c,X_LT,word,sub?x:base,sub?y:x,l);
      CV second = cbinary(c,X_LT,word,sub?base:value,sub?value:base,l);
      cstore(c,e->of_type,dst,value,l);
      return ccast(c,c->sint,cbinary(c,X_OR,c->sint,first,second,l),t,l);
    }
    case X_X64_WMM : {
      const FeWmmOp *w = &fe_wmm_ops[e->integer >> 8];
      /* Vector expressions in CIR denote storage. Snapshot the tied first
       input before evaluating the second, so no user lvalue is modified. */
      CV dst = ctmp(c,t,l), first = cexpr(c,e->a);
      cstore(c,t,dst,first,l);
      CirAsmOperand *ops = fe_alloc(3*sizeof(*ops));
      ops[0] = (CirAsmOperand){
        .constraint = "+x", .type = cir_type(t), .output = true, .address = dst
      };
      if (w->vectors==2)
      ops[1] = (CirAsmOperand){
        .constraint = "x", .type = cir_type(e->b->type), .address = cexpr(c,e->b)
      };
      if (w->immediate)
      ops[w->vectors] = (CirAsmOperand){
        .constraint = "i", .type = cir_type(c->sint),
        .integer_const = true, .imm = e->integer&255
      };
      CirAsm *op = fe_alloc(sizeof(*op));
      *op = (CirAsm){
        .text = w->assembly, .extended = true, .ops = ops,
        .nops = w->vectors+w->immediate, .serial = ++*c->asmserial
      };
      ci(c,(CirInst){.op=CIR_ASM,.asm_data=op,.loc=l});
      return dst;
    }
    case X_X64_FLAGS : {
      /* Both pairs restore the stack pointer before leaving the asm. Native
       x86 C frames allocate storage explicitly; nothing lives in a red zone. */
      bool write = e->a != NULL;
      Type *word = fe_integer(64,true,5);
      CV value = write ? cexpr(c,e->a) : ctmp(c,word,l);
      CirAsmOperand *op = fe_alloc(sizeof(*op));
      *op = (CirAsmOperand){
        .constraint = write ? "r" : "=r", .type = cir_type(word),
        .output = !write, .address = write ? 0 : value,
        .value = write ? value : 0
      };
      CirAsm *a = fe_alloc(sizeof(*a));
      *a = (CirAsm){
        .text = write ? "pushq %0\n\tpopfq" : "pushfq\n\tpopq %0",
        .extended = true, .is_volatile = true, .ops = op, .nops = 1,
        .serial = ++*c->asmserial
      };
      fe_strpush(&a->clobbers,"memory");
      if (write)fe_strpush(&a->clobbers,"cc");
      ci(c,(CirInst){.op=CIR_ASM,.asm_data=a,.loc=l});
      return write ? 0 : cload(c,word,value,l);
    }
    case X_X64_ROTATE : {
      /* Mask both complementary counts so zero never shifts by the width.
       Use unsigned arithmetic even when the incoming int count is negative. */
      bool right = (e->integer&4) != 0;
      Type *word = fe_integer(32,true,3);
      a = ccast(c,e->a->type,cexpr(c,e->a),word,l);
      b = ccast(c,e->b->type,cexpr(c,e->b),word,l);
      CV mask = cint(c,word,t->bits-1,l);
      CV left = cbinary(c,X_AND,word,b,mask,l);
      CV other = cbinary(c,X_AND,word,cunary(c,X_NEG,word,b,word,l),mask,l);
      left = cbinary(c,right?X_SHR:X_SHL,word,a,left,l);
      other = cbinary(c,right?X_SHL:X_SHR,word,a,other,l);
      return ccast(c,word,cbinary(c,X_OR,word,left,other,l),t,l);
    }
    case X_X64_COUNTER : {
      /* The counter read itself is volatile. EDX:EAX is the result, while
       ECX is the selector for RDPMC or an extra output for RDTSCP. */
      FeX64Counter kind = (FeX64Counter)e->integer;
      Type *word = fe_integer(32,true,3);
      CV input = e->a ? cexpr(c,e->a) : 0;
      CV lo = ctmp(c,word,l), hi = ctmp(c,word,l);
      CirAsmOperand *ops = fe_alloc(3*sizeof(*ops));
      ops[0] = (CirAsmOperand){
        .constraint = "=a", .type = cir_type(word), .output = true,
        .address = lo
      };
      ops[1] = (CirAsmOperand){
        .constraint = "=d", .type = cir_type(word), .output = true,
        .address = hi
      };
      if (kind==FE_X64_RDPMC)ops[2] = (CirAsmOperand){
        .constraint = "c", .type = cir_type(word), .value = input
      };
      if (kind==FE_X64_RDTSCP)ops[2] = (CirAsmOperand){
        .constraint = "=c", .type = cir_type(word), .output = true,
        .address = input
      };
      CirAsm *a = fe_alloc(sizeof(*a));
      *a = (CirAsm){
        .text = kind == FE_X64_RDPMC ? "rdpmc" : kind == FE_X64_RDTSCP
        ? "rdtscp" : "rdtsc",
        .extended = true, .is_volatile = true, .ops = ops,
        .nops = kind == FE_X64_RDTSC ? 2 : 3,
        .serial = ++*c->asmserial
      };
      ci(c,(CirInst){.op=CIR_ASM,.asm_data=a,.loc=l});
      CV lower = ccast(c,word,cload(c,word,lo,l),t,l);
      CV upper = ccast(c,word,cload(c,word,hi,l),t,l);
      upper = cbinary(c,X_SHL,t,upper,cint(c,t,32,l),l);
      return cbinary(c,X_OR,t,upper,lower,l);
    }
    case X_X64_BMI :
    a = cexpr(c,e->a);
    b = e->b ? cexpr(c,e->b) : 0;
    return ci(c,(CirInst){.op=CIR_X64_BMI,.type=cir_type(t),.a=a,.b=b,.imm=e->integer,.loc=l});
    case X_X64_CRC32 :
    a = cexpr(c,e->a);
    b = cexpr(c,e->b);
    return ci(c,(CirInst){.op=CIR_X64_CRC32,.type=cir_type(t),.a=a,.b=b,.imm=e->integer,.loc=l});
    case X_X64_PAUSE :
    ci(c,(CirInst){.op=CIR_X64_PAUSE,.loc=l});
    return 0;
    case X_PREFETCH :
    /* Preserve the address evaluation, but model the instruction itself as a
       non-faulting hint, not an opaque inline-assembly statement. */
    a = cexpr(c,e->a);
    ci(c,(CirInst){.op=CIR_PREFETCH,.a=a,.imm=e->integer,.loc=l});
    return 0;
    case X_CLEAR_PADDING : return cclear_padding(c,e);
    case X_MEM_BUILTIN : return cmemory_builtin(c,e);
    case X_OVERFLOW : {
      a = cexpr(c,e->a);
      b = cexpr(c,e->b);
      p = cexpr(c,e->c);
      CirCall *oc = cir_call_alloc(1,0,true);
      oc->args[0] = p;
      oc->arg_types[0] = cir_type(e->c->type->base);
      return ci(c,(CirInst){.op=CIR_OVERFLOW,.type=cir_type(t),.subop=(uint8_t)e->integer,
      .a=a,.b=b,.call=oc,.loc=l});
    }
    case X_STRING : return cstring(c,e);
    case X_VAR : case X_DEREF : case X_FIELD : case X_INDEX : case X_INIT_LIST : {
      if (e->kind==X_VAR&&e->var==c->unroll_index)return cint(c,t,(uint64_t)c->unroll_value,l);
      CHome *h = e->kind == X_VAR && e->var->local ? cfind_home(c,e->var) : NULL;
      if (h&&h->value_only) {
        if (!h->value)fe_error(l,"internal: use before direct scalar value initialization");
        return h->value;
      }
      if (e->kind==X_VAR && e->var->kind==V_GLOBAL_RSP) {
        /* Snapshot the actual physical stack pointer, with AIR's stack
         scheduling barrier; it is not the address of a synthetic object. */
        CV sp = ci(c,(CirInst){.op=CIR_STACK_SAVE,.type=cir_type(c->ptr),.loc=l});
        return ccast(c,c->ptr,sp,t,l);
      }
      if (cvolatile_record(t)&&p_expr_is_lvalue(e))fe_error(l,"whole volatile struct/union reads are not implemented");
      p = e->kind == X_VAR ? chome_resolved(c,e->var,h) : caccess_addr(c,e);
      return t->kind == TY_ARRAY || t->kind == TY_FN || crecord(t)
          ? p : cfield_read(c,e,p);
    }
    case X_CAST : {
      CV value = cexpr(c,e->a);
      if (e->posit_bits)return value;
      if (e->of_type)ccapture(c,e->of_type);
      Type *src = e->a->type;
      if (t->kind==TY_COMPLEX&&src->kind==TY_COMPLEX&&t->base->bits!=src->base->bits) {
        if (t->is_atomic||src->is_atomic)fe_error(l,"native atomic complex precision conversion is not implemented");
        Type result = *t;
        result.is_volatile = false;
        CComplexPair parts = ccomplex_parts_at(c,src,value,t->base,l);
        return ccomplex_temporary(c,&result,parts,l);
      }
      if ((c->m->sanitizer&AIR_SAN_UNDEFINED)&&src->kind==TY_FLOAT&&(src->bits==32||src->bits==64)&&fe_is_integer(t)&&!fe_is_bool(t)&&t->bits<=64)
      cir_ubsan_float_check(c->m,c->f,c->block,value,src->bits,t->bits,t->uns,l);
      return ccast(c,src,value,t,l);
    }
    case X_ADDR : return caddr(c,e->a);
    case X_NESTED_TYPE_REF : fe_error(l,"a nested function type reference has no materializable address");
    case X_LABEL_ADDR : return ci(c,(CirInst){.op=CIR_LABEL_ADDR,.type=cir_type(t),
    .yes=cuser(c,e->label_name,0,l),.loc=l});
    case X_FRAME_ADDRESS : case X_RETURN_ADDRESS : return ci(c,(CirInst){.op=e->kind==X_FRAME_ADDRESS?CIR_FRAME_ADDRESS:CIR_RETURN_ADDRESS,.type=cir_type(t),
    .imm=e->integer,.loc=l});
    case X_NEG : case X_NOT : case X_BNOT : {
      CV x = cexpr(c,e->a);
      if (e->kind==X_NEG)csan_integer(c,X_NEG,t,NULL,x,0,l);
      return cunary(c,e->kind,e->a->type,x,t,l);
    }
    case X_POSIT_CMP : {
      /* Posit 2022 §5.3 compares encodings as signed two's-complement
       integers of the same width, including NaR first. Evaluate the
       actual source operands before reinterpreting their bits. */
      a = cexpr(c,e->a);
      b = cexpr(c,e->b);
      ExprKind op = (ExprKind)e->integer;
      Type *word = e->a->type;
      if (op!=X_EQ&&op!=X_NE) {
        /* Ordering is the signed integer order of the encoding words. This is
         a representation reinterpretation, never a numeric conversion: NaR
         and every finite pattern must keep its exact bits. */
        word = fe_integer(word->bits,false,word->bits==32?3:4);
        a = cv(c,CIR_CAST,word,a,0,l);
        b = cv(c,CIR_CAST,word,b,0,l);
      }
      return cbinary(c,op,word,a,b,l);
    }
    case X_POSIT_NEG :
    /* Zero is the all-zero posit of this exact format. The existing
       subtraction helper preserves canonical zero and NaR. */
    a = cexpr(c,e->a);
    b = cint(c,t,0,l);
    return cposit_arithmetic(c,t,X_SUB,b,a,l);
    case X_POSIT_ARITH :
    a = cexpr(c,e->a);
    b = cexpr(c,e->b);
    return cposit_arithmetic(c,t,(ExprKind)e->integer,a,b,l);
    case X_POSIT_STRING : {
      a = cexpr(c,e->a);
      const char *symbol = e->posit_op ? C23_POSIT_RT_SYMBOL(64,string)
      : C23_POSIT_RT_SYMBOL(32,string);
      return cposit_call(c,symbol,t,&a,&e->a->type,1,l);
    }
    case X_POSIT_MATH : {
      const Expr *operands[3] = {e->a, e->b, e->c};
      CV args[3];
      Type *types[3];
      unsigned n = 0;
      for (;n<(e->posit_op==7?3u:1u);n++) {
        if (!operands[n])fe_error(l,"internal: missing posit math operand");
        args[n] = cexpr(c,operands[n]);
        types[n] = operands[n]->type;
      }
#define CPOSIT_MATH_SYM(op) (t->bits==32?C23_POSIT_RT_SYMBOL(32,op):C23_POSIT_RT_SYMBOL(64,op))
    const char *symbol = e->posit_op == 1 ? CPOSIT_MATH_SYM(fabs) : e->posit_op
          == 2 ? CPOSIT_MATH_SYM(sqrt) :
      e->posit_op == 3 ? CPOSIT_MATH_SYM(trunc) : e->posit_op == 4
          ? CPOSIT_MATH_SYM(floor) :
      e->posit_op == 5 ? CPOSIT_MATH_SYM(ceil) : e->posit_op == 6
          ? CPOSIT_MATH_SYM(round) :
      e->posit_op == 7 ? CPOSIT_MATH_SYM(fma) : NULL;
#undef CPOSIT_MATH_SYM
    if (!symbol)fe_error(l,"internal: unknown posit math operation");
      return cposit_call(c,symbol,t,args,types,n,l);
    }
    case X_EQ : case X_NE :
    if (e->a->type->kind==TY_COMPLEX||e->b->type->kind==TY_COMPLEX)return ccomplex_compare(c,e);
    /* fall through */
    case X_MUL :
    if (t->kind==TY_COMPLEX) {
      CComplexPair a = ccomplex_parts(c,e->a,t->base), b = ccomplex_parts(c,e->b,t->base);
      return ccomplex_multiply(c,t,a,b,l);
    }
    /* fall through */
    case X_ADD : case X_SUB : case X_DIV : case X_MOD : case X_SHL : case X_SHR : case X_AND : case X_XOR : case X_OR :
    case X_LT : case X_LE : case X_GT : case X_GE :
    if (e->kind==X_ADD||e->kind==X_SUB) {
      CV fused = ccontract_fma(c,e);
      if (fused)return fused;
    }
    a = cexpr(c,e->a);
    b = cexpr(c,e->b);
    return cbinary_values(c,e->kind,e->a->type,e->b->type,a,b,t,l);
    case X_COMMA : cexpr(c,e->a);
    return cexpr(c,e->b);
    case X_GNU_SETJMP : {
      if (c->allowed_setjmp!=e)
      fe_error(l,"__builtin_setjmp requires a direct statement or controlling expression");
      CV buffer = cexpr(c,e->a);
      CB capture = cblock(c), continue_at = cblock(c);
      cjump(c,capture,l);
      cplace(c,capture,l);
      c->f->gnu_setjmp = true;
      CV result = ci(c,(CirInst){.op=CIR_GNU_SETJMP,.type=cir_type(t),.a=buffer,
                            .loc=l,.call_flags=CIR_CALL_RETURNS_TWICE});
      cjump(c,continue_at,l);
      cplace(c,continue_at,l);
      return result;
    }
    case X_GNU_LONGJMP :
    a = cexpr(c,e->a);
    ci(c,(CirInst){.op=CIR_GNU_LONGJMP,.a=a,.loc=l});
    ctrap(c,l);
    cplace(c,cblock(c),l);
    return 0;
    case X_ALLOCA : return calloca(c,e->a,l);
    case X_CALL : return ccall(c,e);
    case X_BIT_INTRINSIC : {
      a = cexpr(c,e->a);
      if (e->integer!=FE_BIT_FIRST_LEADING_ONE)
      return ci(c,(CirInst){.op=CIR_BIT_INTRINSIC,.type=cir_type(t),.loc=l,.a=a,.imm=e->integer});
      /* Count in zero-extended 64-bit chunks and subtract representation
       padding. Existing CLZ lowering intentionally returns 64 on zero. */
      Type *src = e->a->type, *word = c->u64;
      CV lo = ccast(c,src,a,word,l), word_zero = cint(c,word,0,l);
      CV clz = ci(c,(CirInst){.op=CIR_BIT_INTRINSIC,.type=cir_type(t),.loc=l,.a=lo,.imm=FE_BIT_CLZ});
      CV nz = lo;
      unsigned padded = 64;
      if (src->bits>64) {
        CV upper = cbinary(c,X_SHR,src,a,cint(c,src,64,l),l);
        CV hi = ccast(c,src,upper,word,l);
        CV clz_hi = ci(c,(CirInst){.op=CIR_BIT_INTRINSIC,.type=cir_type(t),.loc=l,.a=hi,.imm=FE_BIT_CLZ});
        CV hi_zero = ccast(c,c->sint,cequal(c,word,hi,word_zero,l),t,l);
        clz = cbinary(c,X_ADD,t,clz_hi,cbinary(c,X_MUL,t,hi_zero,clz,l),l);
        nz = cbinary(c,X_OR,word,hi,lo,l);
        padded = 128;
      }
      CV nonzero = ccast(c,c->sint,cbinary(c,X_NE,word,nz,word_zero,l),t,l);
      CV result = cbinary(c,X_ADD,t,clz,cint(c,t,1u+src->bits-padded,l),l);
      return cbinary(c,X_MUL,t,result,nonzero,l);
    }
    case X_STMT_EXPR : {
      CRegion *outer = c->active;
      cscanregions(c,e->statements,outer);
      cstmt(c,e->statements);
      /* A jump out leaves the continuation unreachable, but enclosing
       expressions still require a well-formed CIR continuation block. */
      if (c->ended)cplace(c,cblock(c),l);
      CV result = e->a ? cexpr(c,e->a) : 0;
      if (crecord(t)&&c->active!=outer) {
        CV home = ctmp(c,t,l);
        cstore(c,t,home,result,l);
        result = home;
      }
      cclose(c,outer,l);
      return result;
    }
    case X_ASSIGN : {
      p = caccess_addr(c,e->a);
      if (!e->integer)return cwrite(c,e->a,p,cexpr(c,e->b));
      Type *ct = e->c ? e->c->type : t, *rt = e->b->type;
      if (t->kind==TY_POSIT) {
        a = cfield_read(c,e->a,p);
        b = cexpr(c,e->b);
        return cwrite(c,e->a,p,cposit_arithmetic(c,ct,(ExprKind)e->integer,a,b,l));
      }
      if (e->integer==X_MUL&&ct->kind==TY_COMPLEX) {
        bool to_complex = t->kind == TY_COMPLEX;
        CV old = to_complex ? p : cfield_read(c,e->a,p);
        CComplexPair a = ccomplex_parts_at(c,t,old,ct->base,l),
            b = ccomplex_parts(c,e->b,ct->base);
        CV product = ccomplex_multiply(c,ct,a,b,l);
        if (!to_complex)return cwrite(c,e->a,p,ccast(c,ct->base,cload(c,ct->base,product,l),t,l));
        CComplexPair converted = ccomplex_parts_at(c,ct,product,t->base,l);
        ccomplex_store(c,t,p,converted,l);
        Type result = *t;
        result.is_volatile = false;
        return ccomplex_temporary(c,&result,converted,l);
      }
      if (e->a->type->is_atomic) {
        b = cexpr(c,e->b);
        if (!cpointer(ct)&&e->integer!=X_SHL&&e->integer!=X_SHR) {
          b = ccast(c,rt,b,ct,l);
          rt = ct;
        }
        return catomic_update(c,e->a->type,ct,rt,p,b,(ExprKind)e->integer,false,l);
      }
      /* Compound addition is one source expression. The destination address
       has already been evaluated exactly once; preserve its original load. */
      const Expr *mul = cfma_unwrap(e->b);
      if (c->m->fp_contract_vector&&!c->f->ms_abi&&!c->inline_active&&(c->fn->x64_isa&FE_X64_FMA)&&
       e->integer==X_ADD&&t->kind==TY_FLOAT&&(t->bits==32||t->bits==64)&&
       ct->kind==TY_FLOAT&&ct->bits==t->bits&&mul->kind==X_MUL&&
       mul->type->kind==TY_FLOAT&&mul->type->bits==t->bits&&
       cfma_leaf(c,e->a,t->bits)&&cfma_leaf(c,mul->a,t->bits)&&cfma_leaf(c,mul->b,t->bits)) {
        CV old = cfield_read(c,e->a,p);
        CV left = cexpr(c,mul->a);
        CV right = cexpr(c,mul->b);
        return cwrite(c,e->a,p,cfma_emit(c,t,left,right,old,l));
      }
      a = ccast(c,e->a->type,cfield_read(c,e->a,p),ct,l);
      b = cexpr(c,e->b);
      if (!cpointer(ct)&&e->integer!=X_SHL&&e->integer!=X_SHR) {
        b = ccast(c,rt,b,ct,l);
        rt = ct;
      }
      b = cbinary_values(c,(ExprKind)e->integer,ct,rt,a,b,ct,l);
      return cwrite(c,e->a,p,ccast(c,ct,b,t,l));
    }
    case X_PREINC : case X_PREDEC : case X_POSTINC : case X_POSTDEC : {
      p = caccess_addr(c,e->a);
      ExprKind k = e->kind == X_PREINC || e->kind == X_POSTINC ? X_ADD : X_SUB;
      bool post = e->kind == X_POSTINC || e->kind == X_POSTDEC;
      if (t->kind==TY_COMPLEX) {
        /* N3259: add/subtract real 1 without arithmetic or another store on
         the imaginary component. Snapshot the value, not the object's
         address, for both prefix and postfix result expressions. */
        Type *base = t->base, access = *base, result = *t;
        access.is_volatile |= t->is_volatile;
        result.is_volatile = false;
        CComplexPair old = ccomplex_parts_at(c,t,p,base,l);
        CV real = cbinary(c,k,base,old.real,cfloat(c,base,1,l),l);
        cstore(c,&access,p,real,l);
        return ccomplex_temporary(c,&result,(CComplexPair){post?old.real:real,old.imag},l);
      }
      Type *calc = fe_is_bool(t) ? c->sint : t, *rhs = cpointer(t)
          ? c->i64 : calc;
      b = rhs->kind == TY_FLOAT ? cfloat(c,rhs,1,l) : cint(c,rhs,1,l);
      if (t->is_atomic||e->a->type->is_atomic)
      return catomic_update(c,e->a->type,calc,rhs,p,b,k,post,l);
      a = cfield_read(c,e->a,p);
      b = cbinary_values(c,k,t,rhs,a,b,t,l);
      if(e==c->guarded_nuw_step&&c->block){
        CirBlock *bb=&c->f->blocks[c->block-1];
        CirInst *i=bb->len?&bb->inst[bb->len-1]:NULL;
        if(i&&i->id==b&&i->op==CIR_ADD&&i->type.kind==CIR_INT&&
           i->type.bits==32&&i->type.flags==CIR_UNSIGNED)
          i->subop=CIR_ADD_GUARDED_U32_NUW;
      }
      b = cwrite(c,e->a,p,b);
      return post ? a : b;
    }
    case X_LAND : case X_LOR : case X_COND : {
      bool logical = e->kind != X_COND;
      if (!logical&&!e->integer&&(c->m->minmax_select||c->m->minmax_local_select)&&!c->f->ms_abi) {
        CV minmax = cminmax_select(c,e);
        if (minmax)return minmax;
      }
      if (!logical&&!e->integer&&c->m->inline_small&&e->a->kind==X_INT&&
       (fe_is_integer(t)||t->kind==TY_PTR)) {
        int truth = cstatic_truth(e->a);
        if (truth>=0&&cplain_dead_arm(truth?e->c:e->b,12))
        return cexpr(c,truth?e->b:e->c);
      }
      if (!logical && !e->integer && c->m->inline_small && t->kind==TY_VECTOR &&
          (t->size==16 || t->size==32) && !t->is_volatile && !t->is_atomic &&
          !t->address_space && e->a->type->bits <= 64) {
        int take=cvec_literal_truth(e->a);
        if (take>=0) {
          if (cvec_ordinary_arm(take?e->c:e->b)) {
            /* Keep the full-value snapshot: a later use must not observe a
             * subsequent store to the chosen operand's original storage. */
            CV dst=ctmp(c,t,l), chosen=cexpr(c,take?e->b:e->c);
            cstore(c,t,dst,chosen,l);
            return dst;
          }
        }
      }
      if (cshort_plain(e)) {
        (void)cexpr(c,e->a); /* left-side effects always execute */
        return cint(c,t,e->kind==X_LOR,l);
      }
      /* Each intermediate && / || result is already the C int 0 or 1.
       If its only consumer is the next logical operator, branch on the
       operands instead of materializing a temporary int and converting it
       back to bool at every join. Do not lower through a source-truth hint
       or prune a source subtree that may carry effects or an entry label. */
      if (logical && c->m->logical_value_chains && !e->source_truth &&
       (e->b->kind==X_LAND||e->b->kind==X_LOR) && !e->b->source_truth &&
       !cshort_plain(e->b)) {
        CV dst = ctmp(c,t,l);
        CB end = cblock(c);
        const Expr *q = e;
        while ((q->kind==X_LAND||q->kind==X_LOR)&&!q->source_truth&&!cshort_plain(q)) {
          bool either = q->kind == X_LOR;
          CB stop = cblock(c), rhs = cblock(c);
          ccondition(c,q->a,either?stop:rhs,either?rhs:stop,q->loc);
          cplace(c,stop,q->loc);
          cstore(c,t,dst,cint(c,t,either,q->loc),q->loc);
          cjump(c,end,q->loc);
          cplace(c,rhs,q->b->loc);
          q = q->b;
        }
        CV value = cexpr(c,q);
        value = ccast(c,q->type,value,c->boolean,q->loc);
        cstore(c,t,dst,ccast(c,c->boolean,value,t,q->loc),q->loc);
        cjump(c,end,q->loc);
        cplace(c,end,l);
        return cload(c,t,dst,l);
      }
      CB yes = cblock(c), no = cblock(c), end = cblock(c);
      /* A vector conditional produces a value. Merge full vectors in a
       promotable temporary instead of forcing both arms to have addresses. */
      bool vec = t->kind == TY_VECTOR && c->m->inline_small && !t->is_volatile
          &&
      (t->size == 16 || t->size == 32);
      bool record = csmall_record_cond(c,t,e);
      Type *slot = crecord(t) && !vec && !record ? c->ptr : t;
      CV dst = t->kind == TY_VOID ? 0 : ctmp(c,slot,l);
      /* In GNU a ?: b, the condition's value is also the true result. */
      a = 0;
      if (!logical&&e->integer) {
        a = cexpr(c,e->a);
        ctest_known(c,e->a,a,yes,no,l);
      } else ccondition(c,e->a,yes,no,l);
      cplace(c,yes,l);
      a = e->kind == X_LOR ? cint(c,t,1,l) : e->kind == X_COND
          && e->integer ? ccast(c,e->a->type,a,e->b->type,l) : cexpr(c,e->b);
      if (e->kind==X_LAND)a = ccast(c,c->boolean,ccast(c,e->b->type,a,c->boolean,l),t,l);
      if (t->kind!=TY_VOID)cstore(c,slot,dst,a,l);
      cjump(c,end,l);
      cplace(c,no,l);
      b = e->kind == X_LAND ? cint(c,t,0,l) : cexpr(c,logical?e->b:e->c);
      if (e->kind==X_LOR)b = ccast(c,c->boolean,ccast(c,e->b->type,b,c->boolean,l),t,l);
      if (t->kind!=TY_VOID)cstore(c,slot,dst,b,l);
      cjump(c,end,l);
      cplace(c,end,l);
      return (vec||record) ? dst : t->kind == TY_VOID ? 0 : cload(c,slot,dst,l);
    }
    case X_ABORT :
    /* Keep the true extern call: SIGABRT semantics and freestanding
       providers belong to the target runtime, not an AIR hardware trap. */
    ci(c,(CirInst){.op=CIR_CALL,.type=cir_type(t),.sym="abort",.loc=l});
    ctrap(c,l);
    cplace(c,cblock(c),l);
    return 0;
    case X_INVALID_LITERAL : fe_error(l,"invalid compound literal reached lowering");
    case X_BRANCHLESS_CHOICE : {
      CV cond = cexpr(c, e->a);
      cond = ccast(c, e->a->type, cond, c->boolean, l);
      CV tv = cexpr(c, e->b);
      CV fv = cexpr(c, e->c);
      return ci(c, (CirInst){.op = CIR_SELECT, .type = cir_type(t),
                           .a = tv, .b = fv, .yes = cond, .loc = l});
    }
    case X_SOURCE_UNREACHABLE :
    ci(c,(CirInst){.op=CIR_SOURCE_UNREACHABLE,.loc=l});
    c->ended = true;
    cplace(c,cblock(c),l);
    return 0;
    case X_UNREACHABLE :
    ci(c,(CirInst){.op=CIR_UNREACHABLE,.subop=e->integer?1:0,.loc=l});
    c->ended = true;
    cplace(c,cblock(c),l);
    return 0;
    default : fe_error(l,"unsupported expression kind %d in direct C IR",e->kind);
  }
}
