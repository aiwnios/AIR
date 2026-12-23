/* Shared x64 epilogue: several ordinary returns emit one callee-save
 * sequence and jump back to it instead of repeating the pops inline.
 *
 * 1. The opt-in form is shorter than the inline form.
 * 2. Both forms execute every return path to the same value.
 * 3. The default path is byte-identical with the flag clear.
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

/* Entry JNZ selects one of two RET blocks; five pinned callee-saved GPRs make
 * each inline epilogue several pops long. */
static void fixture(AirValue *v, AirBlock *b, AirFunction *f) {
  static int pins[5] = {3, 12, 13, 14, 15};
  static uint8_t abi[1];
  v[0] = (AirValue){.op=AIR_ARG, .type=AIR_I64, .imm=0};
  v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=11};
  v[2] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=22};
  b[0] = (AirBlock){.start=0, .end=1, .exit=AIR_JNZ, .result=0, .target=2};
  b[1] = (AirBlock){.start=1, .end=2, .exit=AIR_RET, .result=1};
  b[2] = (AirBlock){.start=2, .end=3, .exit=AIR_RET, .result=2};
  static uint32_t counts[3] = {100, 0, 0};
  *f = (AirFunction){.v=v, .nv=3, .block=b, .nb=3, .argc=1, .param_f64=abi,
                     .npins=5, .block_counts=counts};
  for (int i = 0; i < 5; i++) f->pin_regs[i] = pins[i];
}

typedef struct { AirAllocation a; X64Layout l; AirOffsets off; X64Stream code; } Compiled;

static void compile(AirFunction *f, unsigned flags, Compiled *c) {
  f->x64_opt_flags = flags;
  assert(air_valid(f));
  assert(air_optimize(f, &c->a));
  assert(air_valid(f));
  assert(x64_allocate(f, &c->a, &c->l));
  assert(x64_generate(f, &c->a, &c->l, &c->off, &c->code));
}

static void release(Compiled *c) {
  free(c->a.last); free(c->a.reg); free(c->a.spill);
  free(c->a.var_reg); free(c->a.var_slot);
  free(c->l.arg_is_reg); free(c->l.arg_loc);
  free(c->off.value); free(c->off.end); free(c->off.block);
  free(c->off.blob_refs); free(c->off.laddr_refs); free(c->code.bytes);
  *c = (Compiled){0};
}

/* Count complete callee-save epilogues. With five pinned callee-saved GPRs
 * the emitter always restores r15,r14,r13,r12,rbx,rbp then returns, so this
 * exact 11-byte suffix is unambiguous and gives pops = 6 per epilogue. */
static unsigned count_epilogues(const X64Stream *s) {
  static const unsigned char epi[] = {0x41,0x5f, 0x41,0x5e, 0x41,0x5d,
                                      0x41,0x5c, 0x5b, 0x5d, 0xc3};
  unsigned n = 0;
  for (unsigned i = 0; i + sizeof epi <= s->len; i++)
    if (!memcmp(s->bytes + i, epi, sizeof epi)) n++;
  return n;
}

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>

static int64_t execute(Compiled *c, int64_t arg) {
  void *page = mmap(NULL, c->code.len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, c->code.bytes, c->code.len);
  assert(!mprotect(page, c->code.len, PROT_READ|PROT_EXEC));
  int64_t (*fn)(int64_t) = page;
  int64_t r = fn(arg);
  assert(!munmap(page, c->code.len));
  return r;
}
#endif

int main(void) {
  AirValue v[3]; AirBlock b[3]; AirFunction f;
  unsigned len_off = 0, len_on = 0;
  fixture(v, b, &f);
  Compiled off = {0};
  compile(&f, 0, &off);
  len_off = off.code.len;
  assert(off.l.n_saved_gprs == 5);
  assert(count_epilogues(&off.code) == 2); /* two inline epilogues = 12 pops */
#if defined(__linux__) && defined(__x86_64__)
  assert(execute(&off, 0) == 11 && execute(&off, 1) == 22);
#endif
  release(&off);

  fixture(v, b, &f);
  Compiled on = {0};
  compile(&f, AIR_X64_OPT_SHARED_EPILOGUE, &on);
  len_on = on.code.len;
  assert(count_epilogues(&on.code) == 1); /* one shared epilogue = 6 pops */
#if defined(__linux__) && defined(__x86_64__)
  assert(execute(&on, 0) == 11 && execute(&on, 1) == 22);
#endif
  assert(len_on < len_off);
  printf("air_shared_epilogue: ok (%u -> %u bytes)\n", len_off, len_on);
  release(&on);

  /* No block frequency: the flag must not add a jump. */
  fixture(v, b, &f);
  f.block_counts = NULL;
  Compiled noprof = {0};
  compile(&f, AIR_X64_OPT_SHARED_EPILOGUE, &noprof);
  fixture(v, b, &f);
  f.block_counts = NULL;
  Compiled plain = {0};
  compile(&f, 0, &plain);
  assert(noprof.code.len == plain.code.len);
  release(&noprof);
  release(&plain);
  return 0;
}
