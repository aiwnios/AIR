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

/* Both finite targets participate in the meet. A genuine indirect source
 * that changes a slot must invalidate the optimistic constant. */
static void check_indirect_sccp(unsigned variant) {
  AirRawAsm asms[2]={{.x64_fragment=AIR_X64_FRAGMENT_ELF_LABEL,.nrelocs=1},
                     {.x64_fragment=AIR_X64_FRAGMENT_ELF_LABEL,.nrelocs=1,.reloc_start=1}};
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=21},
    {.op=AIR_VSET,.type=AIR_U64,.a=1},
    {.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK},
    {.op=AIR_VGET,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=22},
    {.op=AIR_VSET,.type=AIR_U64,.a=5},
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK,.aux=1},
    {.op=AIR_VGET,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=3},
    {.op=AIR_ADD,.type=AIR_U64,.a=9,.b=10}
  };
  AirBlock b[]={{.end=3,.exit=AIR_JMPI,.result=0},
    {.start=3,.end=8,.exit=AIR_RET,.result=4},
    {.start=8,.end=12,.exit=AIR_RET,.result=11}};
  AirVar slots[1]={{.type=AIR_U64}};
  AirFunction f={.v=v,.nv=12,.block=b,.nb=3,.vars=slots,.nvars=1,.argc=1,
    .asms=asms,.nasms=2,.is_aot=1};
  if(variant==1){b[1].exit=AIR_JMPI;b[1].result=7;} /* cyclic union, conflicting incoming values */
  if(variant==2)v[8].imm=AIR_X64_GRAPH_LABEL_MARK;
  AirValue copy[12];memcpy(copy,v,sizeof v);
  assert(air_valid(&f));
  AirSccpStats st=air_sccp_indirect(&f);
  assert(air_valid(&f));
  if(!variant)assert(st.folds==3&&v[4].imm==21&&v[9].imm==21&&v[11].imm==24&&v[11].op==AIR_IMM);
  else if(variant==1)assert(!st.folds&&v[9].op==AIR_VGET&&v[11].op==AIR_ADD);
  else assert(!st.folds&&!st.blocks&&!memcmp(copy,v,sizeof v));
}
static void check_wide_indirect_sccp(int unknown) {
  enum {N=128,M=N+2};
  AirValue v[M];AirBlock b[N];memset(v,0,sizeof v);memset(b,0,sizeof b);
  v[0]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=123};
  v[1]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=0};
  v[2]=(AirValue){.op=unknown?AIR_ARG:AIR_LADDR,.type=AIR_U64,.aux=unknown?0:1};
  b[0]=(AirBlock){.end=3,.exit=AIR_JMPI,.result=2};
  for(unsigned k=1;k<N;k++){
    v[k+2]=(AirValue){.op=AIR_VGET,.type=AIR_U64};
    b[k]=(AirBlock){.start=k+2,.end=k+3,.exit=k+1<N?AIR_NEXT:AIR_RET,.result=k+2};
  }
  AirVar slots[1]={{.type=AIR_U64}};
  AirFunction f={.v=v,.nv=M,.block=b,.nb=N,.vars=slots,.nvars=1,.argc=1};
  assert(air_valid(&f));
  AirSccpStats st=air_sccp_indirect(&f);
  assert(air_valid(&f));
  assert(st.folds==(unknown?0:N-1)&&st.blocks==(unknown?0:N));
  for(unsigned k=1;k<N;k++)assert(v[k+2].op==(unknown?AIR_VGET:AIR_IMM));
}

