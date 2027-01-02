/* AIR 3 assembler and mutable virtual registers over AIR's block-local SSA.
 * Included by text.c. No runtime or backend dependency on this syntax. */
enum { REG_NAME = 48, REG_TOKENS = MAX_ARGS * 3 + 10 };
#define NO_VALUE ((unsigned)-1)

typedef struct {
  char name[REG_NAME];
  unsigned block;
} TextLabel;

typedef struct {
  char reg[MAX_SLOTS][REG_NAME];
  TextLabel label[MAX_LABELS];
  unsigned nlabels;
  unsigned current[MAX_SLOTS];
  unsigned short label_ref[FULL_MAX_BLOCKS]; /* label index + 1; zero = exact target */
  unsigned char param_slot[MAX_ARGS]; /* slot index + 1 for named parameters */
  uint64_t dirty;
  uint64_t named;
} RegisterText;

static int name_ok(const char *s) {
  return strlen(s) < REG_NAME && ident(s);
}

static int register_type(const char *s, AirType *t) {
  static const struct { const char *name; AirType type; } names[] = {
    {".s8",AIR_I8},{".u8",AIR_U8},{".s16",AIR_I16},{".u16",AIR_U16},
    {".s32",AIR_I32},{".u32",AIR_U32},{".s64",AIR_I64},{".u64",AIR_U64},
    {".f32",AIR_F32},{".f64",AIR_F64},{".pred",AIR_BOOL},
  };
  for (unsigned i=0;i<AIR_ARRAY_COUNT(names);i++)
    if (word(s,names[i].name)) { *t=names[i].type; return 1; }
  return 0;
}

static int register_literal(const char *s, AirType t, uint64_t *bits) {
  int hex=s[0]=='0' && (s[1]=='x' || s[1]=='X');
  if (air_is_float_type(t))
    return hex && literal(s,AIR_U64,bits) && (t!=AIR_F32 || *bits<=UINT32_MAX);
  unsigned n=air_int_width(t);
  if (!n || n==64) return literal(s,t,bits);
  int sign=air_int_signed(t);
  if (!literal(s,sign ? AIR_I64 : AIR_U64,bits)) return 0;
  uint64_t mask=(UINT64_C(1)<<n)-1;
  if (!hex && sign) {
    int64_t bound=INT64_C(1)<<(n-1);
    if ((int64_t)*bits < -bound || (int64_t)*bits >= bound) return 0;
  } else if (*bits>mask) return 0;
  *bits &= mask;
  return 1;
}

static unsigned reg_id(const Program *p, const RegisterText *a, const char *s) {
  if (*s != '%') return NO_VALUE;
  for (unsigned i=0;i<p->f.nvars;i++)
    if (word(s+1,a->reg[i])) return i;
  return NO_VALUE;
}

static int declare_reg(Program *p, RegisterText *a, const char *s, AirType t) {
  if (*s != '%' || !name_ok(s+1) || p->f.nvars == MAX_SLOTS || reg_id(p,a,s) != NO_VALUE)
    return 0;
  unsigned i = p->f.nvars++;
  strcpy(a->reg[i],s+1);
  a->named |= UINT64_C(1)<<i;
  p->f.vars[i].type = t;
  return 1;
}

static unsigned add_value(Program *p, AirValue v) {
  if (!room_value(p)) return NO_VALUE;
  unsigned i = p->f.nv++;
  v.line = (int)p->line;
  p->f.v[i] = v;
  return i;
}

static int start_block(Program *p, RegisterText *a) {
  if (!room_block(p)) return 0;
  unsigned bk = p->f.nb++;
  p->f.block[bk] = (AirBlock){.start=p->f.nv};
  air_block_set_line(&p->f, bk, (int)p->line);
  p->sealed = 0;
  a->dirty = 0;
  for (unsigned i=0;i<MAX_SLOTS;i++) a->current[i] = NO_VALUE;
  return 1;
}

static int seal_block(Program *p, RegisterText *a, AirExit exit,
                      unsigned value, unsigned target) {
  /* No architectural register state is observed at a return. */
  for (unsigned i=0;exit != AIR_RET && i<p->f.nvars;i++)
    if ((a->dirty & (UINT64_C(1) << i)) &&
        add_value(p,(AirValue){.op=AIR_VSET,.type=p->f.vars[i].type,
                             .imm=i,.a=a->current[i]}) == NO_VALUE)
      return 0;
  AirBlock *b = &p->f.block[p->f.nb-1];
  b->end = p->f.nv;
  b->exit = exit;
  b->target = target;
  b->result = value;

  p->sealed = 1;
  return 1;
}

