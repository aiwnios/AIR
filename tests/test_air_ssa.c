#undef NDEBUG
#include <assert.h>

#include "air/block_ssa.h"

static void check_diamond(int variant) {
  /* The extra slot keeps this fixture on the global SSA path. */
  AirValue v[] = {
    {.op=AIR_ARG},
    {.op=AIR_IMM,.imm=21}, {.op=AIR_VSET,.a=1}, {.op=AIR_NOP},
    {.op=AIR_IMM,.imm=21}, {.op=AIR_VSET,.a=4},
    {.op=AIR_VGET},
  };
  AirBlock b[] = {
    {.end=1,.exit=AIR_JNZ,.result=0,.target=2},
    {.start=1,.end=4,.exit=AIR_JMP,.target=3},
    {.start=4,.end=6,.exit=AIR_NEXT},
    {.start=6,.end=7,.exit=AIR_RET,.result=6},
  };
  AirVar slots[1] = {{0}};
  AirFunction f = {.v=v,.nv=7,.block=b,.nb=4,.vars=slots,.nvars=1,.argc=1};
  if (variant == 1) v[4].imm = 22;
  if (variant == 2) v[5].op = AIR_NOP; /* One incoming definition is missing. */
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a));
  AirSsaStats r = air_global_ssa(&f, &a);
  assert(r.phis == 1 && air_valid(&f));
  if (variant) {
    assert(!r.folds && !r.dead && v[6].op == AIR_VGET && f.nvars == 1);
  } else {
    assert(r.folds == 1 && r.dead == 2 && f.nvars == 0);
    assert(v[6].op == AIR_IMM && v[6].imm == 21);
  }
  free(a.last); free(a.reg); free(a.spill);
}

static void check_loop(int different) {
  AirValue v[] = {
    {.op=AIR_IMM,.imm=7}, {.op=AIR_VSET,.a=0},
    {.op=AIR_ARG}, {.op=AIR_VGET}, {.op=AIR_VSET,.a=3,.imm=1},
    {.op=AIR_IMM,.imm=7}, {.op=AIR_VSET,.a=5},
    {.op=AIR_VGET},
  };
  AirBlock b[] = {
    {.end=2,.exit=AIR_NEXT},
    {.start=2,.end=5,.exit=AIR_JNZ,.result=2,.target=3},
    {.start=5,.end=7,.exit=AIR_JMP,.target=1},
    {.start=7,.end=8,.exit=AIR_RET,.result=7},
  };
  AirVar slots[2] = {{0}};
  AirFunction f = {.v=v,.nv=8,.block=b,.nb=4,.vars=slots,.nvars=2,.argc=1};
  if (different) v[5].imm = 9;
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a));
  AirSsaStats r = air_global_ssa(&f, &a);
  assert(r.phis == 1 && air_valid(&f));
  if (different) assert(!r.folds && !r.dead && v[7].op == AIR_VGET);
  else {
    /* Local DCE already removed the write of v[3] to unread slot 1. */
    assert(v[4].op == AIR_NOP && !a.last[3]);
    assert(r.folds == 1 && r.dead == 2 && v[7].op == AIR_IMM && v[7].imm == 7);
  }
  free(a.last); free(a.reg); free(a.spill);
}

static void check_frame(int escape) {
  AirValue v[] = {
    {.op=AIR_IMM,.imm=37}, {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},
    {.op=AIR_STORE,.a=1,.b=0,.aux=8},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_LOAD,.a=3,.aux=8},
  };
  if (escape) v[2].b = 1; /* Storing the address can expose this frame. */
  AirBlock b[] = {
    {.end=3,.exit=AIR_NEXT},
    {.start=3,.end=5,.exit=AIR_RET,.result=4},
  };
  AirFunction f = {.v=v,.nv=5,.block=b,.nb=2,.frame_size=8};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a));
  AirSsaStats r = air_global_ssa(&f, &a);
  assert(air_valid(&f) && v[2].op == AIR_STORE);
  if (!escape) assert(r.folds == 1 && v[4].op == AIR_IMM && v[4].imm == 37);
  else assert(!r.folds && v[4].op == AIR_LOAD);
  free(a.last); free(a.reg); free(a.spill);
}

int main(void) {
  for (int i = 0; i < 3; i++) check_diamond(i);
  check_loop(0);
  check_loop(1);
  check_frame(0);
  check_frame(1);
  return 0;
}
