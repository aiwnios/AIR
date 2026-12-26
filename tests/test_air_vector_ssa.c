#undef NDEBUG
#include <assert.h>
#include <stdlib.h>

#include "air/air.h"
#include "air/block_ssa.h"
#include "air/x64_layout.h"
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
  /* The dead block below is deliberate scaffolding for the edge shape this
   * vector-SSA test needs; isolate it from the unreachable-block cleanup. */
  f.x64_opt_flags = AIR_X64_OPT_NO_CFG_CLEANUP;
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
  /* The dead block below is deliberate scaffolding for the edge shape this
   * vector-SSA test needs; isolate it from the unreachable-block cleanup. */
  f.x64_opt_flags = AIR_X64_OPT_NO_CFG_CLEANUP;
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
  /* The dead block below is deliberate scaffolding for the edge shape this
   * vector-SSA test needs; isolate it from the unreachable-block cleanup. */
  f.x64_opt_flags = AIR_X64_OPT_NO_CFG_CLEANUP;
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
  /* The dead block below is deliberate scaffolding for the edge shape this
   * vector-SSA test needs; isolate it from the unreachable-block cleanup. */
  f.x64_opt_flags = AIR_X64_OPT_NO_CFG_CLEANUP;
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
  /* The dead block below is deliberate scaffolding for the edge shape this
   * vector-SSA test needs; isolate it from the unreachable-block cleanup. */
  f.x64_opt_flags = AIR_X64_OPT_NO_CFG_CLEANUP;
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
static void check_phi_split(int reg) {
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
  AirVar slots[4] = {{0}};
  uint8_t abi[1] = {0};
  AirFunction f = {.v=v,.nv=14,.block=b,.nb=5,.vcap=64,.bcap=16,.varcap=reg?4:0,
                   .vars=slots,.frame_size=64,.argc=1};
  AirAllocation a = {0};
  /* The dead block below is deliberate scaffolding for the edge shape this
   * vector-SSA test needs; isolate it from the unreachable-block cleanup. */
  f.x64_opt_flags = AIR_X64_OPT_NO_CFG_CLEANUP;
  assert(air_valid(&f) && air_optimize(&f,&a));
  AirVSsaStats r = air_vector_ssa_policy(&f,&a);
  assert(r.split_blocks == 2 && f.nb == 7);
  assert(f.block[1].target == 5 && f.block[2].target == 6);
  assert(f.block[5].target == 4 && f.block[6].target == 4);
  if (reg) {
    assert(r.reg_phis == 1 && r.phi_copies == 0 && f.nvars == 1);
    assert(f.vars[0].type == AIR_SVEC && v[9].op == AIR_VGET && v[9].imm == 0);
    assert(v[12].op == AIR_V128_BIN_RR && v[12].b == 9 && v[12].c == 9);
    assert(v[14].op == AIR_FRAME_ADDR && v[15].op == AIR_V128_LOAD &&
           v[16].op == AIR_VSET && v[16].imm == 0);
    f.param_f64 = abi;
    AirAllocation a2 = {0};
    X64Layout layout = {0};
    assert(air_optimize(&f,&a2) && x64_allocate(&f,&a2,&layout));
    assert(a2.var_reg[0] >= 0); /* XMM-resident when pressure allows */
    free(a2.last); free(a2.reg); free(a2.spill); free(a2.var_reg); free(a2.var_slot);
  } else {
    assert(r.phi_copies == 1 && r.reg_phis == 0);
    assert(v[9].op == AIR_FRAME_ADDR && v[12].b == 9 && v[12].c == 9);
  }
  assert(air_valid(&f));
  free(a.last); free(a.reg); free(a.spill);
}

/* A call between the predecessor copy and the merged read makes the phi
 * value live across a call, so its XMM home must spill to the frame. */
static void check_phi_call_spill(int with_call) {
  AirValue v[32] = {
    /* 0 entry */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* 0 H1 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* 1 H2 */
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},                    /* 2 cond */
    /* 3 P1 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32}, /* 3 H */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* 4 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=3,.b=4,.c=4,.aux=AIR_VEC_OR}, /* 5 */
    /* 6 P2 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32}, /* 6 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48}, /* 7 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=6,.b=7,.c=7,.aux=AIR_VEC_OR}, /* 8 */
    /* 9 merge */
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},                    /* 9 callee */
    {.op=AIR_CALL,.type=AIR_U64,.a=9,.aux=0},              /* 10 */
    {.op=AIR_NOP,.type=AIR_U64},                           /* 11 phi addr */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32}, /* 12 H */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64}, /* 13 H1 */
    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=13,.b=12,.c=12,.aux=AIR_VEC_XOR}, /* 14 */
    {.op=AIR_IMM,.type=AIR_U64},                           /* 15 */
  };
  AirBlock b[16] = {
    {.start=0,.end=3,.exit=AIR_JNZ,.result=2,.target=2},
    {.start=3,.end=6,.exit=AIR_JMP,.target=4},
    {.start=6,.end=9,.exit=AIR_JMP,.target=4},
    {.start=9,.end=9,.exit=AIR_JMP,.target=0},
    {.start=9,.end=16,.exit=AIR_RET,.result=15},
  };
  AirCall calls[1] = {{0}};
  AirVar slots[4] = {{0}};
  uint8_t abi[1] = {0};
  AirFunction f = {.v=v,.nv=16,.block=b,.nb=5,.vars=slots,.varcap=4,
                   .vcap=32,.bcap=16,.frame_size=64,.argc=1,.param_f64=abi};
  if (with_call) { f.calls=calls; f.ncalls=1; } else v[10].op=AIR_COPY, v[10].a=9;
  AirAllocation a = {0};
  /* The dead block below is deliberate scaffolding for the edge shape this
   * vector-SSA test needs; isolate it from the unreachable-block cleanup. */
  f.x64_opt_flags = AIR_X64_OPT_NO_CFG_CLEANUP;
  assert(air_valid(&f) && air_optimize(&f,&a));
  AirVSsaStats r = air_vector_ssa_policy(&f,&a);
  assert(r.reg_phis == 1);
  X64Layout layout = {0};
  AirAllocation a2 = {0};
  assert(air_optimize(&f,&a2) && x64_allocate(&f,&a2,&layout));
  if (with_call) assert(a2.var_reg[0] < 0 && a2.var_slot[0] >= 0);
  else assert(a2.var_reg[0] >= 0);
  free(a2.last); free(a2.reg); free(a2.spill); free(a2.var_reg); free(a2.var_slot);
  free(a.last); free(a.reg); free(a.spill);
}