static unsigned reg_read(Program *p, RegisterText *a, const char *s, AirType t) {
  if (*s == '%') {
    unsigned i = reg_id(p,a,s);
    if (i == NO_VALUE || t != p->f.vars[i].type) return NO_VALUE;
    if (a->current[i] == NO_VALUE)
      a->current[i] = add_value(p,(AirValue){.op=AIR_VGET,.type=t,.imm=i});
    return a->current[i];
  }
  uint64_t imm;
  if (!register_literal(s,t,&imm)) return NO_VALUE;
  return add_value(p,(AirValue){.op=AIR_IMM,.type=t,.imm=imm});
}

static unsigned text_label(RegisterText *a, const char *s) {
  if (!name_ok(s)) return NO_VALUE;
  for (unsigned i=0;i<a->nlabels;i++)
    if (word(s,a->label[i].name)) return i;
  if (a->nlabels == MAX_LABELS) return NO_VALUE;
  unsigned i = a->nlabels++;
  strcpy(a->label[i].name,s);
  a->label[i].block = NO_VALUE;
  return i;
}

static const char *func_decl(Program *p, RegisterText *a, int n, char **w) {
  if (n<3 || !word(w[0],"fn") || !ident(w[1]) || !full_type(w[2],&p->ret))
    return "expected fn NAME RETURN_TYPE [TYPE [%param] ...]";
  for (int i=3;i<n;) {
    unsigned j=p->f.argc;
    AirType t;
    if (j==MAX_ARGS || !full_type(w[i++],&t)) return "invalid parameter type or count";
    if (i<n && *w[i]=='%') {
      if (!declare_reg(p,a,w[i++],t)) return "invalid or duplicate parameter register";
      a->param_slot[j]=(unsigned char)p->f.nvars;
    }
    p->f.param_f64[j]=air_is_float_type(t); p->params[j]=t; p->f.argc++;
  }
  p->name = malloc(strlen(w[1])+1);
  if (!p->name) return "out of memory";
  strcpy(p->name,w[1]);
  p->signature = 1;
  p->f.ret_f64 = air_is_float_type(p->ret);
  return NULL;
}

static int start_code(Program *p, RegisterText *a) {
  if (p->f.nb) return 1;
  if (!start_block(p,a)) return 0;
  for (unsigned i=0;i<p->f.argc;i++) {
    if (!a->param_slot[i]) continue;
    unsigned slot=a->param_slot[i]-1;
    unsigned id = add_value(p,(AirValue){.op=AIR_ARG,.type=p->params[i],.imm=i});
    if (id == NO_VALUE) return 0;
    a->current[slot] = id;
    a->dirty |= UINT64_C(1) << slot;
  }
  return 1;
}

/* Literal opcode escape backed by the same spelling table as C, with named
 * result/sources. A/B/C have no implicit conversion; 0 in unused positions.
 * An explicit AUX and IMM preserve operation-specific metadata exactly. */
static const char *literal_register_op(Program *p, RegisterText *r, int n, char **w) {
  AirType t;
  char *suffix=strrchr(w[0],'.');
  if (suffix==w[0]+2 || !register_type(suffix,&t)) return "expected ir.OPCODE.TYPE";
  *suffix=0;
  unsigned op=0;
  while (op<AIR_OP_COUNT && !word(w[0]+3,air_opcode_name((AirOp)op))) op++;
  if (op==AIR_OP_COUNT) return "unknown opcode";
  if (n!=13 || !word(w[2],",") || !word(w[4],",") || !word(w[6],",") ||
      !word(w[8],",") || !word(w[10],",")) return "expected ir.OP.TYPE DST, A, B, C, AUX, IMM;";
  unsigned d=reg_id(p,r,w[1]);
  if (!word(w[1],"_") && (d==NO_VALUE || p->f.vars[d].type!=t)) return "destination type mismatch";
  AirValue v={.op=(AirOp)op,.type=t};
  if (!signed_aux(w[9],&v.aux) || !literal(w[11], *w[11]=='-'?AIR_I64:AIR_U64,&v.imm))
    return "invalid AUX or IMM";
  if (v.op==AIR_STORE && air_mem_is_volatile(&v) && d!=NO_VALUE)
    return "volatile store has no result";
  if ((v.op==AIR_VSET || v.op==AIR_VGET) && v.imm<MAX_SLOTS && (r->named&(UINT64_C(1)<<v.imm)))
    return "numeric slot access requires an anonymous slot";
  int arity=air_mode_arity(v.op, v.aux);
  if (v.op==AIR_CALL) {
    if ((unsigned)v.aux>=p->f.ncalls) return "invalid call metadata index";
    arity=!p->f.calls[v.aux].is_short;
  }
  unsigned *fields[]={&v.a,&v.b,&v.c};
  for (int j=0;j<3;j++) {
    const char *src=w[3+2*j];
    if (j>=arity) {
      if (!word(src,"0")) return "unused operand field must be 0";
      continue;
    }
    unsigned slot=reg_id(p,r,src);
    if (slot==NO_VALUE) return "expected a declared source register";
    AirType st=p->f.vars[slot].type;
    /* Arithmetic operands use their operation width, unlike e.g. load (addr)
     * and select (predicate plus two payloads). Explicit copy converts width. */
    if (((v.op>=AIR_ADD && v.op<=AIR_SAR) || (v.op>=AIR_FADD && v.op<=AIR_FSQRT) ||
         v.op==AIR_NEG || v.op==AIR_BNOT || (v.op==AIR_SELECT && j!=0)) && st!=t)
      return "source width/type mismatch";
    *fields[j]=reg_read(p,r,src,st);
    if (*fields[j]==NO_VALUE) return "too many values";
  }
  if ((v.op>=AIR_ADD && v.op<=AIR_SAR && !air_int_width(t) &&
       !(t==AIR_BOOL && (v.op==AIR_AND || v.op==AIR_OR || v.op==AIR_XOR))) ||
      (v.op>=AIR_FADD && v.op<=AIR_FSQRT && !air_is_float_type(t)))
    return "wrong opcode type";
  unsigned result=add_value(p,v);
  if (result==NO_VALUE) return "too many values";
  if (d!=NO_VALUE) {
    if (v.op==AIR_VSET) return "vset has no result";
    r->current[d]=result; r->dirty|=UINT64_C(1)<<d;
  }
  return NULL;
}

