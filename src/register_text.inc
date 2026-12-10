/* AIR 2: PTX-inspired mutable virtual registers over AIR's block-local SSA.
 * Included by text.c. No runtime or backend dependency on this syntax. */
enum { REG_NAME = 48, REG_TOKENS = MAX_ARGS * 3 + 10 };
#define NO_VALUE ((unsigned)-1)

typedef struct {
  char name[REG_NAME];
  unsigned block;
} TextLabel;

typedef struct {
  char reg[MAX_SLOTS][REG_NAME];
  TextLabel label[MAX_BLOCKS];
  unsigned nlabels;
  unsigned current[MAX_SLOTS];
  unsigned branch_line[MAX_BLOCKS];
  uint64_t dirty;
  int started, closed;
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
  p->f.vars[i].type = t;
  return 1;
}

static unsigned add_value(Program *p, AirValue v) {
  if (p->f.nv == MAX_VALUES) return NO_VALUE;
  unsigned i = p->f.nv++;
  v.line = (int)p->line;
  p->f.v[i] = v;
  return i;
}

static int start_block(Program *p, RegisterText *a) {
  if (p->f.nb == MAX_BLOCKS) return 0;
  p->f.block[p->f.nb++] = (AirBlock){.start=p->f.nv,.line=(int)p->line};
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
  a->branch_line[p->f.nb-1] = p->line;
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
  if (a->nlabels == MAX_BLOCKS) return NO_VALUE;
  unsigned i = a->nlabels++;
  strcpy(a->label[i].name,s);
  a->label[i].block = NO_VALUE;
  return i;
}

static const char *func_decl(Program *p, RegisterText *a, int n, char **w) {
  if (n < 6 || !word(w[0],".func") || !register_type(w[1],&p->ret) ||
      !name_ok(w[2]) || !word(w[3],"(") || !word(w[n-2],")") || !word(w[n-1],"{"))
    return "expected '.func .TYPE NAME(.TYPE %param, ...) {'";
  int i = 4;
  while (i < n-2) {
    AirType t;
    if (i+1 >= n-2 || p->f.argc == MAX_ARGS || !register_type(w[i],&t) ||
        !declare_reg(p,a,w[i+1],t))
      return "invalid or duplicate parameter declaration";
    p->f.param_f64[p->f.argc] = air_is_float_type(t);
    p->params[p->f.argc++] = t;
    i += 2;
    if (i < n-2 && (!word(w[i++],",") || i == n-2))
      return "expected another parameter after ','";
  }
  p->signature = 1;
  p->f.ret_f64 = air_is_float_type(p->ret);
  return NULL;
}

static int start_code(Program *p, RegisterText *a) {
  if (a->started) return 1;
  a->started = 1;
  if (!start_block(p,a)) return 0;
  for (unsigned i=0;i<p->f.argc;i++) {
    unsigned id = add_value(p,(AirValue){.op=AIR_ARG,.type=p->params[i],.imm=i});
    if (id == NO_VALUE) return 0;
    a->current[i] = id;
    a->dirty |= UINT64_C(1) << i;
  }
  return 1;
}

static const char *register_statement(Program *p, RegisterText *a, int n, char **w) {
  if (a->closed) return "unexpected statement after function";
  if (!p->signature) return func_decl(p,a,n,w);
  if (n == 1 && word(w[0],"}")) {
    if (!a->started || !p->sealed) return "function needs a final terminator";
    a->closed = 1;
    return NULL;
  }
  if (word(w[0],".reg")) {
    AirType t;
    if (a->started || n < 4 || (n & 1) || !register_type(w[1],&t) || !word(w[n-1],";"))
      return "expected '.reg .TYPE %reg[, %reg ...];' before code";
    for (int i=2;i<n-1;i+=2)
      if (!declare_reg(p,a,w[i],t) || (i+2 < n && !word(w[i+1],",")))
        return "invalid or duplicate register declaration";
    return NULL;
  }
  if (!start_code(p,a)) return "function exceeds AIR text limits";
  if (n == 2 && word(w[1],":")) {
    unsigned i = text_label(a,w[0]);
    if (i == NO_VALUE || a->label[i].block != NO_VALUE) return "invalid or duplicate label";
    if ((!p->sealed && !seal_block(p,a,AIR_NEXT,0,0)) || !start_block(p,a))
      return "function exceeds AIR text limits";
    a->label[i].block = p->f.nb-1;
    return NULL;
  }
  if (!word(w[n-1],";")) return "expected ';' after instruction";
  if (p->sealed && !start_block(p,a)) return "function exceeds AIR text limits";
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
    return seal_block(p,a,conditional ? AIR_JNZ : AIR_JMP,pred,target)
      ? NULL : "too many values";
  }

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
      unsigned i = 0;
      while (i < AIR_ARRAY_COUNT(ops) && !word(w[0],ops[i].s)) i++;
      if (i == AIR_ARRAY_COUNT(ops)) return "unknown instruction";
      if (t == AIR_BOOL && i < 3) return "predicates support only bitwise operations";
      v.op = air_is_float_type(t) ? ops[i].fp : ops[i].integer;
      if (v.op == AIR_OP_COUNT) return "instruction does not accept floating operands";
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
    if (line[0] == '/' && line[1] == '/') break;
    if (n == REG_TOKENS) return "too many tokens";
    w[n++] = out;
    if (strchr(punct,*line)) *out++ = *line++;
    else do { *out++ = *line++; }
      while (*line && !isspace((unsigned char)*line) && !strchr(punct,*line) &&
             !(line[0] == '/' && line[1] == '/'));
    *out++ = 0;
  }
  return n ? register_statement(p,a,n,w) : NULL;
}

static const char *finish_register_text(Program *p, const RegisterText *a) {
  if (!a->closed) return "missing closing '}'";
  for (unsigned i=0;i<p->f.nb;i++) {
    AirBlock *b = &p->f.block[i];
    if (b->exit != AIR_JMP && b->exit != AIR_JNZ) continue;
    unsigned target = a->label[b->target].block;
    if (target == NO_VALUE) {
      p->line = a->branch_line[i];
      return "branch to undefined label";
    }
    b->target = target;
  }
  return NULL;
}
#undef NO_VALUE
