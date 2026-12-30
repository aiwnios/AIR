/* Postorder (reverse-postorder) block renumbering.
 *
 * Pins the pass that permutes AIR blocks into reverse postorder and rebuilds
 * the value array in the same order:
 *   1. An already-RPO function is left byte-for-byte untouched.
 *   2. A non-RPO CFG is renumbered and a trampoline repairs the implicit
 *      fallthrough; interpreter results are identical before/after.
 *   3. AIR_LADDR targets and switch case maps follow their blocks.
 *   4. Block-indexed caller tables refuse the pass instead of corrupting.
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
#include "air/block_renumber.h"
#include "air/interpret.h"

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
static uint64_t jit(AirFunction *f, uint64_t arg) {
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, f, &mc));
  assert(mc.size);
  void *p = mmap(NULL, mc.size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, mc.bytes, mc.size);
  assert(!mprotect(p, mc.size, PROT_READ | PROT_EXEC));
  uint64_t (*fn)(uint64_t) = p;
  uint64_t r = fn(arg);
  assert(!munmap(p, mc.size));
  air_machine_code_dispose(&mc);
  return r;
}
#endif

static void identical(const AirFunction *a, const AirFunction *b) {
  assert(a->nv == b->nv && a->nb == b->nb);
  assert(!memcmp(a->v, b->v, a->nv * sizeof *a->v));
  assert(!memcmp(a->block, b->block, a->nb * sizeof *a->block));
}

static uint64_t interpret(const AirFunction *f, uint64_t arg) {
  uint64_t out = 0;
  AirInterpretStatus s = air_interpret_scalar(f, &arg, 1, 1000, &out);
  if (s != AIR_INTERPRET_OK)
    fprintf(stderr, "interpret status %d (%s)\n", (int)s, air_interpret_status_name(s));
  assert(s == AIR_INTERPRET_OK);
  return out;
}

/* Loop with two AirVar carried values; block order is already RPO. */
static AirFunction loop_fixture(AirValue *v, AirVar *vars, AirBlock *b,
                                uint8_t *abi) {
  static const AirValue vals[] = {
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},
    {.op=AIR_IMM, .type=AIR_I64, .imm=0},
    {.op=AIR_VSET, .type=AIR_I64, .a=1, .imm=0},
    {.op=AIR_VSET, .type=AIR_I64, .a=0, .imm=1},
    {.op=AIR_VGET, .type=AIR_I64, .imm=0},
    {.op=AIR_VGET, .type=AIR_I64, .imm=1},
    {.op=AIR_IMM, .type=AIR_I64, .imm=0},
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=5, .b=6, .aux=AIR_CC_SGT},
    {.op=AIR_VGET, .type=AIR_I64, .imm=0},
    {.op=AIR_VGET, .type=AIR_I64, .imm=0},
    {.op=AIR_VGET, .type=AIR_I64, .imm=1},
    {.op=AIR_ADD, .type=AIR_I64, .a=9, .b=10},
    {.op=AIR_VSET, .type=AIR_I64, .a=11, .imm=0},
    {.op=AIR_IMM, .type=AIR_I64, .imm=1},
    {.op=AIR_SUB, .type=AIR_I64, .a=10, .b=13},
    {.op=AIR_VSET, .type=AIR_I64, .a=14, .imm=1},
  };
  memcpy(v, vals, sizeof vals);
  vars[0] = (AirVar){.type=AIR_I64, .uses=4};
  vars[1] = (AirVar){.type=AIR_I64, .uses=4};
  b[0] = (AirBlock){.start=0, .end=4, .exit=AIR_NEXT};
  b[1] = (AirBlock){.start=4, .end=8, .exit=AIR_JNZ, .result=7, .target=3};
  b[2] = (AirBlock){.start=8, .end=9, .exit=AIR_RET, .result=8};
  b[3] = (AirBlock){.start=9, .end=16, .exit=AIR_JMP, .target=1};
  abi[0] = 0;
  return (AirFunction){.v=v, .nv=16, .block=b, .nb=4, .vars=vars, .nvars=2,
                       .argc=1, .param_f64=abi};
}