static const char *write_register(Program *p, RegisterText *r, unsigned dst, AirValue v) {
  unsigned id=add_value(p,v);
  if (id==NO_VALUE) return "too many values";
  if (dst!=NO_VALUE) {
    r->current[dst]=id;
    r->dirty |= UINT64_C(1)<<dst;
  }
  return NULL;
}

static const char *named_call(Program *p, RegisterText *r, int n, char **w) {
  AirFunction *f=&p->f;
  AirType t;
  if (!register_type(w[0]+4,&t) || n<5 || !(n&1) || (n-5)/2>MAX_ARGS)
    return "expected call.TYPE DST, TARGET[, ARG ...];";
  for (int i=2;i<n-1;i+=2)
    if (!word(w[i],",")) return "expected comma between call operands";
  unsigned dst=reg_id(p,r,w[1]);
  if (!word(w[1],"_") && (dst==NO_VALUE || f->vars[dst].type!=t))
    return "call result register type mismatch";
  unsigned target=reg_read(p,r,w[3],AIR_U64), count=(unsigned)(n-5)/2;
  if (target==NO_VALUE) return "call target must be a .u64 pointer";
  if (f->ncalls==FULL_MAX_VALUES || count>FULL_MAX_VALUES-f->ncall_args)
    return "too many calls or call arguments";
  AirCallArg args[MAX_ARGS];
  for (unsigned j=0;j<count;j++) {
    const char *src=w[5+2*j];
    unsigned slot=reg_id(p,r,src);
    if (slot==NO_VALUE) return "call arguments must be declared registers";
    AirType ty=f->vars[slot].type;
    unsigned arg=reg_read(p,r,src,ty);
    if (arg==NO_VALUE) return "too many values";
    args[j]=(AirCallArg){.val=arg,.is_f64=(uint8_t)air_is_float_type(ty)};
  }
  if (!f->calls) {
    f->calls=calloc(FULL_MAX_VALUES,sizeof *f->calls);
    if (!f->calls) return "out of memory";
    f->callcap=FULL_MAX_VALUES;
  }
  if (count && !f->call_args) {
    f->call_args=calloc(FULL_MAX_VALUES,sizeof *f->call_args);
    if (!f->call_args) return "out of memory";
    f->call_argcap=FULL_MAX_VALUES;
  }
  const unsigned first=f->ncall_args;
  if (count) memcpy(f->call_args+first,args,count*sizeof *args);
  f->ncall_args+=count;
  unsigned i=f->ncalls++;
  f->calls[i]=(AirCall){.arg_start=first,.nargs=count,
                       .ret_f64=air_is_float_type(t),.short_data_idx=-1};
  return write_register(p,r,dst,(AirValue){.op=AIR_CALL,.type=t,.a=target,.aux=(int)i});
}