static uint32_t sc_rng=0x5badb00b;
static unsigned sc_pick(unsigned n){sc_rng=sc_rng*1664525u+1013904223u;return (sc_rng>>8)%n;}
static uint64_t sc_eval(const AirFunction *f,uint64_t arg,int *ended){
  uint64_t vals[128]={0},slot=0;unsigned k=0;
  *ended=0;
  for(unsigned steps=0;steps<128;steps++){
    const AirBlock *b=&f->block[k];
    for(unsigned i=b->start;i<b->end;i++){
      const AirValue *v=&f->v[i];
      switch(v->op){
      case AIR_ARG: vals[i]=arg;break;
      case AIR_IMM: vals[i]=v->imm;break;
      case AIR_ADD: vals[i]=vals[v->a]+vals[v->b];break;
      case AIR_XOR: vals[i]=vals[v->a]^vals[v->b];break;
      case AIR_VGET: vals[i]=slot;break;
      case AIR_VSET: slot=vals[v->a];break;
      case AIR_LADDR: vals[i]=(unsigned)v->aux;break;
      case AIR_SELECT: vals[i]=vals[v->a]?vals[v->b]:vals[v->c];break;
      case AIR_NOP:break;
      default:assert(0);
      }
    }
    switch(b->exit){
    case AIR_RET:*ended=1;return vals[b->result];
    case AIR_JMP:k=b->target;break;
    case AIR_JMPI:k=(unsigned)vals[b->result];break;
    case AIR_JNZ:k=vals[b->result]?b->target:k+1;break;
    case AIR_NEXT:++k;break;
    default:assert(0);
    }
    assert(k<f->nb);
  }
  return 0;
}
static void check_random_indirect_sccp(void){
  unsigned folds=0;
  for(unsigned trial=0;trial<2000;trial++){
    AirValue v[128]={0},old[128];AirBlock b[16]={0},ob[16];AirVar slot={.type=AIR_U64};
    for(unsigned k=0;k<16;k++){
      unsigned i=8*k;
      v[i]=(AirValue){.op=AIR_ARG,.type=AIR_U64};
      v[i+1]=(AirValue){.op=k&&sc_pick(2)?AIR_VGET:AIR_IMM,.type=AIR_U64,.imm=sc_pick(8)};
      if(v[i+1].op==AIR_VGET)v[i+1].imm=0;
      v[i+2]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=sc_pick(8)};
      v[i+3]=(AirValue){.op=sc_pick(2)?AIR_ADD:AIR_XOR,.type=AIR_U64,.a=i+1,.b=i+2};
      v[i+4]=(AirValue){.op=sc_pick(2)||!k?AIR_VSET:AIR_NOP,.type=AIR_U64,.a=i+3};
      v[i+5]=(AirValue){.op=AIR_LADDR,.type=AIR_U64,.aux=sc_pick(16)};
      v[i+6]=(AirValue){.op=AIR_LADDR,.type=AIR_U64,.aux=sc_pick(16)};
      v[i+7]=(AirValue){.op=AIR_SELECT,.type=AIR_U64,.a=i,.b=i+5,.c=i+6};
      AirExit exit=k==15?AIR_RET:k==0?AIR_JMPI:
          (AirExit[]){AIR_RET,AIR_JMP,AIR_JMPI,AIR_NEXT,AIR_JNZ}[sc_pick(5)];
      b[k]=(AirBlock){.start=i,.end=i+8,.exit=exit,.target=sc_pick(16),
                       .result=exit==AIR_JMPI?i+7:i+3};
    }
    AirFunction f={.v=v,.nv=128,.block=b,.nb=16,.vars=&slot,.nvars=1,.argc=1};
    assert(air_valid(&f));memcpy(old,v,sizeof old);memcpy(ob,b,sizeof ob);
    AirFunction orig=f;orig.v=old;orig.block=ob;
    AirSccpStats st=air_sccp_indirect(&f);folds+=st.folds;
    assert(air_valid(&f));
    for(unsigned arg=0;arg<8;arg++){
      int eo,en;
      uint64_t a=sc_eval(&orig,arg,&eo),x=sc_eval(&f,arg,&en);
      assert(eo==en&&a==x);
    }
  }
  assert(folds);
}

int main(void) {
  check_random_indirect_sccp();
  for(unsigned i=0;i<3;i++)check_indirect_sccp(i);
  check_wide_indirect_sccp(0);check_wide_indirect_sccp(1);
  check_lattice();
  check_fold_rules();
  check_branch_fold(0);
  check_branch_fold(1);
  check_phi_meet(21);
  check_phi_meet(22);
  check_unreachable_phi();
  return 0;
}
