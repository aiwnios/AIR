/* Text parsers for AIR 1, AIR 2 and raw opcodes (AIR 3). */
#include "air/air.h"
#include "air/text.h"
#include "air/block_ir.h"
#include <limits.h>
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_VALUES = 8192, MAX_BLOCKS = 256, MAX_SLOTS = 64, MAX_ARGS = 32 };
/* AIR 3 uses explicit numeric blocks and does not use the legacy fixed CFG tables. */
enum { FULL_MAX_VALUES = 65536, FULL_MAX_BLOCKS = 4096 };
typedef struct AirTextProgram {
  AirFunction f;
  AirType params[MAX_ARGS], ret;
  unsigned line;
  int header, signature, sealed;
} Program;

static int word(const char *s, const char *expected) { return !strcmp(s, expected); }
static int number(const char *s, unsigned limit, unsigned *n) {
  unsigned long x = 0;
  if (!isdigit((unsigned char)*s)) return 0;
  for (; isdigit((unsigned char)*s); s++) {
    x = x * 10 + (unsigned)(*s - '0');
    if (x >= limit) return 0;
  }
  if (*s) return 0;
  *n = (unsigned)x;
  return 1;
}

static int type(const char *s, AirType *t) {
  if (word(s,"i64")) *t = AIR_I64;
  else if (word(s,"u64")) *t = AIR_U64;
  else if (word(s,"bool")) *t = AIR_BOOL;
  else return 0;
  return 1;
}

static int literal(const char *s, AirType t, uint64_t *bits) {
  char *end;
  if (*s == '-') {
    if (t != AIR_I64 || !isdigit((unsigned char)s[1])) return 0;
    errno = 0;
    long long value = strtoll(s, &end, 10);
    if (errno || *end) return 0;
    *bits = (uint64_t)value;
    return 1;
  }
  if (!isdigit((unsigned char)*s)) return 0;
  const char *digits = s;
  int base = 10;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    if (!isxdigit((unsigned char)s[2])) return 0;
    digits += 2;
    base = 16;
  }
  errno = 0;
  unsigned long long value = strtoull(digits, &end, base);
  if (errno || *end || (t == AIR_BOOL && value > 1) ||
      (t == AIR_I64 && base == 10 && value > INT64_MAX)) return 0;
  *bits = (uint64_t)value;
  return 1;
}

static int ident(const char *s) {
  if (!(isalpha((unsigned char)*s) || *s == '_')) return 0;
  for (s++; *s; s++)
    if (!(isalnum((unsigned char)*s) || *s == '_')) return 0;
  return 1;
}

static int operand(const Program *p, const char *s, unsigned *id) {
  return number(s, p->f.nv, id) && *id >= p->f.block[p->f.nb-1].start &&
    p->f.v[*id].op != AIR_VSET;
}

static const char *value(Program *p, int n, char **w) {
  AirValue v = {.line=(int)p->line};
  unsigned index, id;
  if (n < 4 || p->f.nv == MAX_VALUES ||
      !number(w[0], MAX_VALUES, &id) || id != p->f.nv || !word(w[1],"="))
    return "expected the next value number followed by '=' and an operation";
  const char *op = w[2];
  if (word(op,"arg")) {
    if (n != 4 || !number(w[3],p->f.argc,&index)) return "invalid argument";
    v.op = AIR_ARG; v.type = p->params[index]; v.imm = index;
  } else if (word(op,"const")) {
    if (n != 5 || !type(w[3],&v.type) || !literal(w[4],v.type,&v.imm))
      return "invalid typed integer constant";
    v.op = AIR_IMM;
  } else if (word(op,"get") || word(op,"set")) {
    int set = word(op,"set");
    if (n != 4 + set || !number(w[3],p->f.nvars,&index))
      return "invalid slot";
    v.op = set ? AIR_VSET : AIR_VGET;
    v.type = p->f.vars[index].type;
    v.imm = index;
    if (set && (!operand(p,w[4],&v.a) || p->f.v[v.a].type != v.type))
      return "slot write needs an earlier, same-type value in this block";
  } else {
    static const struct { const char *name; AirOp op; int compare; } ops[] = {
      {"add",AIR_ADD,0},{"sub",AIR_SUB,0},{"mul",AIR_MUL,0},
      {"and",AIR_AND,0},{"or",AIR_OR,0},{"xor",AIR_XOR,0},
      {"eq",AIR_ICMP,1},{"ne",AIR_ICMP,2},{"lt",AIR_ICMP,3},{"le",AIR_ICMP,4},
    };
    unsigned j = 0;
    while (j < AIR_ARRAY_COUNT(ops) && !word(op,ops[j].name)) j++;
    if (j == AIR_ARRAY_COUNT(ops)) return "unknown operation";
    if (n != 5 || !operand(p,w[3],&v.a) || !operand(p,w[4],&v.b) ||
        p->f.v[v.a].type != p->f.v[v.b].type)
      return "binary operation needs two earlier, same-type values in this block";
    v.op = ops[j].op;
    v.type = p->f.v[v.a].type;
    if (ops[j].compare) {
      if (ops[j].compare >= 3 && v.type == AIR_BOOL) return "bool supports only eq/ne";
      switch (ops[j].compare) {
      case 1: v.aux = AIR_CC_EQ; break;
      case 2: v.aux = AIR_CC_NE; break;
      case 3: v.aux = v.type == AIR_I64 ? AIR_CC_SLT : AIR_CC_ULT; break;
      case 4: v.aux = v.type == AIR_I64 ? AIR_CC_SLE : AIR_CC_ULE; break;
      }
      v.type = AIR_BOOL;
    } else if (v.type == AIR_BOOL && v.op != AIR_AND && v.op != AIR_OR && v.op != AIR_XOR)
      return "bool supports only bitwise operations";
  }
  p->f.v[p->f.nv++] = v;
  return NULL;
}

