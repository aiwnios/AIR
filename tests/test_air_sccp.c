#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "air/block_sccp.h"

static void check_lattice(void) {
  AirSccpLat unseen = {0};
  AirSccpLat c5 = air_sccp_const(AIR_I64, 5), c6 = air_sccp_const(AIR_I64, 6);
  AirSccpLat over = air_sccp_over();
  assert(air_sccp_meet(unseen, unseen).kind == AIR_SCCP_UNSEEN);
  assert(air_sccp_meet(unseen, c5).kind == AIR_SCCP_CONST);
  assert(air_sccp_meet(c5, unseen).imm == 5);
  assert(air_sccp_meet(c5, c5).imm == 5);
  assert(air_sccp_meet(c5, c6).kind == AIR_SCCP_OVER);
  assert(air_sccp_meet(c5, over).kind == AIR_SCCP_OVER);
  assert(air_sccp_meet(over, c5).kind == AIR_SCCP_OVER);
  assert(air_sccp_meet(over, over).kind == AIR_SCCP_OVER);
  /* The lattice only rises: meeting again can never recover a constant. */
  AirSccpLat m = air_sccp_meet(air_sccp_meet(c5, c5), over);
  assert(m.kind == AIR_SCCP_OVER);
}

static void check_fold_rules(void) {
  uint64_t r = 99;
  /* Wrapping integer arithmetic is AIR's defined value, so it folds. */
  assert(air_sccp_fold(AIR_ADD, 0, UINT64_MAX, 1, &r) && r == 0);
  assert(air_sccp_fold(AIR_SUB, 0, 0, 1, &r) && r == UINT64_MAX);
  assert(air_sccp_fold(AIR_MUL, 0, UINT64_C(1) << 63, 2, &r) && r == 0);
  /* Out-of-range shifts are target-dependent (x64 masks, others saturate). */
  assert(!air_sccp_fold(AIR_SHL, 0, 1, 64, &r));
  assert(!air_sccp_fold(AIR_SHR, 0, 1, 64, &r));
  assert(!air_sccp_fold(AIR_SAR, 0, 1, 64, &r));
  /* Trapping / undefined divisions must never be folded. */
  assert(!air_sccp_fold(AIR_SDIV, 0, (uint64_t)INT64_MIN, (uint64_t)-1, &r));
  assert(!air_sccp_fold(AIR_SDIV, 0, 1, 0, &r));
  assert(!air_sccp_fold(AIR_UDIV, 0, 1, 0, &r));
  assert(!air_sccp_fold(AIR_SMOD, 0, (uint64_t)INT64_MIN, (uint64_t)-1, &r));
  assert(!air_sccp_fold(AIR_UMOD, 0, 1, 0, &r));
  /* In-range shifts, comparisons and extensions do fold exactly. */
  assert(air_sccp_fold(AIR_SHL, 0, 1, 63, &r) && r == (UINT64_C(1) << 63));
  assert(air_sccp_fold(AIR_ICMP, AIR_CC_SLT, UINT64_MAX, 0, &r) && r == 1);
  assert(air_sccp_fold(AIR_ICMP, AIR_CC_ULT, UINT64_MAX, 0, &r) && r == 0);
  assert(air_sccp_fold(AIR_SEXT, 1, 0xff, 0, &r) && r == UINT64_MAX);
  assert(air_sccp_fold(AIR_ZEXT, 1, 0x1ff, 0, &r) && r == 0xff);
}

/* Block 0 branches on an immediate; block 2 is unreachable when it is zero. */
static void check_branch_fold(int cond) {
  AirValue v[] = {
    {.op=AIR_IMM, .imm=(uint64_t)cond},
    {.op=AIR_IMM, .imm=1},
    {.op=AIR_IMM, .imm=1},
    {.op=AIR_ADD, .a=2, .b=2}, /* in block 2: only folds when reachable */
    {.op=AIR_IMM, .imm=0},
  };
  AirBlock b[] = {
    {.end=1, .exit=AIR_JNZ, .result=0, .target=2},
    {.start=1, .end=2, .exit=AIR_JMP, .target=3},
    {.start=2, .end=4, .exit=AIR_JMP, .target=3},
    {.start=4, .end=5, .exit=AIR_RET, .result=4},
  };
  AirFunction f = {.v=v, .nv=5, .block=b, .nb=4};
  assert(air_valid(&f));
  AirSccpStats st = air_sccp(&f);
  assert(air_valid(&f));
  assert(b[0].exit == AIR_JMP && b[0].target == (cond ? 2u : 1u));
  assert(st.branches == 1);
  if (cond) assert(v[3].op == AIR_IMM && v[3].imm == 2);
  else assert(v[3].op == AIR_ADD); /* unreachable block is not rewritten */
}

/* Diamond join: the phi meet decides whether the read is a constant. */
static void check_phi_meet(int second) {
  AirValue v[] = {
    {.op=AIR_ARG},
    {.op=AIR_IMM, .imm=21}, {.op=AIR_VSET, .a=1, .imm=0},
    {.op=AIR_IMM, .imm=(uint64_t)second}, {.op=AIR_VSET, .a=3, .imm=0},
    {.op=AIR_VGET, .imm=0},
  };
  AirBlock b[] = {
    {.end=1, .exit=AIR_JNZ, .result=0, .target=2},
    {.start=1, .end=3, .exit=AIR_JMP, .target=3},
    {.start=3, .end=5, .exit=AIR_JMP, .target=3},
    {.start=5, .end=6, .exit=AIR_RET, .result=5},
  };
  AirVar slots[1] = {{.type=AIR_I64}};
  AirFunction f = {.v=v, .nv=6, .block=b, .nb=4, .vars=slots, .nvars=1, .argc=1};
  assert(air_valid(&f));
  (void)air_sccp(&f);
  assert(air_valid(&f));
  if (second == 21) {
    assert(v[5].op == AIR_IMM && v[5].imm == 21);
  } else {
    assert(v[5].op == AIR_VGET); /* mixed incoming values are overdefined */
  }
}

/* A join with one executable predecessor keeps the constant even if the other
 * arm is dead, which a naive whole-CFG meet would lose. */
static void check_unreachable_phi(void) {
  AirValue v[] = {
    {.op=AIR_IMM, .imm=0},                       /* 0: condition */
    {.op=AIR_IMM, .imm=7}, {.op=AIR_VSET, .a=1}, /* 1-2: dead arm */
    {.op=AIR_IMM, .imm=9}, {.op=AIR_VSET, .a=3}, /* 3-4: live arm */
    {.op=AIR_VGET, .imm=0},                      /* 5: join */
  };
  AirBlock b[] = {
    {.end=1, .exit=AIR_JNZ, .result=0, .target=2},
    {.start=1, .end=3, .exit=AIR_JMP, .target=3},
    {.start=3, .end=5, .exit=AIR_JMP, .target=3},
    {.start=5, .end=6, .exit=AIR_RET, .result=5},
  };
  AirVar slots[1] = {{.type=AIR_I64}};
  AirFunction f = {.v=v, .nv=6, .block=b, .nb=4, .vars=slots, .nvars=1};
  assert(air_valid(&f));
  (void)air_sccp(&f);
  assert(air_valid(&f));
  assert(b[0].exit == AIR_JMP && b[0].target == 1); /* zero -> fallthrough */
  assert(v[5].op == AIR_IMM && v[5].imm == 7);
}

int main(void) {
  check_lattice();
  check_fold_rules();
  check_branch_fold(0);
  check_branch_fold(1);
  check_phi_meet(21);
  check_phi_meet(22);
  check_unreachable_phi();
  return 0;
}