/* RPO is [0,2,1]: block 0's fallthrough to 1 is not adjacent, so the pass
 * inserts a trampoline. Block 2 raises the carried value by 100. */
static AirFunction trampoline_fixture(AirValue *v, AirVar *vars, AirBlock *b,
                                     uint8_t *abi, int laddr) {
  static const AirValue vals[] = {
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                        /* b0 */
    {.op=AIR_IMM, .type=AIR_I64, .imm=0},
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_SGT},
    {.op=AIR_VSET, .type=AIR_I64, .a=0, .imm=0},
    {.op=AIR_VGET, .type=AIR_I64, .imm=0},                       /* b1 */
    {.op=AIR_IMM, .type=AIR_I64, .imm=10},
    {.op=AIR_ADD, .type=AIR_I64, .a=4, .b=5},
    {.op=AIR_VGET, .type=AIR_I64, .imm=0},                       /* b2 */
    {.op=AIR_IMM, .type=AIR_I64, .imm=100},
    {.op=AIR_ADD, .type=AIR_I64, .a=7, .b=8},
    {.op=AIR_VSET, .type=AIR_I64, .a=9, .imm=0},
    {.op=AIR_LADDR, .type=AIR_U64, .aux=1},
  };
  memcpy(v, vals, sizeof vals);
  vars[0] = (AirVar){.type=AIR_I64, .uses=4};
  b[0] = (AirBlock){.start=0, .end=4, .exit=AIR_JNZ, .result=2, .target=2};
  b[1] = (AirBlock){.start=4, .end=7, .exit=AIR_RET, .result=6};
  b[2] = (AirBlock){.start=7, .end=laddr?12:11, .exit=AIR_JMP, .target=1};
  abi[0] = 0;
  return (AirFunction){.v=v, .nv=laddr?12:11, .block=b, .nb=3, .vars=vars,
                       .nvars=1, .argc=1, .param_f64=abi};
}

static void identity_is_untouched(void) {
  AirValue v[16]; AirVar vars[2]; AirBlock b[4]; uint8_t abi[1];
  AirFunction f = loop_fixture(v, vars, b, abi);
  assert(air_valid(&f));
  AirFunction before = f;
#if defined(__linux__) && defined(__x86_64__)
  /* Default (already-postordered) input emits byte-identical machine code. */
  AirMachineCode m1 = {0}, m2 = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &m1));
  assert(air_renumber_blocks_postorder(&f) == 1);
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &m2));
  assert(m1.size == m2.size && !memcmp(m1.bytes, m2.bytes, m1.size));
  air_machine_code_dispose(&m1);
  air_machine_code_dispose(&m2);
#else
  assert(air_renumber_blocks_postorder(&f) == 1);
#endif
  identical(&before, &f);
}

static void trampoline_preserves_fallthrough(void) {
  AirValue v[12]; AirVar vars[1]; AirBlock b[3]; uint8_t abi[1];
  AirFunction f = trampoline_fixture(v, vars, b, abi, 0);
  assert(air_valid(&f));
  uint64_t before[2] = {interpret(&f, 0), interpret(&f, 5)};
  assert(before[0] == 10 && before[1] == 115);
  assert(air_renumber_blocks_postorder(&f) == 1);
  assert(air_valid(&f));
  assert(f.nb == 3); /* explicit 2-target AIR_JNZ: no trampoline needed */
  assert(f.block[0].exit == AIR_JNZ && f.block[0].target == 1);
  assert(air_jnz_false(&f.block[0], 0) == 2);
  for (unsigned i = 0; i < 2; i++) {
    uint64_t arg = i ? 5 : 0;
    assert(interpret(&f, arg) == before[i ? 1 : 0]);
#if defined(__linux__) && defined(__x86_64__)
    assert(jit(&f, arg) == before[i ? 1 : 0]);
#endif
  }
}

static void laddr_follows_block(void) {
  AirValue v[12]; AirVar vars[1]; AirBlock b[3]; uint8_t abi[1];
  AirFunction f = trampoline_fixture(v, vars, b, abi, 1);
  assert(air_valid(&f));
  assert(air_renumber_blocks_postorder(&f) == 1);
  assert(air_valid(&f));
  /* RPO [0,2,1] with zero trampolines: old block 1 is now block 2. */
  assert(f.v[8].op == AIR_LADDR && f.v[8].aux == 2);
}