static const char *statement(Program *p, int n, char **w) {
  if (!p->header) {
    if (n != 2 || !word(w[0],"air") || !word(w[1],"1")) return "expected 'air 1', 'air 2', or 'air 3'";
    p->header = 1;
    return NULL;
  }
  if (!p->signature) {
    if (n < 3 || n > MAX_ARGS + 3 || !word(w[0],"fn") || !ident(w[1]) || !type(w[2],&p->ret))
      return "expected 'fn NAME RETURN_TYPE [ARG_TYPE ...]'";
    for (int i=3;i<n;i++)
      if (!type(w[i],&p->params[p->f.argc++])) return "invalid parameter type";
    p->signature = 1;
    return NULL;
  }
  if (word(w[0],"slot")) {
    if (n != 2 || p->f.nb || p->f.nvars == MAX_SLOTS ||
        !type(w[1],&p->f.vars[p->f.nvars].type)) return "expected 'slot TYPE' before blocks";
    p->f.nvars++;
    return NULL;
  }
  if (word(w[0],"block")) {
    unsigned id;
    if (n != 2 || (p->f.nb && !p->sealed) || !number(w[1],MAX_BLOCKS,&id) ||
        id != p->f.nb) return "expected the next block number after a terminator";
    p->f.block[p->f.nb++] = (AirBlock){.start=p->f.nv,.line=(int)p->line};
    p->sealed = 0;
    return NULL;
  }
  if (!p->f.nb || p->sealed) return "expected a block";
  AirBlock *b = &p->f.block[p->f.nb-1];
  if (word(w[0],"ret")) {
    if (n != 2 || !operand(p,w[1],&b->result) ||
        p->f.v[b->result].type != p->ret) return "return needs a same-type value in this block";
    b->exit = AIR_RET;
  } else if (word(w[0],"jmp")) {
    if (n != 2 || !number(w[1],MAX_BLOCKS,&b->target)) return "invalid jump";
    b->exit = AIR_JMP;
  } else if (word(w[0],"br")) {
    if (n != 3 || !operand(p,w[1],&b->result) || p->f.v[b->result].type != AIR_BOOL ||
        !number(w[2],MAX_BLOCKS,&b->target)) return "expected 'br BOOL_VALUE TRUE_BLOCK'";
    b->exit = AIR_JNZ;
  } else return value(p,n,w);
  p->sealed = 1;
  b->end = p->f.nv;
  return NULL;
}

/* Model must-initialize facts using intersection at every reachable join.
 * Unknown/dead blocks are not used as predecessors. Bits only disappear at
 * already-reachable entries, so loops converge even with a back edge to 0. */
