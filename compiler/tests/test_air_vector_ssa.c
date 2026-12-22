#undef NDEBUG
#include <assert.h>
#include <stdlib.h>

#include "air/air.h"
#include "air/block_ssa.h"
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif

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

/* A merge with two different incoming vector sources gets a fresh phi home
 * and one split predecessor block per edge carrying the parallel copy. */
static void check_phi_split(void) {
  AirValue v[64] = {
    /* 0 entry */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* H1 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* H2 */
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    /* 1 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32}, /* H */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64},
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=3,.b=4,.c=4,.aux=AIR_VEC_OR},
    /* 2 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48},
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=6,.b=7,.c=7,.aux=AIR_VEC_OR},
    /* 3 merge */
    {.op=AIR_NOP,.type=AIR_U64},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64},
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=11,.b=10,.c=10,.aux=AIR_VEC_XOR},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0},
  };
  AirBlock b[16] = {
    {.start=0,.end=3,.exit=AIR_JNZ,.result=2,.target=2},
    {.start=3,.end=6,.exit=AIR_JMP,.target=4},
    {.start=6,.end=9,.exit=AIR_JMP,.target=4},
    /* A dead block keeps block 2 and the merge from being fallthrough
     * neighbours, so both predecessor edges stay explicit jumps. */
    {.start=9,.end=9,.exit=AIR_JMP,.target=0},
    {.start=9,.end=14,.exit=AIR_RET,.result=13},
  };
  AirFunction f = {.v=v,.nv=14,.block=b,.nb=5,.vcap=64,.bcap=16,.frame_size=64,.argc=1};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f,&a));
  AirVSsaStats r = air_vector_ssa_policy(&f,&a);
  assert(r.phi_copies == 1 && r.split_blocks == 2 && f.nb == 7);
  assert(v[9].op == AIR_FRAME_ADDR && v[12].b == 9 && v[12].c == 9);
  assert(f.block[1].target == 5 && f.block[2].target == 6);
  assert(f.block[5].target == 4 && f.block[6].target == 4);
  assert(air_valid(&f));
  free(a.last); free(a.reg); free(a.spill);
}

#if defined(__linux__) && defined(__x86_64__)
typedef uint64_t (*Call2)(void *, void *);

static void *exec_code(const AirMachineCode *c) {
  void *p = mmap(NULL, c->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, c->bytes, c->size);
  __builtin___clear_cache(p, (char *)p + c->size);
  assert(!mprotect(p, c->size, PROT_READ | PROT_EXEC));
  return p;
}

static void build_exec_fixture(AirFunction *f, AirValue v[], AirBlock b[],
                              AirVar slots[]) {
  unsigned n = 0;
#define EV(...) (v[n++] = (__VA_ARGS__))
  EV((AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1});                  /* 0 in */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64});/* 1 H1 */
  EV((AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=1,.b=0,.c=0,.aux=AIR_VEC_OR}); /* 2 */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48});/* 3 H2 */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64});/* 4 H1 */
  EV((AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=3,.b=4,.c=4,.aux=AIR_VEC_OR}); /* 5 */
  b[0] = (AirBlock){.start=0,.end=6,.exit=AIR_JMP,.target=1};
  EV((AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=0});                  /* 6 out */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48});/* 7 H2 */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48});/* 8 H2 */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64});/* 9 H1 */
  EV((AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=9,.b=7,.c=8,.aux=AIR_VEC_OR}); /* 10 */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64});/* 11 H1 */
  EV((AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=6,.b=11,.c=11,.aux=AIR_VEC_OR}); /* 12 */
  EV((AirValue){.op=AIR_IMM,.type=AIR_U64});
  b[1] = (AirBlock){.start=6,.end=14,.exit=AIR_RET,.result=13};
#undef EV
  slots[0] = (AirVar){0};
  *f = (AirFunction){.v=v,.nv=n,.block=b,.nb=2,.vars=slots,.nvars=1,.argc=2};
}

/* Execute the same program with vector SSA on and off and compare the
 * observable output buffer, not just the rewritten IR. */
static void check_exec_differential(void) {
  uint8_t out[2][16];
  for (unsigned ssa = 0; ssa < 2; ++ssa) {
    AirValue v[14];
    AirBlock b[2];
    AirVar slots[1];
    AirFunction f;
    build_exec_fixture(&f, v, b, slots);
    AirX64OptStats stats = {0};
    if (ssa) { f.x64_opt_flags = AIR_X64_OPT_VECTOR_SSA; f.x64_opt_stats = &stats; }
    AirMachineCode code = {0};
    assert(air_compile(AIR_TARGET_X64_SYSV, &f, &code));
    if (ssa) assert(stats.vssa_forwards || stats.vssa_copies_dead);
    void *p = exec_code(&code);
    uint8_t in[16];
    for (unsigned i = 0; i < 16; ++i) in[i] = (uint8_t)(0x40 + i);
    memset(out[ssa], 0, 16);
    ((Call2)p)(out[ssa], in);
    assert(!munmap(p, code.size));
    air_machine_code_dispose(&code);
  }
  assert(!memcmp(out[0], out[1], 16));
  for (unsigned i = 0; i < 16; ++i) assert(out[0][i] == (uint8_t)(0x40 + i));
}
#endif

int main(void) {
  check_forward();
  check_merge(0);
  check_merge(1);
  check_rematerialize();
  check_path_dse();
  check_phi_split();
  check_scalar_use();
  return 0;
}