static void switch_cases_follow_blocks(void) {
  AirValue v[4]; AirBlock b[7]; AirSwitch sw; AirSwitchCase cases[2];
  /* 0: switch -- 1/2/3: trampolines -- 4/5/6: return bodies. */
  v[0] = (AirValue){.op=AIR_ARG, .type=AIR_I64, .imm=0};
  v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=7};
  v[2] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=42};
  v[3] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=99};
  b[0] = (AirBlock){.start=0, .end=1, .exit=AIR_SWITCH, .result=0, .target=0};
  b[1] = (AirBlock){.start=1, .end=1, .exit=AIR_JMP, .target=4};
  b[2] = (AirBlock){.start=1, .end=1, .exit=AIR_JMP, .target=5};
  b[3] = (AirBlock){.start=1, .end=1, .exit=AIR_JMP, .target=6};
  b[4] = (AirBlock){.start=1, .end=2, .exit=AIR_RET, .result=1};
  b[5] = (AirBlock){.start=2, .end=3, .exit=AIR_RET, .result=2};
  b[6] = (AirBlock){.start=3, .end=4, .exit=AIR_RET, .result=3};
  sw = (AirSwitch){.start=0, .count=2, .default_block=3};
  cases[0] = (AirSwitchCase){.key=1, .span=0, .block=1};
  cases[1] = (AirSwitchCase){.key=2, .span=0, .block=2};
  uint8_t abi[1] = {0};
  AirFunction f = {.v=v, .nv=4, .block=b, .nb=7, .switches=&sw, .nswitches=1,
                   .switch_cases=cases, .nswitch_cases=2, .argc=1, .param_f64=abi};
  assert(air_valid(&f));
  assert(air_renumber_blocks_postorder(&f) == 1);
  assert(air_valid(&f));
  /* Each remapped edge still lands on the body with its original value. */
  unsigned bodies[3] = {f.switches[0].default_block, f.switch_cases[0].block,
                        f.switch_cases[1].block};
  uint64_t want[3] = {99, 7, 42};
  for (unsigned i = 0; i < 3; i++) {
    unsigned at = bodies[i];
    for (unsigned hops = 0; hops < 4 && f.block[at].exit == AIR_JMP; hops++)
      at = f.block[at].target;
    const AirBlock *body = &f.block[at];
    assert(body->exit == AIR_RET && f.v[body->result].imm == want[i]);
  }
}

static void refuses_block_indexed_tables(void) {
  AirValue v[12]; AirVar vars[1]; AirBlock b[3]; uint8_t abi[1];
  AirFunction f = trampoline_fixture(v, vars, b, abi, 0);
  uint32_t counts[3] = {1, 2, 3};
  f.block_counts = counts;
  AirBlock saved = b[0];
  assert(air_renumber_blocks_postorder(&f) == 0);
  assert(!memcmp(&b[0], &saved, sizeof saved));
  assert(b[0].exit == AIR_JNZ && b[0].target == 2);
}

#if defined(__linux__) && defined(__x86_64__)
static void renumbered_object_executes_identically(void) {
  for (unsigned arg = 0; arg < 3; arg++) {
    AirValue v1[12], v2[12]; AirVar w1[1], w2[1]; AirBlock b1[3], b2[3];
    uint8_t a1[1], a2[1];
    AirFunction plain = trampoline_fixture(v1, w1, b1, a1, 0);
    AirFunction moved = trampoline_fixture(v2, w2, b2, a2, 0);
    uint64_t want = jit(&plain, arg ? 5 : 0);
    assert(air_renumber_blocks_postorder(&moved) == 1);
    assert(jit(&moved, arg ? 5 : 0) == want);
  }
}
#endif

int main(void) {
  identity_is_untouched();
  trampoline_preserves_fallthrough();
  laddr_follows_block();
  switch_cases_follow_blocks();
  refuses_block_indexed_tables();
#if defined(__linux__) && defined(__x86_64__)
  renumbered_object_executes_identically();
#endif
  puts("air_block_renumber: ok");
  return 0;
}