static const char *validate(Program *p) {
  if (!p->f.nb || !p->sealed) return "missing block or final terminator";
  uint64_t incoming[MAX_BLOCKS] = {0}, writes[MAX_BLOCKS] = {0};
  uint8_t reached[MAX_BLOCKS] = {1};
  for (unsigned k=0;k<p->f.nb;k++) {
    const AirBlock *b = &p->f.block[k];
    if (((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target >= p->f.nb) ||
        ((b->exit == AIR_JNZ || b->exit == AIR_NEXT) && k+1 == p->f.nb)) {
      p->line = (unsigned)b->line;
      return "branch target or fallthrough block does not exist";
    }
    for (unsigned i=b->start;i<b->end;i++)
      if (p->f.v[i].op == AIR_VSET) writes[k] |= UINT64_C(1) << p->f.v[i].imm;
  }
  int changed;
  do {
    changed = 0;
    for (unsigned k=0;k<p->f.nb;k++) {
      const AirBlock *b = &p->f.block[k];
      if (!reached[k] || b->exit == AIR_RET) continue;
      uint64_t out = incoming[k] | writes[k];
      unsigned dest[2] = {b->exit == AIR_NEXT ? k+1 : b->target,k+1};
      for (unsigned j=0;j<(b->exit == AIR_JNZ ? 2u : 1u);j++) {
        unsigned next = dest[j];
        uint64_t in = reached[next] ? incoming[next] & out : out;
        if (!reached[next] || in != incoming[next]) {
          incoming[next] = in; reached[next] = 1; changed = 1;
        }
      }
    }
  } while (changed);
  for (unsigned k=0;k<p->f.nb;k++) {
    if (!reached[k]) continue;
    uint64_t bits = incoming[k];
    for (unsigned i=p->f.block[k].start;i<p->f.block[k].end;i++) {
      const AirValue *v = &p->f.v[i];
      if (v->op == AIR_VSET) bits |= UINT64_C(1) << v->imm;
      if (v->op == AIR_VGET && !(bits & (UINT64_C(1) << v->imm))) {
        p->line = (unsigned)v->line;
        return "slot read before initialization on every incoming path";
      }
    }
  }
  return NULL;
}

#include "register_text.inc"
#include "full_text.inc"

static const char *read_program(const char *text, size_t size, Program *p) {
  char line[1024];
  RegisterText regs = {0};
  int version = 0;
  size_t offset = 0;
  while (offset < size) {
    size_t length = 0;
    p->line++;
    while (offset < size && text[offset] != '\n') {
      char c = text[offset++];
      if (!c) return "NUL byte in text input";
      if (length == sizeof line - 1) return "line too long";
      line[length++] = c;
    }
    if (offset < size) offset++;
    line[length] = 0;
    if (version == 2) {
      const char *err = register_line(p,&regs,line);
      if (err) return err;
      continue;
    }
    if (!version) {
      char *comment = strstr(line,"//");
      if (comment) *comment = 0;
    }
    char *comment = strchr(line,'#');
    if (comment) *comment = 0;
    char *w[MAX_ARGS+3];
    int n = 0;
    for (char *s = line; *s;) {
      while (*s && isspace((unsigned char)*s)) s++;
      if (!*s) break;
      if (n == MAX_ARGS + 3) return "too many tokens";
      w[n++] = s;
      while (*s && !isspace((unsigned char)*s)) s++;
      if (*s) *s++ = 0;
    }
    if (!n) continue;
    if (!version && n == 2 && word(w[0],"air") && word(w[1],"2")) {
      version = 2;
      continue;
    }
    if (!version && n == 2 && word(w[0],"air") && word(w[1],"3")) {
      AirFunction *f = &p->f;
      AirValue *values = realloc(f->v, FULL_MAX_VALUES * sizeof *f->v);
      if (!values) return "out of memory";
      f->v = values;
      f->vcap = FULL_MAX_VALUES;
      AirBlock *blocks = realloc(f->block, FULL_MAX_BLOCKS * sizeof *f->block);
      if (!blocks) return "out of memory";
      f->block = blocks;
      f->bcap = FULL_MAX_BLOCKS;
      version = 3;
      continue;
    }
    if (!version) version = 1;
    const char *err = version == 3 ? full_statement(p,n,w) : statement(p,n,w);
    if (err) return err;
  }
  if (version == 2) {
    const char *err = finish_register_text(p,&regs);
    if (err) return err;
  }
  return version == 3 ? full_validate(p) : validate(p);
}

AirFunction *air_text_function(AirTextProgram *program) {
  return program ? &program->f : NULL;
}

void air_text_free(AirTextProgram *program) {
  if (!program) return;
  free(program->f.v);
  free(program->f.block);
  free(program->f.switches);
  free(program->f.switch_cases);
  free(program->f.vars);
  free(program->f.param_f64);
  free(program->f.calls);
  free(program->f.call_args);
  for (unsigned i=0;i<program->f.nasms;i++) free((void *)program->f.asms[i].bytes);
  free(program->f.asms);
  free(program);
}

AirTextProgram *air_text_parse(const char *source, size_t size, AirTextError *error) {
  if (error) *error = (AirTextError){0};
  if (!source || size > AIR_TEXT_MAX_BYTES) {
    if (error) error->message = !source ? "missing source buffer" : "source exceeds AIR text size limit";
    return NULL;
  }
  Program *p = calloc(1,sizeof *p);
  const char *message = "out of memory";
  if (p) {
    AirFunction *f = &p->f;
    f->vcap = MAX_VALUES;
    f->bcap = MAX_BLOCKS;
    f->varcap = MAX_SLOTS;
    f->param_cap = MAX_ARGS;
    f->v = malloc(f->vcap * sizeof *f->v);
    f->block = malloc(f->bcap * sizeof *f->block);
    f->vars = calloc(f->varcap,sizeof *f->vars);
    f->param_f64 = calloc(f->param_cap,sizeof *f->param_f64);
    if (f->v && f->block && f->vars && f->param_f64)
      message = read_program(source,size,p);
    if (!message) return p;
  }
  if (error) *error = (AirTextError){p ? p->line : 0,message};
  air_text_free(p);
  return NULL;
}
