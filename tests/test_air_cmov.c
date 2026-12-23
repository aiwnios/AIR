/* x64 SELECT lowering: branchless CMOVcc by default, branch when the
 * condition is strongly biased or an arm must not be speculated.
 *
 * 1. Simple SELECT emits a CMOVcc.
 * 2. PGO-biased condition emits a conditional branch instead.
 * 3. An arm that is a memory read emits a branch.
 * 4. Both forms execute to the same value.
 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_ir.h"
#include "air/x64_layout.h"

typedef struct { AirAllocation a; X64Layout l; AirOffsets off; X64Stream code; } Compiled;

static void compiled_release(Compiled *c) {
  free(c->a.last); free(c->a.reg); free(c->a.spill);
  free(c->a.var_reg); free(c->a.var_slot);
  free(c->l.arg_is_reg); free(c->l.arg_loc);
  free(c->off.value); free(c->off.end); free(c->off.block);
  free(c->off.blob_refs); free(c->off.laddr_refs);
  free(c->code.bytes);
  *c = (Compiled){0};
}

/* Simple int select: cond ? x : y. */
static void simple_select(AirValue *v, AirBlock *b, AirFunction *f, uint8_t argc,
                          const uint16_t *prob) {
  static uint8_t abi[3];
  v[0] = (AirValue){.op=AIR_ARG, .type=AIR_I64, .imm=0};
  v[1] = (AirValue){.op=AIR_ARG, .type=AIR_I64, .imm=1};
  v[2] = (AirValue){.op=AIR_ARG, .type=AIR_I64, .imm=2};
  v[3] = (AirValue){.op=AIR_SELECT, .type=AIR_I64, .a=0, .b=1, .c=2};
  *b = (AirBlock){.start=0, .end=4, .exit=AIR_RET, .result=3};
  *f = (AirFunction){.v=v, .nv=4, .block=b, .nb=1, .argc=argc, .param_f64=abi,
                     .branch_prob=prob};
}

/* Select whose false arm is a memory read. */
static void load_select(AirValue *v, AirBlock *b, AirFunction *f) {
  static uint8_t abi[2];
  v[0] = (AirValue){.op=AIR_ARG, .type=AIR_I64, .imm=0};
  v[1] = (AirValue){.op=AIR_ARG, .type=AIR_U64, .imm=1};
  v[2] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=5};
  v[3] = (AirValue){.op=AIR_LOAD, .type=AIR_I64, .a=1, .aux=8};
  v[4] = (AirValue){.op=AIR_SELECT, .type=AIR_I64, .a=0, .b=2, .c=3};
  *b = (AirBlock){.start=0, .end=5, .exit=AIR_RET, .result=4};
  *f = (AirFunction){.v=v, .nv=5, .block=b, .nb=1, .argc=2, .param_f64=abi};
}

static void compile(AirFunction *f, Compiled *out) {
  assert(air_valid(f));
  assert(air_optimize(f, &out->a));
  assert(air_valid(f));
  assert(x64_allocate(f, &out->a, &out->l));
  assert(x64_generate(f, &out->a, &out->l, &out->off, &out->code));
}

static unsigned count_pair(const X64Stream *s, unsigned char second_hi) {
  unsigned n = 0;
  for (unsigned i = 0; i + 1 < s->len; i++)
    if (s->bytes[i] == 0x0f && (s->bytes[i + 1] & 0xf0) == second_hi) n++;
  return n;
}

static void shape_tests(void) {
  AirValue v[8]; AirBlock b; AirFunction f;
  Compiled c = {0};

  /* Default path stays branchless even for a biased condition. */
  static uint16_t biased[1] = {65535};
  simple_select(v, &b, &f, 3, biased);
  compile(&f, &c);
  assert(count_pair(&c.code, 0x40) >= 1);
  assert(count_pair(&c.code, 0x80) == 0);
  compiled_release(&c);

  /* Opt-in cost model: an unbiased simple select stays cmov. */
  simple_select(v, &b, &f, 3, NULL);
  f.x64_opt_flags = AIR_X64_OPT_CMOV_COST;
  compile(&f, &c);
  assert(count_pair(&c.code, 0x40) >= 1);
  assert(count_pair(&c.code, 0x80) == 0);
  compiled_release(&c);

  /* Strongly biased condition: the branch wins on expected cycles. */
  simple_select(v, &b, &f, 3, biased);
  f.x64_opt_flags = AIR_X64_OPT_CMOV_COST;
  compile(&f, &c);
  assert(count_pair(&c.code, 0x40) == 0);
  assert(count_pair(&c.code, 0x80) >= 1); /* jcc rel32 */
  compiled_release(&c);

  /* 75% taken is still not enough to pay for a mispredict. */
  static uint16_t mild[1] = {49152};
  simple_select(v, &b, &f, 3, mild);
  f.x64_opt_flags = AIR_X64_OPT_CMOV_COST;
  compile(&f, &c);
  assert(count_pair(&c.code, 0x40) >= 1);
  compiled_release(&c);

  /* An arm that reads memory is never speculated by a cmov. */
  load_select(v, &b, &f);
  f.x64_opt_flags = AIR_X64_OPT_CMOV_COST;
  compile(&f, &c);
  assert(count_pair(&c.code, 0x40) == 0);
  assert(count_pair(&c.code, 0x80) >= 1);
  compiled_release(&c);
}

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>

static int64_t execute(Compiled *c, int64_t cond, int64_t x, int64_t y) {
  void *page = mmap(NULL, c->code.len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, c->code.bytes, c->code.len);
  assert(!mprotect(page, c->code.len, PROT_READ|PROT_EXEC));
  int64_t (*fn)(int64_t, int64_t, int64_t) = page;
  int64_t r = fn(cond, x, y);
  assert(!munmap(page, c->code.len));
  return r;
}

static void execution_parity(void) {
  AirValue v[8]; AirBlock b; AirFunction f;
  static uint16_t biased[1] = {65535};
  int64_t expect[2][3] = {{11, 22, 33}, {44, 55, 66}};
  for (int mode = 0; mode < 2; mode++) {
    for (int cond = 0; cond < 2; cond++) {
      simple_select(v, &b, &f, 3, mode ? biased : NULL);
      f.x64_opt_flags = AIR_X64_OPT_CMOV_COST;
      Compiled c = {0};
      compile(&f, &c);
      int64_t r = execute(&c, cond, expect[0][1], expect[0][2]);
      assert(r == (cond ? expect[0][1] : expect[0][2]));
      compiled_release(&c);
    }
  }
}
#endif

int main(void) {
  shape_tests();
#if defined(__linux__) && defined(__x86_64__)
  execution_parity();
#endif
  puts("air_cmov: ok");
  return 0;
}
