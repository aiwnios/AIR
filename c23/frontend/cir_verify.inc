static const char *const cir_op_names[] = {
  "param", "const", "fconst", "local", "symbol", "load", "store", "copy",
  "cast", "add", "sub", "mul", "div", "mod", "shl", "shr", "and", "or", "xor",
  "neg", "bnot", "eq", "ne", "lt", "le", "gt", "ge", "ptradd", "call", "jump",
  "branch", "return", "unreachable", "asm", "bit_intrinsic", "va_start",
  "va_copy", "va_end", "va_arg", "stack_save", "stack_restore", "vla_alloc",
  "atomic", "tls_addr", "overflow", "label_mark", "label_addr", "indirect_jump",
  "frame_address", "return_address", "alloca", "switch", "vector_cmp",
  "vector_movemask", "vector_shr_bytes", "x64_crc32", "gnu_setjmp",
  "gnu_longjmp", "vector_bitwise", "x64_bmi", "vector_movntdq", "x64_pause",
  "source_unreachable", "prefetch", "vector_lane", "vector_splat", "vector_mem",
  "vector_blendv", "select"
};

/* CIR has dense, stable opcode IDs. Retain the entire accepted range without
   fetching an unrelated diagnostic string for every verified instruction. */
enum {
  CIR_OP_NAMES = sizeof cir_op_names / sizeof *cir_op_names
};
_Static_assert (CIR_OP_NAMES == CIR_SELECT + 1, "CIR opcode names lost wire order");
static bool cir_op_known(CirOp op) {
  return (unsigned)op < CIR_OP_NAMES;
}
static const char *opname(CirOp op) {
  return cir_op_known(op) ? cir_op_names[op] : NULL;
}
static void check_value(const CirFn *f, CirId id, const CirInst *i) {
  if (!id || id >= f->next_id) fe_error(i->loc,"CIR: invalid value %u",id);
}
static void check_target(const CirFn *f, CirId id, const CirInst *i) {
  if (!id || id > f->len) fe_error(i->loc,"CIR: invalid branch target %u",id);
}
static bool ms_entry_cir_scalar(CirType t,bool result) {
  if (t.kind==CIR_AGG&&result&&t.abi==CIR_ABI_SSE128&&t.size==16)return true;
  if (t.kind==CIR_VOID)return result;
  if (t.kind==CIR_PTR)return t.bits == 64 && t.size == 8;
  if (t.kind==CIR_FLOAT)return (t.bits==32&&t.size==4)
      || (t.bits == 64 && t.size == 8);
  if (t.kind!=CIR_INT)return false;
  if (t.flags&CIR_BOOL)return t.size == 1;
  return t.bits == 8*t.size && (t.size == 1 || t.size == 2 || t.size == 4
      || t.size == 8);
}