static const char *named_convert(Program *p, RegisterText *r, int n, char **w) {
  AirType from,to;
  char *suffix=strrchr(w[0],'.');
  if (suffix==w[0]+3 || !register_type(suffix,&from) || !air_int_width(from))
    return "expected cvt.DST_TYPE.SRC_TYPE DST, SRC;";
  *suffix=0;
  if (!register_type(w[0]+3,&to) || !air_int_width(to) || n!=5 || !word(w[2],","))
    return "expected cvt.DST_TYPE.SRC_TYPE DST, SRC;";
  unsigned dst=reg_id(p,r,w[1]), val=reg_read(p,r,w[3],from);
  if (dst==NO_VALUE || p->f.vars[dst].type!=to || val==NO_VALUE)
    return "conversion operand type mismatch";
  return write_register(p,r,dst,(AirValue){.op=AIR_COPY,.type=to,.a=val});
}

static const char *named_memory(Program *p, RegisterText *r, int n, char **w, int store) {
  AirType t;
  const char *suffix = w[0]+2;
  int marked = !strncmp(suffix,".volatile.",10);
  if (marked) {
    if (p->version != AIR_TEXT_V3_1)
      return "volatile memory mode requires explicit 'air 3.1'";
    suffix += 9; /* Keep the leading dot of the remaining type suffix. */
  }
  if (!register_type(suffix,&t) || n!=5 || !word(w[2],",") || t==AIR_BOOL)
    return "expected ld.TYPE DST, ADDR; or st.TYPE ADDR, SRC; (optional .volatile in AIR 3.1)";
  unsigned bits=air_is_float_type(t) ? (t==AIR_F32 ? 32 : 64) : air_int_width(t);
  unsigned addr=reg_read(p,r,w[store ? 1 : 3],AIR_U64);
  if (addr==NO_VALUE) return "memory address must be .u64";
  int mode=(int)(bits/8) | (air_is_float_type(t) ? 32 : 0) |
           (marked ? AIR_MEM_VOLATILE : 0);
  if (store) {
    unsigned src=reg_read(p,r,w[3],t);
    if (src==NO_VALUE) return "store source type mismatch";
    return write_register(p,r,NO_VALUE,(AirValue){.op=AIR_STORE,.type=AIR_U64,
                                                .a=addr,.b=src,.aux=mode});
  }
  unsigned dst=reg_id(p,r,w[1]);
  if (!(marked && word(w[1],"_")) &&
      (dst==NO_VALUE || p->f.vars[dst].type!=t)) return "load destination type mismatch";
  if (air_int_signed(t)) mode|=16;
  return write_register(p,r,dst,(AirValue){.op=AIR_LOAD,.type=t,.a=addr,.aux=mode});
}

static const char *named_cas(Program *p, RegisterText *r, int n, char **w) {
  AirType t;
  if (!register_type(w[0]+8,&t) || !air_int_width(t) || air_int_signed(t) ||
      n!=9 || !word(w[2],",") || !word(w[4],",") || !word(w[6],","))
    return "expected atom.cas.UWIDTH DST, ADDR, EXPECTED, REPLACEMENT;";
  unsigned dst=reg_id(p,r,w[1]), addr=reg_read(p,r,w[3],AIR_U64);
  unsigned expected=reg_read(p,r,w[5],t), replacement=reg_read(p,r,w[7],t);
  if (dst==NO_VALUE || p->f.vars[dst].type!=AIR_U64 || addr==NO_VALUE ||
      expected==NO_VALUE || replacement==NO_VALUE) return "CAS operand type mismatch";
  return write_register(p,r,dst,(AirValue){.op=AIR_ATOMIC_CAS,.type=AIR_U64,
      .a=addr,.b=expected,.c=replacement,.aux=(int)air_int_width(t)/8});
}

static const char *named_switch(Program *p, RegisterText *r, int n, char **w) {
  AirFunction *f=&p->f;
  AirType t;
  if (!register_type(w[0]+6,&t) || (air_int_width(t)!=64 && t!=AIR_BOOL) ||
      n<9 || (n-5)%4 || !word(w[2],","))
    return "expected switch.TYPE KEY, DEFAULT, NUMBER: LABEL[, ...];";
  unsigned key=reg_read(p,r,w[1],t);
  unsigned def=text_label(r,w[3]), count=(unsigned)(n-5)/4, first=f->nswitch_cases;
  if (key==NO_VALUE || def==NO_VALUE) return "invalid switch selector or default label";
  if (f->nswitches==FULL_MAX_VALUES || count>FULL_MAX_VALUES-first ||
      !air_switch_reserve(f,f->nswitches+1,first+count)) return "too many switches or out of memory";
  for (unsigned i=0;i<count;i++) {
    unsigned j=4+4*i;
    uint64_t lo,hi;
    char *end=strstr(w[j+1],"..");
    if (end) { *end=0; end+=2; }
    unsigned dst=text_label(r,w[j+3]);
    AirType lit=t==AIR_BOOL ? AIR_BOOL : *w[j+1]=='-' ? AIR_I64 : AIR_U64;
    if (!word(w[j],",") || !word(w[j+2],":") ||
        !literal(w[j+1],lit,&lo) || dst==NO_VALUE) return "invalid switch case";
    hi=lo;
    if (end && !literal(end,t==AIR_BOOL ? AIR_BOOL : *end=='-' ? AIR_I64 : AIR_U64,&hi))
      return "invalid switch range";
    if (air_switch_order(hi)<air_switch_order(lo) ||
        (i && air_switch_order(lo)<=air_switch_order(f->switch_cases[first+i-1].key+
                                                      f->switch_cases[first+i-1].span)))
      return "switch cases must be disjoint and sorted";
    f->switch_cases[first+i]=(AirSwitchCase){lo,FULL_MAX_BLOCKS+dst,hi-lo};
  }
  f->nswitch_cases+=count;
  unsigned ix=f->nswitches++;
  f->switches[ix]=(AirSwitch){first,count,FULL_MAX_BLOCKS+def};
  return seal_block(p,r,AIR_SWITCH,key,ix) ? NULL : "too many values";
}