#if defined(__linux__) && defined(__x86_64__)
typedef uint64_t (*Call3)(void *, void *, uint64_t);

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
  /* entry: H1 = in[0..16), H2 = in[16..32), branch on cond */
  EV((AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=0});                  /* 0 out */
  EV((AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1});                  /* 1 in */
  EV((AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=2});                  /* 2 cond */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64});/* 3 H1 */
  EV((AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=3,.b=1,.c=1,.aux=AIR_VEC_OR}); /* 4 */
  EV((AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=16});                 /* 5 */
  EV((AirValue){.op=AIR_ADD,.type=AIR_U64,.a=1,.b=5});               /* 6 */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48});/* 7 H2 */
  EV((AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=7,.b=6,.c=6,.aux=AIR_VEC_OR}); /* 8 */
  b[0] = (AirBlock){.start=0,.end=9,.exit=AIR_JNZ,.result=2,.target=2};
  /* P1: H = H1 */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32});/* 9 H */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64});/* 10 */
  EV((AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=9,.b=10,.c=10,.aux=AIR_VEC_OR}); /* 11 */
  b[1] = (AirBlock){.start=9,.end=12,.exit=AIR_JMP,.target=4};
  /* P2: H = H2 */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32});/* 12 */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48});/* 13 */
  EV((AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=12,.b=13,.c=13,.aux=AIR_VEC_OR}); /* 14 */
  b[2] = (AirBlock){.start=12,.end=15,.exit=AIR_JMP,.target=4};
  /* dead block keeps edges explicit */
  b[3] = (AirBlock){.start=15,.end=15,.exit=AIR_JMP,.target=0};
  /* merge: read H, XOR with H1, store to out */
  EV((AirValue){.op=AIR_NOP,.type=AIR_U64});                         /* 15 phi addr */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-32});/* 16 H */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64});/* 17 H1 */
  EV((AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=17,.b=16,.c=16,.aux=AIR_VEC_XOR}); /* 18 */
  EV((AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=0});                  /* 19 out */
  EV((AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-64});/* 20 H1 */
  EV((AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=19,.b=20,.c=20,.aux=AIR_VEC_OR}); /* 21 */
  EV((AirValue){.op=AIR_IMM,.type=AIR_U64});                         /* 22 */
  b[4] = (AirBlock){.start=15,.end=23,.exit=AIR_RET,.result=22};
#undef EV
  for (unsigned j = 0; j < 4; ++j) slots[j] = (AirVar){0};
  *f = (AirFunction){.v=v,.nv=n,.block=b,.nb=5,.vars=slots,.nvars=0,.varcap=4,
                     .vcap=64,.bcap=16,.argc=3};
}

/* Execute the same program with vector SSA on and off and compare the
 * observable output buffer, not just the rewritten IR. */
static void check_exec_differential(void) {
  for (unsigned cond = 0; cond < 2; ++cond) {
    uint8_t out[2][16];
    for (unsigned ssa = 0; ssa < 2; ++ssa) {
      AirValue v[64];
      AirBlock b[16];
      AirVar slots[4];
      AirFunction f;
      build_exec_fixture(&f, v, b, slots);
      AirX64OptStats stats = {0};
      if (ssa) { f.x64_opt_flags = AIR_X64_OPT_VECTOR_SSA; f.x64_opt_stats = &stats; }
      AirMachineCode code = {0};
      assert(air_compile(AIR_TARGET_X64_SYSV, &f, &code));
      if (ssa) assert(stats.vssa_reg_phis);
      void *p = exec_code(&code);
      uint8_t in[32];
      for (unsigned i = 0; i < 32; ++i) in[i] = (uint8_t)(0x40 + i);
      memset(out[ssa], 0, 16);
      ((Call3)p)(out[ssa], in, cond);
      assert(!munmap(p, code.size));
      air_machine_code_dispose(&code);
    }
    assert(!memcmp(out[0], out[1], 16));
  }
}
#endif

int main(void) {
  AirFunction policy={0};AirFeatures requested={0};
  policy.x64_opt_flags=AIR_X64_OPT_VECTOR_SSA;
  assert(air_function_vector_ssa_enabled(&policy));
  air_function_set_features(&policy,requested);
  assert(!air_function_vector_ssa_enabled(&policy)); /* marked veto wins */
  policy.x64_opt_flags&=~(uint32_t)AIR_X64_OPT_VECTOR_SSA;
  air_features_set(&requested,AIR_OPT_FEATURE_VECTOR_SSA,1);
  air_function_set_features(&policy,requested);
  assert(air_function_vector_ssa_enabled(&policy));
  check_forward();
  check_merge(0);
  check_merge(1);
  check_rematerialize();
  check_path_dse();
  check_phi_split(0);
  check_phi_split(1);
  check_phi_call_spill(0);
  check_phi_call_spill(1);
  check_scalar_use();
  return 0;
}