void cir_verify_function(const CirFn *f) {
  if (f->ms_abi) {
    if (f->variadic||f->nparams>64||!ms_entry_cir_scalar(f->result,true))
    fe_error(f->loc,"unsupported ms_abi function signature");
    for (size_t p=0;p<f->nparams;p++)if (!ms_entry_cir_scalar(f->params[p],false))
    fe_error(f->loc,"unsupported ms_abi parameter ABI");
  }
  if (!f->len) fe_error((SrcLoc){0},"CIR: missing entry block in %s",f->name);
  bool gnu_setjmp = false;
  for (size_t n=0;n<f->len;++n) {
    const CirBlock *b = &f->blocks[n];
    if (!b->len || !terminator(b->inst[b->len-1].op))
    fe_error((SrcLoc){0},"CIR: unterminated block %zu in %s",n+1,f->name);
    for (size_t k=0;k<b->len;++k) {
      const CirInst *i = &b->inst[k];
      if (!cir_op_known(i->op)) fe_error(i->loc,"CIR: invalid opcode");
      if (i->op==CIR_CALL&&(i->call_flags&CIR_CALL_MUSTTAIL)&&
         (k+2!=b->len||b->inst[k+1].op!=CIR_RETURN||b->inst[k+1].a!=i->id))
      fe_error(i->loc,"musttail call must lead directly to its matching return");
      if (i->op==CIR_SOURCE_UNREACHABLE&&(i->type.kind!=CIR_VOID||
         i->id||i->a||i->b||i->imm||i->hi||i->call_flags))
      fe_error(i->loc,"CIR: malformed source unreachable terminator");
      if (f->ms_abi&&(i->op==CIR_RETURN_ADDRESS||
                     (i->op==CIR_FRAME_ADDRESS&&i->imm)||
                     i->op==CIR_GNU_SETJMP||
                     (i->op==CIR_CALL&&cir_returns_twice(i))))
      fe_error(i->loc,"ms_abi definition does not support caller-frame, return-address or returns-twice introspection");
      if (i->op==CIR_GNU_SETJMP||i->op==CIR_GNU_LONGJMP) {
        bool capture = i->op == CIR_GNU_SETJMP;
        gnu_setjmp |= capture;
        if (!i->a||i->b||i->imm||i->hi||
           cir_returns_twice(i)!=capture||
           (capture?(i->type.kind!=CIR_INT||i->type.bits!=32||k||n==0||
                     b->len!=2||b->inst[1].op!=CIR_JUMP):
                    (i->type.kind!=CIR_VOID||k+2!=b->len||
                     b->inst[k+1].op!=CIR_UNREACHABLE)))
        fe_error(i->loc,"CIR: malformed GNU non-local jump");
      }
      if (f->gnu_setjmp&&i->op==CIR_VLA_ALLOC)
      fe_error(i->loc,"GNU __builtin_setjmp is not supported in a function with a VLA");
      if (i->type.flags&CIR_SEG_MASK) {
        CirType t = i->type;
        if ((i->op!=CIR_LOAD&&i->op!=CIR_STORE) ||
           (t.flags&CIR_SEG_MASK)==CIR_SEG_MASK || (t.flags&CIR_ATOMIC) ||
           (t.kind!=CIR_INT&&t.kind!=CIR_PTR&&t.kind!=CIR_FLOAT) ||
           (t.size!=1&&t.size!=2&&t.size!=4&&t.size!=8) ||
           (t.kind==CIR_FLOAT&&t.size!=4&&t.size!=8) ||
           !i->a || (i->op==CIR_STORE&&!i->b))
        fe_error(i->loc,"CIR: malformed x86 named address space memory operation");
      }
      if (i->a) check_value(f,i->a,i);
      if (i->b) check_value(f,i->b,i);
      /* Common value and qualifier checks above apply to every instruction.
         Only the opcode's own structural checks can match from here on. */
      switch ((CirOp)i->op) {
        case CIR_VECTOR_CMP :
        case CIR_VECTOR_MOVEMASK :
        case CIR_VECTOR_SHR_BYTES :
        case CIR_VECTOR_BITWISE : {
          bool mask = i->op == CIR_VECTOR_MOVEMASK,
              cmp = i->op == CIR_VECTOR_CMP;
          bool bit = i->op == CIR_VECTOR_BITWISE;
          if (!i->a||!!i->b!=(cmp||bit)||
           (mask?(i->type.kind!=CIR_INT||i->type.bits!=32||(i->imm!=0&&i->imm!=32)):
                 (i->type.kind!=CIR_AGG||i->type.size!=16||i->imm>(bit?2:cmp?5:255))))
          fe_error(i->loc,"CIR: malformed native vector operation");
          break;
        }
        case CIR_VECTOR_MOVNTDQ :
        if (!i->a||!i->b||i->type.kind!=CIR_VOID||i->imm||i->hi)
        fe_error(i->loc,"CIR: malformed native non-temporal vector store");
        break;
        case CIR_VECTOR_LANE : {
          bool unary = i->imm == AIR_LANE_FSQRT || i->imm == AIR_LANE_PERMUTE_QWORDS ||
                       (!i->b && (i->imm == AIR_LANE_SHL || i->imm == AIR_LANE_SHR));
          if (!i->id||!i->a||!!i->b==unary||i->type.kind!=CIR_AGG||
           (i->type.size!=16&&i->type.size!=32)||
           !air_simd_lane_rr_valid((unsigned)i->imm,i->type.size,i->hi,i->type.size))
          fe_error(i->loc,"CIR: malformed native register-SSA vector lane op");
          break;
        }
        case CIR_VECTOR_SPLAT : {
          if (!i->id||!i->a||i->b||i->hi||i->type.kind!=CIR_AGG||
           (i->type.size!=16&&i->type.size!=32&&i->type.size!=64)||
           (i->imm!=1&&i->imm!=2&&i->imm!=4&&i->imm!=8)||
           (i->type.size==64&&i->imm!=4&&i->imm!=8))
          fe_error(i->loc,"CIR: malformed native vector splat op");
          break;
        }
        case CIR_VECTOR_MEM : {
          bool load = i->id != 0;
          if (!i->a||i->imm>1||
           (load?(i->b||i->hi||i->type.kind!=CIR_AGG||(i->type.size!=16&&i->type.size!=32&&i->type.size!=64)):
                 (!i->b||i->type.kind!=CIR_VOID||(i->hi!=16&&i->hi!=32&&i->hi!=64))))
          fe_error(i->loc,"CIR: malformed native vector memory op");
          break;
        }
        case CIR_VECTOR_BLENDV : {
          if (!i->id||!i->a||!i->b||!i->call||i->call->nargs!=1||!i->call->args[0]||
           i->type.kind!=CIR_AGG||i->type.size!=32||(i->subop!=4&&i->subop!=8))
          fe_error(i->loc,"CIR: malformed native vector blendv op");
          check_value(f,i->call->args[0],i);
          break;
        }
        case CIR_SELECT : {
          if (!i->id||!i->a||!i->b||!i->yes||i->subop>CIR_SELECT_COSTED||
           (i->subop==CIR_SELECT_COSTED&&i->type.kind!=CIR_INT)||
           (i->type.kind!=CIR_INT&&i->type.kind!=CIR_FLOAT&&i->type.kind!=CIR_PTR))
          fe_error(i->loc,"CIR: malformed select operation");
          check_value(f,i->yes,i);
          break;
        }
        case CIR_X64_CRC32 :
        if (!(f->x64_isa&FE_X64_CRC32)||!i->a||!i->b||i->type.kind!=CIR_INT||
          !(i->type.flags&CIR_UNSIGNED)||i->type.bits!=(i->imm==8?64:32)||
          (i->imm!=1&&i->imm!=2&&i->imm!=4&&i->imm!=8))
        fe_error(i->loc,"CIR: malformed or unguarded x86 crc32 operation");
        break;
        case CIR_PREFETCH :
        if (i->type.kind!=CIR_VOID||i->id||!i->a||i->b||
                                i->imm>7||i->hi||i->call_flags)
        fe_error(i->loc,"CIR: malformed prefetch operation");
        break;
        case CIR_X64_PAUSE :
        if (i->type.kind!=CIR_VOID||i->id||i->a||i->b||
                               i->imm||i->hi||i->call_flags)
        fe_error(i->loc,"CIR: malformed x86 pause operation");
        break;
        case CIR_X64_BMI : {
          unsigned width = air_x64_bmi_width((unsigned)i->imm),
              op = air_x64_bmi_operation((unsigned)i->imm);
          bool unary = op == AIR_BMI_TZCNT;
          if (i->imm>255||op<AIR_BMI_TZCNT||op>AIR_BMI_PEXT||
           !(f->x64_isa&(op<=AIR_BMI_BEXTR?FE_X64_BMI:FE_X64_BMI2))||
           !i->a||!!i->b==unary||i->type.kind!=CIR_INT||!(i->type.flags&CIR_UNSIGNED)||
           i->type.bits!=width*8||(width!=4&&width!=8&&!(unary&&width==2)))
          fe_error(i->loc,"CIR: malformed or unguarded x86 bmi operation");
          break;
        }
        case CIR_PARAM :
        if (i->imm>=f->nparams)
        fe_error(i->loc,"CIR: invalid parameter");
        break;
        case CIR_JUMP :
        check_target(f,i->yes,i);
        break;
        case CIR_BRANCH :
        check_target(f,i->yes,i);
        check_value(f,i->a,i);
        check_target(f,i->no,i);
        break;
        case CIR_LABEL_MARK : {
          const char *sym = i->sym;
          if (k||i->id||i->type.kind!=CIR_VOID||!sym||strncmp(sym,".Lc23_label.",12)||
           sym[strspn(sym,".Lc23_label0123456789abcdef")])
          fe_error(i->loc,"CIR: malformed assembler label marker");
          break;
        }
        case CIR_LABEL_ADDR : {
          check_target(f,i->yes,i);
          if (i->type.kind!=CIR_PTR)fe_error(i->loc,"CIR: malformed label address");
          break;
        }
        case CIR_INDIRECT_JUMP :
        check_value(f,i->a,i);
        break;
        case CIR_SWITCH : {
          check_value(f,i->a,i);
          const CirSwitch *d = i->dispatch;
          if (!d||!d->cases||!d->count||i->b)
          fe_error(i->loc,"CIR: malformed switch");
          check_target(f,d->fallback,i);
          uint64_t prev = 0;
          for (size_t n=0;n<d->count;n++) {
            const CirSwitchCase *cs = d->cases+n;
            uint64_t start = cir_switch_order(cs->key);
            if (cs->span>UINT64_MAX-start||(n&&start<=prev))
            fe_error(i->loc,"CIR: unordered or overlapping switch cases");
            prev = start+cs->span;
            check_target(f,cs->target,i);
          }
          break;
        }
        case CIR_FRAME_ADDRESS :
        case CIR_RETURN_ADDRESS :
        if (i->type.kind!=CIR_PTR||i->a||i->b||i->imm>UINT_MAX)
        fe_error(i->loc,"CIR: malformed frame address operation");
        break;
        case CIR_RETURN :
        if ((i->a!=0)!=(f->result.kind!=CIR_VOID))
        fe_error(i->loc,"CIR: inconsistent return value");
        break;
        case CIR_BIT_INTRINSIC : {
          check_value(f,i->a,i);
          if (i->imm<FE_BIT_CTZ||i->imm>FE_BIT_BSR64||i->type.kind!=CIR_INT||i->b)
          fe_error(i->loc,"CIR: malformed bit intrinsic");
          break;
        }
        case CIR_VA_ARG : {
          check_value(f,i->a,i);
          if (i->type.kind!=CIR_PTR||!i->va_type||i->va_type->kind==CIR_VOID)
          fe_error(i->loc,"CIR: malformed va_arg");
          break;
        }
        case CIR_VA_START :
        case CIR_VA_COPY :
        case CIR_VA_END : {
          check_value(f,i->a,i);
          if (i->op==CIR_VA_COPY)check_value(f,i->b,i);
          if (i->op==CIR_VA_START&&!f->variadic)fe_error(i->loc,"va_start in non-variadic function");
          break;
        }
        case CIR_TLS_ADDR :
        if (!i->sym||i->type.kind!=CIR_PTR||i->a||i->b)
        fe_error(i->loc,"CIR: malformed TLS address");
        break;
        case CIR_STACK_SAVE :
        if (i->type.kind!=CIR_PTR||i->a||i->b)
        fe_error(i->loc,"CIR: malformed dynamic stack mark");
        break;
        case CIR_STACK_RESTORE :
        if (i->type.kind!=CIR_VOID||!i->a||i->b)
        fe_error(i->loc,"CIR: malformed dynamic stack restore");
        break;
        case CIR_VLA_ALLOC :
        if (i->type.kind!=CIR_PTR||!i->a||i->b||!i->hi||(i->hi&(i->hi-1))||i->hi>INT_MAX)
        fe_error(i->loc,"CIR: malformed variable local");
        break;
        case CIR_ALLOCA :
        if (i->type.kind!=CIR_PTR||!i->a||i->b||!f->has_alloca)
        fe_error(i->loc,"CIR: malformed function-lifetime stack allocation");
        break;
        case CIR_OVERFLOW : {
          const CirCall *oc = i->call;
          if (!i->a||!i->b||!oc||oc->nargs!=1||!oc->args||!oc->arg_types||
           oc->arg_types[0].kind!=CIR_INT||!oc->arg_types[0].bits||oc->arg_types[0].bits>128||
           !(i->type.flags&CIR_BOOL)||i->subop>C_OV_MUL)
          fe_error(i->loc,"CIR: malformed integer overflow operation");
          check_value(f,oc->args[0],i);
          break;
        }
        case CIR_ATOMIC_OP : {
          bool fence = i->imm == C_ATOMIC_THREAD_FENCE
              || i->imm == C_ATOMIC_SIGNAL_FENCE;
          if (i->imm>C_ATOMIC_SIGNAL_FENCE || (!!i->hi != (i->imm==C_ATOMIC_COMPARE)) ||
           (!fence&&!i->a) || (fence&&(i->type.kind!=CIR_VOID||i->a||i->b)) ||
           (!fence&&((i->imm==C_ATOMIC_LOAD)==!!i->b)))
          fe_error(i->loc,"CIR: malformed atomic operation");
          if (i->hi)check_value(f,(CirId)i->hi,i);
          break;
        }
        case CIR_ASM : {
          const CirAsm *a = i->asm_data;
          if (!a || !a->text || a->nops>30 || (a->nops && !a->ops) ||
            a->labels.len>30 || a->label_spellings.len!=a->labels.len)
          fe_error(i->loc,"CIR: malformed inline assembler");
          if (a->labels.len ? (!a->extended || !i->id || i->type.kind!=CIR_INT ||
                            i->type.bits!=32 || !(i->type.flags&CIR_UNSIGNED))
                         : (i->id || i->type.kind!=CIR_VOID))
          fe_error(i->loc,"CIR: malformed inline assembler successor selector");
          bool saw_input = false;
          for (size_t j=0;j<a->nops;j++) {
            const CirAsmOperand *op = a->ops+j;
            if (!op->constraint || !*op->constraint || (op->output && (saw_input || (!op->address&&!op->stack_pointer))))
            fe_error(i->loc,"CIR: invalid asm operand");
            saw_input |= !op->output;
            if (op->stack_pointer) {
              if (op->type.bits!=64||op->address||op->value||op->integer_const||op->fixed_register||
               strcmp(op->constraint,op->output?"+r":"r"))
              fe_error(i->loc,"CIR: invalid architectural stack pointer operand");
              continue;
            }
            if (op->address) check_value(f,op->address,i);
            if (op->value) check_value(f,op->value,i);
            if (op->symbol&&(op->output||op->fixed_register||op->address||op->value||
             op->integer_const||strcmp(op->constraint,"i")))
            fe_error(i->loc,"CIR: malformed symbolic asm operand");
            if (!op->address && !op->value && !op->integer_const && !op->symbol)
            fe_error(i->loc,"CIR: asm operand has no value or address");
          }
          break;
        }
        case CIR_CALL : {
          size_t nargs = cir_nargs(i), nfixed = cir_nfixed(i);
          if (nfixed>nargs||(!cir_variadic(i)&&nfixed))
          fe_error(i->loc,"CIR: invalid fixed arguments on variadic call");
          if (!i->sym) check_value(f,i->a,i);
          for (size_t a=0;a<nargs;++a) check_value(f,i->call->args[a],i);
          break;
        }
        default : break;
      }
    }
  }
  if (gnu_setjmp!=f->gnu_setjmp)fe_error(f->loc,"CIR: inconsistent GNU setjmp metadata");
}
void cir_verify(const CirModule *m) {
  for (size_t j=0;j<m->nvisibility;j++) {
    const CirVisibility *v = &m->visibility[j];
    if (!v->name||!*v->name||v->visibility<=FE_VIS_NONE||v->visibility>FE_VIS_PROTECTED)
    fe_error((SrcLoc){0},"CIR: malformed ELF symbol visibility");
  }
  for (size_t j=0;j<m->nlinks;j++) {
    const CirLink *l = &m->links[j];
    if (!l->name||!*l->name||(l->internal&&l->weak)||
       (l->target?(!*l->target||!strcmp(l->name,l->target)):!l->weak))
    fe_error((SrcLoc){0},"CIR: malformed ELF linkage declaration");
  }
  for (size_t j=0;j<m->ndata;++j) {
    const CirData *d = &m->data[j];
    if (!d->name || !d->align || (d->align & (d->align-1)))
    fe_error((SrcLoc){0},"CIR: malformed global object");
    for (size_t n=0;n<d->nrelocs;++n) {
      const CirReloc *r = &d->relocs[n];
      if (!r->symbol || (r->width!=1 && r->width!=2 && r->width!=4 && r->width!=8) ||
          r->offset>d->size || r->width>d->size-r->offset)
      fe_error((SrcLoc){0},"CIR: malformed relocation in %s",d->name);
    }
  }
  for (size_t j=0;j<m->len;++j)
  cir_verify_function(m->fns[j]);
}