static const char *register_statement(Program *p, RegisterText *a, int n, char **w) {
  /* Older producers still emit the optional version marker. Hand-written
   * assembly starts at fn, which is also the only function declaration. */
  if (!p->signature && !p->version && word(w[0],"air")) {
    if (n != 2) return "invalid version marker; expected 'air 3' or 'air 3.1'";
    if (word(w[1],"3")) p->version = AIR_TEXT_V3;
    else if (word(w[1],"3.1")) p->version = AIR_TEXT_V3_1;
    else return "invalid version marker; expected 'air 3' or 'air 3.1'";
    return NULL;
  }
  if (!p->signature) return func_decl(p,a,n,w);
  if (word(w[0],"slot")) {
    if (n!=2 || p->f.nb || p->f.nvars==MAX_SLOTS || !full_type(w[1],&p->f.vars[p->f.nvars].type))
      return "expected slot TYPE before blocks";
    p->f.nvars++;
    return NULL;
  }
  if (word(w[0],"block")) {
    unsigned id;
    if (n!=2 || !number(w[1],FULL_MAX_BLOCKS,&id) || id!=p->f.nb || (id && !p->sealed))
      return "expected next block number after a terminator";
    return (id ? start_block(p,a) : start_code(p,a)) ? NULL : "too many blocks or values";
  }
  if (word(w[0],".reg")) {
    AirType t;
    if (p->f.nb || n < 4 || (n & 1) || !register_type(w[1],&t) || !word(w[n-1],";"))
      return "expected '.reg .TYPE %reg[, %reg ...];' before code";
    for (int i=2;i<n-1;i+=2)
      if (!declare_reg(p,a,w[i],t) || (i+2 < n && !word(w[i+1],",")))
        return "invalid or duplicate register declaration";
    return NULL;
  }
  if (n==2 && word(w[1],":")) {
    unsigned i=text_label(a,w[0]);
    if (i==NO_VALUE || a->label[i].block!=NO_VALUE) return "invalid or duplicate label";
    if ((!p->f.nb && !start_code(p,a)) ||
        (!p->sealed && !seal_block(p,a,AIR_NEXT,0,0)) || !start_block(p,a))
      return "too many blocks or values";
    a->label[i].block=p->f.nb-1;
    return NULL;
  }
  if (!word(w[n-1],";")) {
    if (!p->f.nb) return full_meta(p,n,w);
    if (p->sealed) return "expected a block";
    if (isdigit((unsigned char)*w[0])) {
      const char *err=full_value(p,n,w);
      if (err) return err;
      AirValue *v=&p->f.v[p->f.nv-1];
      if ((v->op==AIR_VSET || v->op==AIR_VGET) && v->imm<MAX_SLOTS &&
          (a->named & (UINT64_C(1)<<v->imm)))
        return "use a named register directly; numeric slot access requires an anonymous slot";
      return NULL;
    }
    for (unsigned i=0;i<AIR_EXIT_COUNT;i++) if (word(w[0],air_exit_name((AirExit)i))) {
      AirExit exit=(AirExit)i;
      int value=air_exit_has_value(exit), target=exit==AIR_JMP || exit==AIR_JNZ || exit==AIR_SWITCH;
      unsigned v=0,dst=0,dst_false=0;
      int has_false = (exit == AIR_JNZ && n == 1 + value + target + 1);
      if ((n!=1+value+target && !has_false) || (value && !operand(p,w[1],&v)) ||
          (target && !number(w[1+value],FULL_MAX_BLOCKS,&dst)) ||
          (has_false && !number(w[2+value],FULL_MAX_BLOCKS,&dst_false)))
        return "bad terminator operands";
      if (!seal_block(p,a,exit,v,dst)) return "too many values";
      if (has_false) air_block_set_jnz_false(&p->f.block[p->f.nb - 1], dst_false);
      return NULL;
    }
    return "expected an AIR record or ';' after register instruction";
  }
  if (!start_code(p,a) || (p->sealed && !start_block(p,a))) return "too many blocks or values";
  if (word(w[0],"ret")) {
    unsigned v;
    if (n != 3 || (v = reg_read(p,a,w[1],p->ret)) == NO_VALUE)
      return "ret needs a register or literal matching the return type";
    return seal_block(p,a,AIR_RET,v,0) ? NULL : "too many values";
  }
  if (word(w[0],"bra") || word(w[0],"@")) {
    unsigned target, pred = 0;
    int conditional = word(w[0],"@");
    int neg = conditional && n > 1 && word(w[1],"!");
    int j = conditional ? 3 + neg : 1;
    if (n != j+2 || (conditional && !word(w[j-1],"bra")) ||
        (target = text_label(a,w[j])) == NO_VALUE)
      return "expected 'bra LABEL;' or '@%pred bra LABEL;'";
    if (conditional) {
      if (*w[1+neg] != '%' || (pred = reg_read(p,a,w[1+neg],AIR_BOOL)) == NO_VALUE)
        return "conditional branch needs a .pred register";
      if (neg) pred = add_value(p,(AirValue){.op=AIR_ZERO,.type=AIR_BOOL,.a=pred});
      if (pred == NO_VALUE) return "too many values";
    }
    a->label_ref[p->f.nb-1]=(unsigned short)(target+1);
    air_block_set_line(&p->f, p->f.nb-1, (int)p->line);
    return seal_block(p,a,conditional ? AIR_JNZ : AIR_JMP,pred,target)
      ? NULL : "too many values";
  }

  if (!strncmp(w[0],"call.",5)) return named_call(p,a,n,w);
  if (!strncmp(w[0],"cvt.",4)) return named_convert(p,a,n,w);
  if (!strncmp(w[0],"switch.",7)) return named_switch(p,a,n,w);
  if (!strncmp(w[0],"ld.",3) || !strncmp(w[0],"st.",3))
    return named_memory(p,a,n,w,*w[0]=='s');
  if (!strncmp(w[0],"atom.cas.",9)) return named_cas(p,a,n,w);
  if (word(w[0],"trap"))
    return n==2 && seal_block(p,a,AIR_TRAP,0,0) ? NULL : "expected trap;";
  if (word(w[0],"memory.copy.u64")) {
    unsigned bytes;
    if (n!=7 || !word(w[2],",") || !word(w[4],",") ||
        !number(w[5],129,&bytes) || !bytes)
      return "expected memory.copy.u64 DST, SRC, SIZE (1..128);";
    unsigned dst=reg_read(p,a,w[1],AIR_U64), src=reg_read(p,a,w[3],AIR_U64);
    if (dst==NO_VALUE || src==NO_VALUE) return "memcpy needs .u64 addresses";
    return write_register(p,a,NO_VALUE,(AirValue){.op=AIR_MEMORY,.aux=air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0),.type=AIR_I64,
                                                .a=dst,.b=src,.imm=bytes});
  }
  if (word(w[0],"memchr.u64")) {
    if (n!=9 || !word(w[2],",") || !word(w[4],",") || !word(w[6],","))
      return "expected memchr.u64 DST, SRC, NEEDLE, COUNT;";
    unsigned d=reg_id(p,a,w[1]);
    unsigned src=reg_read(p,a,w[3],AIR_U64), needle=reg_read(p,a,w[5],AIR_U64);
    unsigned cnt=reg_read(p,a,w[7],AIR_U64);
    if (d==NO_VALUE || src==NO_VALUE || needle==NO_VALUE || cnt==NO_VALUE)
      return "memchr needs .u64 operands";
    return write_register(p,a,d,(AirValue){.op=AIR_MEMCHR,.type=AIR_U64,
                                          .a=src,.b=needle,.c=cnt});
  }
  if (word(w[0],"strlen.u64")) {
    if (n!=5 || !word(w[2],",")) return "expected strlen.u64 DST, SRC;";
    unsigned d=reg_id(p,a,w[1]), src=reg_read(p,a,w[3],AIR_U64);
    if (d==NO_VALUE || src==NO_VALUE) return "strlen needs .u64 operands";
    return write_register(p,a,d,(AirValue){.op=AIR_STRLEN,.type=AIR_U64,.a=src});
  }
  if (!strncmp(w[0],"ir.",3)) return literal_register_op(p,a,n,w);
  int vec_op = word(w[0],"and.v128.mem") ? AIR_VEC_AND :
               word(w[0],"or.v128.mem") ? AIR_VEC_OR :
               word(w[0],"xor.v128.mem") ? AIR_VEC_XOR : -1;
  if (vec_op >= 0) {
    if (n != 7 || !word(w[2],",") || !word(w[4],","))
      return "vector memory op needs destination, left and right addresses";
    unsigned d = reg_read(p,a,w[1],AIR_U64);
    unsigned x = reg_read(p,a,w[3],AIR_U64);
    unsigned y = reg_read(p,a,w[5],AIR_U64);
    if (d == NO_VALUE || x == NO_VALUE || y == NO_VALUE)
      return "vector memory op addresses need .u64 operands";
    return add_value(p,(AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,
                     .a=d,.b=x,.c=y,.aux=vec_op}) == NO_VALUE ? "too many values" : NULL;
  }
  /* Keep the width/signedness explicit, as in PTX, even if it is inferable. */
  char *suffix = strrchr(w[0],'.');
  AirType t;
  if (!suffix || !register_type(suffix,&t)) return "expected a supported AIR type suffix";
  *suffix = 0;
  int move = word(w[0],"mov");
  int cmp = !strncmp(w[0],"setp.",5);
  unsigned d;
  if (n != (move ? 5 : 7) || !word(w[2],",") || (!move && !word(w[4],",")) ||
      (d = reg_id(p,a,w[1])) == NO_VALUE || p->f.vars[d].type != (cmp ? AIR_BOOL : t))
    return "invalid destination or operand list";
  unsigned x = reg_read(p,a,w[3],t);
  if (x == NO_VALUE) return "invalid source operand or type";
  unsigned result = x;
  if (!move) {
    unsigned y = reg_read(p,a,w[5],t);
    if (y == NO_VALUE) return "invalid source operand or type";
    AirValue v = {.type=t,.a=x,.b=y};
    if (cmp) {
      const char *cc = w[0]+5;
      v.op = air_is_float_type(t) ? AIR_FCMP : AIR_ICMP;
      v.type = AIR_BOOL;
      if (word(cc,"eq")) v.aux = AIR_CC_EQ;
      else if (word(cc,"ne")) v.aux = AIR_CC_NE;
      else if (t == AIR_BOOL) return "predicates support only eq/ne";
      else if (word(cc,"lt")) v.aux = (air_int_signed(t) || air_is_float_type(t)) ? AIR_CC_SLT : AIR_CC_ULT;
      else if (word(cc,"le")) v.aux = (air_int_signed(t) || air_is_float_type(t)) ? AIR_CC_SLE : AIR_CC_ULE;
      else return "unknown setp comparison";
    } else {
      /* Text aliases select existing semantic opcodes, never backend policy. */
      static const struct { const char *s; AirOp integer, fp; } ops[] = {
        {"add",AIR_ADD,AIR_FADD},{"sub",AIR_SUB,AIR_FSUB},{"mul",AIR_MUL,AIR_FMUL},
        {"and",AIR_AND,AIR_OP_COUNT},{"or",AIR_OR,AIR_OP_COUNT},{"xor",AIR_XOR,AIR_OP_COUNT},
      };
      if (word(w[0],"div")) {
        if (t == AIR_U64) v.op = AIR_UDIV;
        else if (t == AIR_I64) v.op = AIR_SDIV;
        else if (air_is_float_type(t)) v.op = AIR_FDIV;
        else return "div requires .s64, .u64, .f32, or .f64";
      } else if (word(w[0],"rem")) {
        if (t == AIR_U64) v.op = AIR_UMOD;
        else if (t == AIR_I64) v.op = AIR_SMOD;
        else return "rem requires .s64 or .u64";
      } else {
        unsigned i = 0;
        while (i < AIR_ARRAY_COUNT(ops) && !word(w[0],ops[i].s)) i++;
        if (i == AIR_ARRAY_COUNT(ops)) return "unknown instruction";
        if (t == AIR_BOOL && i < 3) return "predicates support only bitwise operations";
        v.op = air_is_float_type(t) ? ops[i].fp : ops[i].integer;
        if (v.op == AIR_OP_COUNT) return "instruction does not accept floating operands";
      }
    }
    result = add_value(p,v);
    if (result == NO_VALUE) return "too many values";
  }
  a->current[d] = result;
  a->dirty |= UINT64_C(1) << d;
  return NULL;
}

