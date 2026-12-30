/* Canonical AIR 3 / 3.1 assembler: all source forms build the same AirFunction. */
#include "air/air.h"
#include "air/text.h"
#include "air/block_ir.h"
#include <limits.h>
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

enum { MAX_LABELS = 256, MAX_SLOTS = 64, MAX_ARGS = 32 };
enum { FULL_MAX_VALUES = 65536, FULL_MAX_BLOCKS = 4096 };
typedef struct AirTextProgram {
  AirFunction f;
  char *name;
  AirType params[MAX_ARGS], ret;
  unsigned line;
  AirTextVersion version; /* zero is the legacy headerless form */
  int signature, sealed;
} Program;

static int word(const char *s, const char *expected) { return !strcmp(s, expected); }
static int number(const char *s, unsigned limit, unsigned *n) {
  unsigned long x = 0;
  if (!isdigit((unsigned char)*s)) return 0;
  for (; isdigit((unsigned char)*s); s++) {
    unsigned digit = (unsigned)(*s - '0');
    if (x > (ULONG_MAX - digit) / 10u) return 0;
    x = x * 10u + digit;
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


/* Grow along with the source, not to the maximum size for every function. */
static int room_value(Program *p) {
  AirFunction *f=&p->f;
  if (f->nv < f->vcap) return 1;
  if (f->vcap >= FULL_MAX_VALUES) return 0;
  unsigned cap=f->vcap*2;
  AirValue *v=realloc(f->v,cap*sizeof *v);
  if (!v) return 0;
  f->v=v; f->vcap=cap;
  return 1;
}

static int room_block(Program *p) {
  AirFunction *f=&p->f;
  if (f->nb < f->bcap) return 1;
  if (f->bcap >= FULL_MAX_BLOCKS) return 0;
  unsigned cap=f->bcap*2;
  AirBlock *b=realloc(f->block,cap*sizeof *b);
  if (!b) return 0;
  f->block=b; f->bcap=cap;
  return 1;
}

#include "full_text.inc"
#include "register_text.inc"

static const char *read_program(const char *text, size_t size, Program *p) {
  RegisterText regs={0};
  size_t offset=0;
  while (offset<size) {
    char line[1024];
    size_t length=0;
    ++p->line;
    while (offset<size && text[offset]!='\n') {
      char c=text[offset++];
      if (!c) return "NUL byte in text input";
      if (length==sizeof line-1) return "line too long";
      line[length++]=c;
    }
    if (offset<size) ++offset;
    line[length]=0;
    const char *err=register_line(p,&regs,line);
    if (err) return err;
  }
  if (!p->signature) return "expected fn NAME RETURN_TYPE [TYPE [%param] ...]";
  const char *err=finish_register_text(p,&regs);
  if (!err) err=full_validate(p);
  if (!err && regs.named) err=validate_registers(p,&regs);
  return err;
}

AirFunction *air_text_function(AirTextProgram *program) {
  return program ? &program->f : NULL;
}

const char *air_text_name(const AirTextProgram *program) {
  return program ? program->name : NULL;
}

void air_text_free(AirTextProgram *program) {
  if (!program) return;
  free(program->name);
  free(program->f.v);
  free(program->f.block);
  free(program->f.switches);
  free(program->f.switch_cases);
  free(program->f.vars);
  free(program->f.param_f64);
  free(program->f.param_restrict);
  free(program->f.obj_facts);
  free(program->f.call_effects);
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
    f->vcap = 32;
    f->bcap = 8;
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
