#undef NDEBUG
#include <assert.h>
#include <stdlib.h>

#include "air/air.h"
#include "air/block_ssa.h"

/* One private 16-byte home H2 is a copy of H1 and a later block reads H2.
 * The read is forwarded to an already-materialized H1 address and the now
 * unread copy is removed. */
static void check_forward(void) {
  AirValue v[] = {
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* 0 H2 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* 1 H1 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* 2 H1 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=0,.b=1,.c=2,.aux=AIR_VEC_OR}, /* 3 copy */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* 4 H1 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* 5 H2 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=4,.b=4,.c=5,.aux=AIR_VEC_XOR}, /* 6 */
    {.op=AIR_IMM,.type=AIR_U64,.imm=0},                    /* 7 */
  };
  AirBlock b[] = {
    {.start=0,.end=4,.exit=AIR_JMP,.target=1},
    {.start=4,.end=8,.exit=AIR_RET,.result=7},
  };
  AirFunction f = {.v=v,.nv=8,.block=b,.nb=2,.frame_size=64};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f,&a));
  AirVSsaStats r = air_vector_ssa_policy(&f,&a);
  assert(r.homes == 2 && r.forwards == 1 && r.copies_dead == 1);
  assert(v[6].c == 4 && v[3].op == AIR_NOP);
  assert(air_valid(&f));
  free(a.last); free(a.reg); free(a.spill);
}

/* Diamond merge: equal incoming copy sources stay known; different ones
 * become unknown and no read is rewritten. */
static void check_merge(int same) {
  AirValue v[] = {
    /* block 0 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* 0 H2 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* 1 H1 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=0,.b=1,.c=1,.aux=AIR_VEC_OR}, /* 2 */
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},                    /* 3 */
    /* block 1 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* 4 H2 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32}, /* 5 H3 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=4,.b=5,.c=5,.aux=AIR_VEC_OR}, /* 6 */
    /* block 2 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* 7 H2 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* 8 H1 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=7,.b=8,.c=8,.aux=AIR_VEC_OR}, /* 9 */
    /* block 3 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* 10 H1 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* 11 H2 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=10,.b=10,.c=11,.aux=AIR_VEC_XOR}, /* 12 */
    {.op=AIR_IMM,.type=AIR_U64,.imm=0},                    /* 13 */
  };
  AirBlock b[] = {
    {.start=0,.end=4,.exit=AIR_JNZ,.result=3,.target=2}, /* fallthrough 1 */
    {.start=4,.end=7,.exit=AIR_JMP,.target=3},
    {.start=7,.end=10,.exit=AIR_JMP,.target=3},
    {.start=10,.end=14,.exit=AIR_RET,.result=13},
  };
  if (same) v[5].imm = (uint64_t)-64; /* H1 on both paths */
  AirFunction f = {.v=v,.nv=14,.block=b,.nb=4,.frame_size=64,.argc=1};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f,&a));
  AirVSsaStats r = air_vector_ssa_policy(&f,&a);
  if (same) assert(r.forwards == 1 && v[12].c == 10);
  else assert(r.forwards == 0 && v[12].c == 11);
  free(a.last); free(a.reg); free(a.spill);
}

/* A scalar access to the same bytes disqualifies the home. */
static void check_scalar_use(void) {
  AirValue v[] = {
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64},
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=0,.b=1,.c=1,.aux=AIR_VEC_OR},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48},
    {.op=AIR_LOAD,.type=AIR_U64,.a=3,.aux=8},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0},
  };
  AirBlock b[] = {{.start=0,.end=6,.exit=AIR_RET,.result=5}};
  AirFunction f = {.v=v,.nv=6,.block=b,.nb=1,.frame_size=64};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f,&a));
  AirVSsaStats r = air_vector_ssa_policy(&f,&a);
  assert(r.homes == 0 && r.forwards == 0);
  free(a.last); free(a.reg); free(a.spill);
}

/* Cross-block fact with no source address yet in the reading block: an
 * unused NOP is rematerialized into the source FRAME_ADDR. */
static void check_rematerialize(void) {
  AirValue v[] = {
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* 0 H2 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* 1 H1 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=0,.b=1,.c=1,.aux=AIR_VEC_OR}, /* 2 */
    {.op=AIR_NOP,.type=AIR_U64},                           /* 3 free slot */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32}, /* 4 H3 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* 5 H2 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=4,.b=4,.c=5,.aux=AIR_VEC_XOR}, /* 6 */
    {.op=AIR_IMM,.type=AIR_U64,.imm=0},                    /* 7 */
  };
  AirBlock b[] = {
    {.start=0,.end=3,.exit=AIR_JMP,.target=1},
    {.start=3,.end=8,.exit=AIR_RET,.result=7},
  };
  AirFunction f = {.v=v,.nv=8,.block=b,.nb=2,.frame_size=64};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f,&a));
  AirVSsaStats r = air_vector_ssa_policy(&f,&a);
  assert(r.homes == 3 && r.forwards == 1 && r.copies_dead == 1);
  assert(v[3].op == AIR_FRAME_ADDR && v[3].imm == (uint64_t)-64);
  assert(v[6].c == 3 && air_valid(&f));
  free(a.last); free(a.reg); free(a.spill);
}

/* The same copy is live on one branch and dead on the other; liveness removes
 * only the dead one. */
static void check_path_dse(void) {
  AirValue v[] = {
    /* 0 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* H2 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* H1 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=0,.b=1,.c=1,.aux=AIR_VEC_OR},
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    /* 1 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64},
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=4,.b=5,.c=5,.aux=AIR_VEC_OR},
    /* 2 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64},
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=7,.b=8,.c=8,.aux=AIR_VEC_OR},
    /* 3: no H1 address here, so the H2 read cannot be forwarded */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48},
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=10,.b=10,.c=10,.aux=AIR_VEC_XOR},
    /* 4 */
    {.op=AIR_IMM,.type=AIR_U64,.imm=0},
  };
  AirBlock b[] = {
    {.start=0,.end=4,.exit=AIR_JNZ,.result=3,.target=2},
    {.start=4,.end=7,.exit=AIR_JMP,.target=3},
    {.start=7,.end=10,.exit=AIR_JMP,.target=4},
    {.start=10,.end=12,.exit=AIR_JMP,.target=4},
    {.start=12,.end=13,.exit=AIR_RET,.result=12},
  };
  AirFunction f = {.v=v,.nv=13,.block=b,.nb=5,.frame_size=64,.argc=1};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f,&a));
  AirVSsaStats r = air_vector_ssa_policy(&f,&a);
  /* Path 0->2 never reads H2, and path 0->1 overwrites it; only the
   * block-1 copy feeds the later read. */
  assert(r.copies_dead == 2 && v[9].op == AIR_NOP && v[6].op != AIR_NOP);
  assert(air_valid(&f));
  free(a.last); free(a.reg); free(a.spill);
}

int main(void) {
  check_forward();
  check_merge(0);
  check_merge(1);
  check_rematerialize();
  check_path_dse();
  check_scalar_use();
  return 0;
}