static const char *register_line(Program *p, RegisterText *a, const char *line) {
  char raw[2048], *w[REG_TOKENS];
  const char *punct = "(),;{}:@!";
  char *out = raw;
  int n = 0;
  while (*line) {
    if (isspace((unsigned char)*line)) { line++; continue; }
    if (*line=='#' || (line[0] == '/' && line[1] == '/')) break;
    if (n == REG_TOKENS) return "too many tokens";
    w[n++] = out;
    if (strchr(punct,*line)) *out++ = *line++;
    else do { *out++ = *line++; }
      while (*line && !isspace((unsigned char)*line) && !strchr(punct,*line) && *line!='#' &&
             !(line[0] == '/' && line[1] == '/'));
    *out++ = 0;
  }
  return n ? register_statement(p,a,n,w) : NULL;
}

static const char *finish_register_text(Program *p, const RegisterText *a) {

  for (unsigned i=0;i<p->f.nb;i++) {
    AirBlock *b = &p->f.block[i];
    if (!a->label_ref[i]) continue;
    unsigned target = a->label[a->label_ref[i]-1].block;
    if (target == NO_VALUE) {
      p->line = (unsigned)air_block_line(&p->f, i);
      return "branch to undefined label";
    }
    b->target = target;
  }
  /* Only named switches carry out-of-range label IDs before validation. */
  for (unsigned i=0;i<p->f.nswitches;i++) {
    AirSwitch *sw=&p->f.switches[i];
    if (sw->default_block<FULL_MAX_BLOCKS) continue;
    unsigned def=a->label[sw->default_block-FULL_MAX_BLOCKS].block;
    if (def==NO_VALUE) return "switch default refers to undefined label";
    sw->default_block=def;
    for (unsigned j=0;j<sw->count;j++) {
      AirSwitchCase *c=&p->f.switch_cases[sw->start+j];
      unsigned dst=a->label[c->block-FULL_MAX_BLOCKS].block;
      if (dst==NO_VALUE) return "switch case refers to undefined label";
      c->block=dst;
    }
  }
  return NULL;
}
#undef NO_VALUE

static int join_regs(uint8_t *reached, uint64_t *in, unsigned dst, uint64_t out) {
  uint64_t next=reached[dst] ? in[dst]&out : out;
  if (reached[dst] && in[dst]==next) return 0;
  reached[dst]=1; in[dst]=next; return 1;
}

/* The exact producer's anonymous slots retain their C IR semantics. Named
 * registers use must-initialize facts on every reachable incoming edge. */
static const char *validate_registers(Program *p, const RegisterText *regs) {
  const AirFunction *f=&p->f;
  uint64_t *sets=calloc(2*f->nb,sizeof *sets);
  uint8_t *reached=calloc(f->nb,1);
  const char *err=NULL;
  if (!sets || !reached) {err="out of memory"; goto done;}
  uint64_t *in=sets, *writes=sets+f->nb;
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    for (unsigned i=b->start;i<b->end;i++)
      if (f->v[i].op==AIR_VSET) writes[k]|=UINT64_C(1)<<f->v[i].imm;
  }
  reached[0]=1;
  int changed;
  do {
    changed=0;
    for (unsigned k=0;k<f->nb;k++) {
      if (!reached[k]) continue;
      const AirBlock *b=&f->block[k];
      uint64_t out=in[k]|writes[k];
      if (b->exit==AIR_JMP || b->exit==AIR_JNZ)
        changed|=join_regs(reached,in,b->target,out);
      if (b->exit==AIR_NEXT)
        changed|=join_regs(reached,in,k+1,out);
      else if (b->exit==AIR_JNZ)
        changed|=join_regs(reached,in,air_jnz_false(b,k),out);
      if (b->exit==AIR_SWITCH) {
        const AirSwitch *sw=&f->switches[b->target];
        changed|=join_regs(reached,in,sw->default_block,out);
        for (unsigned j=0;j<sw->count;j++)
          changed|=join_regs(reached,in,f->switch_cases[sw->start+j].block,out);
      }
      if (b->exit==AIR_JMPI)
        for (unsigned dst=0;dst<f->nb;dst++) changed|=join_regs(reached,in,dst,out);
    }
  } while (changed);
  for (unsigned k=0;k<f->nb;k++) if (reached[k]) {
    uint64_t bits=in[k]|~regs->named;
    for (unsigned i=f->block[k].start;i<f->block[k].end;i++) {
      const AirValue *v=&f->v[i];
      if (v->op==AIR_VSET) bits|=UINT64_C(1)<<v->imm;
      if (v->op==AIR_VGET && !(bits&(UINT64_C(1)<<v->imm))) {
        p->line=(unsigned)v->line;
        err="slot read before initialization on every incoming path"; goto done;
      }
    }
  }
done:
  free(sets); free(reached); return err;
}
