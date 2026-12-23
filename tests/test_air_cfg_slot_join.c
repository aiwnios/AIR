#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
/* The bootstrap variant runs this same oracle against the checked-in
 * AIRRules snapshot instead of the build-tree generated C. */
#if defined(AIR_FORCE_BOOTSTRAP_RULES) && AIR_FORCE_BOOTSTRAP_RULES
#undef AIR_USE_GENERATED_REWRITE_RULES
#endif
#include <assert.h>
#include <stdio.h>
#include "air/air.h"
#include "air/interpret.h"
#include "air/text.h"
#include "air/cfg_phi_branch.h"
#include "air/cfg_loop_test.h"
#include "air/cfg_edge_split.h"
#include "air/cfg_phi_merge.h"
#if defined(__linux__) && defined(__x86_64__)
#define AIR_CFG_TEST_NATIVE AIR_TARGET_X64_SYSV
#elif defined(__linux__) && defined(__riscv) && __riscv_xlen==64
#define AIR_CFG_TEST_NATIVE AIR_TARGET_RV64
#elif defined(__linux__) && defined(__aarch64__)
#define AIR_CFG_TEST_NATIVE AIR_TARGET_AARCH64
#endif

#if defined(AIR_CFG_TEST_NATIVE)
#include <sys/mman.h>
#endif

enum {
  LEFT=1, RIGHT=2, EXTRA=3, JOIN=4, EXIT=5, NB=6, NV=17,
  LEFT_LIT=3, RIGHT_ARG=5, RIGHT_LIT=6, RIGHT_SET=7,
  EXTRA_ARG=8, EXTRA_LIT=9, LOCAL=12, READ=13
};
static const char program[]=
  "air 3\nfn diamond u64 u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = imm u64 0 0 0 0 31\n"
  "2 = vset u64 1 0 0 0 0\n"
  "jnz 0 2\n"
  "block 1\n3 = imm u64 0 0 0 0 17\n4 = vset u64 3 0 0 0 0\njmp 4\n"
  "block 2\n"
  "5 = arg u64 0 0 0 0 0\n"
  "6 = imm u64 0 0 0 0 17\n"
  "7 = vset u64 6 0 0 0 0\n"
  "jmp 4\n"
  "block 3\n" /* An unreachable conflicting predecessor must not count. */
  "8 = arg u64 0 0 0 0 0\n"
  "9 = imm u64 0 0 0 0 47\n"
  "10 = vset u64 9 0 0 0 0\n"
  "jmp 4\n"
  "block 4\n"
  "11 = imm u64 0 0 0 0 43\n"
  "12 = nop u64 0 0 0 0 0\n"
  "13 = vget u64 0 0 0 0 0\n"
  "14 = imm u64 0 0 0 0 3\n"
  "15 = mul u64 13 14 0 0 0\n"
  "ret 15\n"
  "block 5\n16 = vget u64 0 0 0 0 0\nret 16\n";

static AirTextProgram *fixture(void) {
  AirTextProgram *p=air_text_parse(program,sizeof program-1,NULL);
  assert(p);
  AirFunction *f=air_text_function(p);
  assert(f->nb==NB && f->nv==NV && air_valid(f));
  f->v[READ].line=77;
  f->vars[0].uses=6;
  return p;
}

static uint64_t interpreted(const AirFunction *f,uint64_t arg) {
  uint64_t got=UINT64_MAX;
  assert(air_interpret_scalar(f,&arg,1,100,&got)==AIR_INTERPRET_OK);
  return got;
}

#if defined(AIR_CFG_TEST_NATIVE)
static void check_native(const AirFunction *f,uint64_t first,uint64_t next) {
  AirMachineCode mc={0};
  assert(air_compile_copy(AIR_CFG_TEST_NATIVE,f,&mc) && mc.size);
  void *exec=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(exec!=MAP_FAILED);
  memcpy(exec,mc.bytes,mc.size);
  __builtin___clear_cache((char *)exec,(char *)exec+mc.size);
  assert(!mprotect(exec,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t)=exec;
  for (uint64_t n=0;n<1024;n++) assert(fn(n)==(n?next:first));
  assert(!munmap(exec,mc.size));
  air_machine_code_dispose(&mc);
}
#endif

static void check_equal(void) {
  AirTextProgram *a=fixture(), *b=fixture();
  AirFunction *base=air_text_function(a), *f=air_text_function(b);
  AirCfgSlotJoinGraph g;
  assert(air_cfg_open_slot_join_graph(f,&g));
  assert(g.pred[JOIN]==(air_cfg_bit(LEFT)|air_cfg_bit(RIGHT)));
  AirCfgSlotJoin fact={.bits=UINT64_MAX};
  assert(air_cfg_query_slot_join(&g,EXIT,0,&fact)==AIR_CFG_SLOT_JOIN_UNREACHABLE);
  assert(air_cfg_query_slot_join(&g,0,0,&fact)==AIR_CFG_SLOT_JOIN_ENTRY);
  assert(air_cfg_query_slot_join(&g,JOIN,1,&fact)==AIR_CFG_SLOT_JOIN_UNSUPPORTED);
  assert(fact.bits==UINT64_MAX);
  assert(air_cfg_query_slot_join(&g,JOIN,0,&fact)==AIR_CFG_SLOT_JOIN_EQUAL);
  assert(fact.slot==0 && fact.target==JOIN && fact.type==AIR_U64 && fact.bits==17);
  assert(fact.arms[AIR_CFG_EDGE_JUMP]==g.pred[JOIN]);
  assert(!fact.arms[AIR_CFG_EDGE_NEXT] && !fact.arms[AIR_CFG_EDGE_TAKEN] &&
         !fact.arms[AIR_CFG_EDGE_NOT_TAKEN]);
  AirCfgPhiOperands unsigned_inputs;
  assert(air_match_phi_operands(f,JOIN,READ,&unsigned_inputs) &&
         unsigned_inputs.type==AIR_U64 && unsigned_inputs.count==2);
  AirCfgSlotJoinRead p={0};
  assert(!air_cfg_prove_join_read(&g,EXIT,16,&p));
  assert(!air_cfg_prove_join_read(&g,JOIN,RIGHT_LIT,&p));
  assert(!air_cfg_prove_join_read(&g,JOIN,READ+1,&p));
  assert(!p.owner);
  assert(air_cfg_prove_join_read(&g,JOIN,READ,&p) && p.owner==f && p.read==READ);
  assert(!air_cfg_commit_join_read(base,&p)); /* Foreign clone. */
  assert(air_cfg_commit_join_read(f,&p));
  assert(!air_cfg_commit_join_read(f,&p)); /* This is no longer a VGET. */
  assert(f->v[READ].op==AIR_IMM && f->v[READ].type==AIR_U64 && f->v[READ].imm==17 &&
         f->v[READ].line==77 && f->vars[0].uses==5);
  assert(air_valid(f) && !memcmp(base->block,f->block,NB*sizeof *f->block));
  for (unsigned i=0;i<NV;i++) if (i!=READ) assert(!memcmp(&base->v[i],&f->v[i],sizeof *f->v));
  for (uint64_t n=0;n<1024;n++) {
    assert(interpreted(base,n)==51);
    assert(interpreted(f,n)==51);
  }
#if defined(AIR_CFG_TEST_NATIVE)
  check_native(base,51,51);
  check_native(f,51,51);
#endif
  air_text_free(b);
  air_text_free(a);
}

static void check_arm_kinds(void) {
  for (unsigned test=0;test<3;test++) {
    AirTextProgram *t=fixture();
    AirFunction *f=air_text_function(t);
    f->v[EXTRA_LIT].imm=17;
    if (test==0) { /* RIGHT taken -> join, false -> EXTRA -> join. */
      f->block[RIGHT].exit=AIR_JNZ;
      f->block[RIGHT].result=RIGHT_ARG;
      f->block[EXTRA].exit=AIR_NEXT;
    } else {
      f->block[RIGHT].target=EXTRA;
      if (test==1) f->block[EXTRA].exit=AIR_NEXT;
      else {
        f->block[EXTRA].exit=AIR_JNZ;
        f->block[EXTRA].result=EXTRA_ARG;
        f->block[EXTRA].target=EXIT; /* Not-taken -> join. */
      }
    }
    AirCfgSlotJoinGraph g;
    AirCfgSlotJoin join;
    assert(air_cfg_open_slot_join_graph(f,&g));
    assert(air_cfg_query_slot_join(&g,JOIN,0,&join)==AIR_CFG_SLOT_JOIN_EQUAL);
    assert(join.arms[AIR_CFG_EDGE_JUMP]==air_cfg_bit(LEFT) && join.bits==17);
    assert(join.arms[AIR_CFG_EDGE_TAKEN]==(test==0?air_cfg_bit(RIGHT):0));
    assert(join.arms[AIR_CFG_EDGE_NEXT]==(test!=2?air_cfg_bit(EXTRA):0));
    assert(join.arms[AIR_CFG_EDGE_NOT_TAKEN]==(test==2?air_cfg_bit(EXTRA):0));
    AirCfgSlotJoinRead proof;
    assert(air_cfg_prove_join_read(&g,JOIN,READ,&proof));
    assert(air_cfg_commit_join_read(f,&proof)); /* public edit not just query */
    assert(interpreted(f,0)==51 && interpreted(f,1)==(test==2?17:51));
    air_text_free(t);
  }
}

static void check_known_and_unknown(void) {
  for (unsigned test=0;test<6;test++) {
    AirTextProgram *t=fixture();
    AirFunction *f=air_text_function(t);
    AirCfgSlotJoinGraph g;
    AirCfgSlotJoinRead p={0};
    assert(air_cfg_open_slot_join_graph(f,&g));
    assert(air_cfg_prove_join_read(&g,JOIN,READ,&p));
    AirCfgSlotJoinStatus status;
    uint64_t witness;
    switch (test) {
    case 0:
      f->v[RIGHT_LIT].imm=19; status=AIR_CFG_SLOT_JOIN_DIFFERENT; witness=57; break;
    case 1:
      f->v[RIGHT_SET].op=AIR_NOP; status=AIR_CFG_SLOT_JOIN_INHERITED; witness=93; break;
    case 2:
      f->v[RIGHT_SET].a=RIGHT_ARG; status=AIR_CFG_SLOT_JOIN_UNKNOWN_VALUE; witness=3; break;
    case 3:
      f->block[RIGHT].target=EXTRA;
      f->block[EXTRA].exit=AIR_JNZ;
      f->block[EXTRA].result=EXTRA_ARG; status=AIR_CFG_SLOT_JOIN_DUPLICATE; witness=141; break;
    case 4:
      f->v[LOCAL]=(AirValue){.type=AIR_U64,.op=AIR_VSET,.a=11};
      status=AIR_CFG_SLOT_JOIN_EQUAL; witness=129; break;
    default:
      f->block[0].exit=AIR_JMP; status=AIR_CFG_SLOT_JOIN_EQUAL; witness=51; break;
    }
    assert(air_cfg_open_slot_join_graph(f,&g));
    AirCfgSlotJoin fact={.bits=UINT64_MAX};
    assert(air_cfg_query_slot_join(&g,JOIN,0,&fact)==status);
    if (status==AIR_CFG_SLOT_JOIN_DIFFERENT) {
      assert(fact.arms[AIR_CFG_EDGE_JUMP]==(air_cfg_bit(LEFT)|air_cfg_bit(RIGHT)));
      assert(!fact.bits);
    } else if (status!=AIR_CFG_SLOT_JOIN_EQUAL) assert(fact.bits==UINT64_MAX);
    AirValue saved=f->v[READ];
    AirCfgSlotJoinRead now={0};
    assert(!air_cfg_prove_join_read(&g,JOIN,READ,&now) && !now.owner);
    assert(!air_cfg_commit_join_read(f,&p));
    assert(!memcmp(&saved,&f->v[READ],sizeof saved) && f->vars[0].uses==6);
    assert(interpreted(f,1)==witness);
    if (test==0) {
      assert(interpreted(f,0)==51);
#if defined(AIR_CFG_TEST_NATIVE)
      check_native(f,51,57);
#endif
    }
    air_text_free(t);
  }
}

static void check_stale_and_effects(void) {
  for (unsigned test=0;test<10;test++) {
    AirTextProgram *t=fixture();
    AirFunction *f=air_text_function(t);
    AirCfgSlotJoinGraph g;
    AirCfgSlotJoinRead p={0};
    assert(air_cfg_open_slot_join_graph(f,&g) && air_cfg_prove_join_read(&g,JOIN,READ,&p));
    switch (test) {
    case 0: f->v[LEFT_LIT].imm=f->v[RIGHT_LIT].imm=19; break; /* Equal, different bits. */
    case 1: /* Same inputs, different exact arms. */
      f->v[EXTRA_LIT].imm=17; f->block[RIGHT].target=EXTRA; break;
    case 2: f->v[LOCAL]=(AirValue){.type=AIR_U64,.op=AIR_LOAD,.a=11,.aux=8}; break;
    case 3: f->v[LOCAL]=(AirValue){.type=AIR_U64,.op=AIR_STORE,.a=11,.b=11,.aux=8}; break;
    case 4:
      f->calls=calloc(1,sizeof *f->calls); assert(f->calls);
      f->ncalls=f->callcap=1;
      f->v[LOCAL]=(AirValue){.type=AIR_U64,.op=AIR_CALL,.a=11};
      break;
    case 5: /* A pointer escapes via the private-looking slot: not admitted. */
      f->frame_size=8;
      f->v[RIGHT_LIT]=(AirValue){.type=AIR_U64,.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8};
      break;
    case 6: f->v[READ].debug_location=42; break;
    case 7: f->v[RIGHT_SET].a=NV; break;
    case 8: f->block[EXTRA].target=NB; break; /* malformed unreachable code */
    case 9: f->bc_fail_fn=1; break;
    }
    assert(air_valid(f)==(test!=7 && test!=8));
    bool ok=air_cfg_open_slot_join_graph(f,&g);
    assert(ok==(test<2));
    if (ok) { AirCfgSlotJoinRead now; assert(air_cfg_prove_join_read(&g,JOIN,READ,&now)); }
    else { assert(!g.owner); }
    AirValue values[NV]; memcpy(values,f->v,sizeof values);
    AirBlock blocks[NB]; memcpy(blocks,f->block,sizeof blocks);
    AirVar var=f->vars[0];
    assert(!air_cfg_commit_join_read(f,&p));
    assert(!memcmp(values,f->v,sizeof values) && !memcmp(blocks,f->block,sizeof blocks));
    assert(f->vars[0].uses==var.uses && f->vars[0].type==var.type);
    air_text_free(t);
  }
}

/* Three distinct dynamic operands, with both taken/fallthrough edges and
 * two inputs defined in a different block from their incoming edge. */
enum { PH_LEFT=1, PH_LEFT_EDGE=2, PH_HIDDEN=3, PH_RIGHT=5,
       PH_MIDDLE=6, PH_MIDDLE_EDGE=7, PH_JOIN=8, PH_STOP=9 };
static const char dynamic_phi[] =
  "air 3\nfn dynphi i64 u64 i64 i64 i64\nslot i64\n"
  "block 0\n0 = arg u64 0 0 0 0 0\njnz 0 4\n"
  "block 1\n1 = arg i64 0 0 0 0 1\n2 = sext i64 1 0 0 1 0\n"
  "3 = imm i64 0 0 0 0 5\n4 = add i64 2 3 0 0 0\n"
  "5 = vset i64 4 0 0 0 0\n6 = arg u64 0 0 0 0 0\njnz 6 9\n"
  "block 2\njmp 8\n"
  "block 3\n7 = imm i64 0 0 0 0 44\n8 = vset i64 7 0 0 0 0\njmp 8\n"
  "block 4\n9 = arg u64 0 0 0 0 0\n10 = imm u64 0 0 0 0 1\n"
  "11 = icmp bool 9 10 0 0 0\njnz 11 6\n"
  "block 5\n12 = arg i64 0 0 0 0 3\n13 = sext i64 12 0 0 2 0\n"
  "14 = imm i64 0 0 0 0 3\n15 = mul i64 13 14 0 0 0\n"
  "16 = vset i64 15 0 0 0 0\n17 = arg u64 0 0 0 0 0\njnz 17 8\n"
  "block 6\n18 = arg i64 0 0 0 0 2\n19 = sext i64 18 0 0 4 0\n"
  "20 = imm i64 0 0 0 0 7\n21 = sub i64 19 20 0 0 0\n"
  "22 = vset i64 21 0 0 0 0\njmp 7\n"
  "block 7\n23 = arg u64 0 0 0 0 0\n24 = imm u64 0 0 0 0 1\n"
  "25 = icmp bool 23 24 0 1 0\njnz 25 9\n"
  "block 8\n26 = vget i64 0 0 0 0 0\nret 26\n"
  "block 9\n27 = imm i64 0 0 0 0 99\nret 27\n";

static void check_dynamic_phi(void) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(dynamic_phi,sizeof dynamic_phi-1,&e);
  if (!p) fprintf(stderr,"parse %u: %s\n",e.line,e.message);
  assert(p);
  AirFunction *f=air_text_function(p);
  AirCfgPhiOperands fact;
  AirValue original_values[28];
  AirBlock original_blocks[10];
  memcpy(original_values,f->v,sizeof original_values);
  memcpy(original_blocks,f->block,sizeof original_blocks);
  assert(air_match_phi_operands(f,PH_JOIN,26,&fact) && air_cfg_phi_operands_current(f,&fact));
  assert(fact.join==PH_JOIN && fact.read==26 && fact.slot==0 && fact.count==3 && fact.type==AIR_I64);
  assert(!fact.loop_members && !fact.cyclic_graph && fact.preheader==AIR_CFG_NO_BLOCK);
  const AirCfgPhiOperand *a=fact.operands;
  assert(a[0].pred==PH_LEFT_EDGE && a[0].def_block==PH_LEFT &&
         a[0].kind==AIR_CFG_EDGE_JUMP && a[0].definition==5 && a[0].value==4);
  assert(a[1].pred==PH_RIGHT && a[1].def_block==PH_RIGHT &&
         a[1].kind==AIR_CFG_EDGE_TAKEN && a[1].definition==16 && a[1].value==15);
  assert(a[2].pred==PH_MIDDLE_EDGE && a[2].def_block==PH_MIDDLE &&
         a[2].kind==AIR_CFG_EDGE_NOT_TAKEN && a[2].definition==22 && a[2].value==21);
  for(unsigned i=0;i<fact.count;i++) {
    assert(a[i].type==AIR_I64 && f->v[a[i].value].op!=AIR_IMM);
  }
  assert(!memcmp(original_values,f->v,sizeof original_values) &&
         !memcmp(original_blocks,f->block,sizeof original_blocks));

#if defined(AIR_CFG_TEST_NATIVE)
  AirMachineCode mc={0};
  assert(air_compile_copy(AIR_CFG_TEST_NATIVE,f,&mc) && mc.size);
  void *exec=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(exec!=MAP_FAILED);
  memcpy(exec,mc.bytes,mc.size);
  __builtin___clear_cache((char *)exec,(char *)exec+mc.size);
  assert(!mprotect(exec,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t,uint64_t,uint64_t,uint64_t)=exec;
#endif
  for (uint64_t n=0;n<1024;n++) {
    uint64_t vals[]={n%3,n*17,n*8388609,n*89}, got;
    unsigned src=1+(unsigned)vals[0], width=src==1?8:src==2?32:16;
    uint64_t sign=UINT64_C(1)<<(width-1);
    uint64_t low=((vals[src]&(2*sign-1))^sign)-sign;
    uint64_t want=src==1?low+5:src==2?low-7:low*3;
    assert(air_interpret_scalar(f,vals,4,100,&got)==AIR_INTERPRET_OK && got==want);
#if defined(AIR_CFG_TEST_NATIVE)
    assert(fn(vals[0],vals[1],vals[2],vals[3])==want);
#endif
  }
#if defined(AIR_CFG_TEST_NATIVE)
  assert(!munmap(exec,mc.size));
  air_machine_code_dispose(&mc);
#endif

  AirCfgPhiOperands other={.count=99};
  f->block[PH_LEFT].target=PH_HIDDEN; /* Adds a fourth structural operand. */
  assert(!air_cfg_phi_operands_current(f,&fact));
  assert(air_match_phi_operands(f,PH_JOIN,26,&other) && other.count==4);
  assert(other.operands[1].pred==PH_HIDDEN && other.operands[1].value==7);
  f->block[PH_LEFT].target=PH_STOP;
  f->v[5].op=AIR_NOP; /* No last write, even along the unique predecessor trail. */
  other.count=99;
  assert(!air_match_phi_operands(f,PH_JOIN,26,&other) && other.count==99);
  f->v[5]=original_values[5];
  f->v[22].type=AIR_U64; /* Same width, wrong signedness. */
  assert(!air_match_phi_operands(f,PH_JOIN,26,&other) && other.count==99);
  f->v[22]=original_values[22];
  f->block[PH_MIDDLE_EDGE].target=PH_JOIN; /* Same source, two physical arms. */
  assert(!air_match_phi_operands(f,PH_JOIN,26,&other) && other.count==99);
  f->block[PH_MIDDLE_EDGE]=original_blocks[PH_MIDDLE_EDGE];
  f->v[8].op=AIR_LOAD; f->v[8].a=7; f->v[8].aux=8;
  assert(air_valid(f)); /* Hidden block is valid, but outside the effect model. */
  assert(!air_match_phi_operands(f,PH_JOIN,26,&other) && other.count==99);
  f->v[8].a=8; /* Also reject a malformed operand, before querying it. */
  assert(!air_match_phi_operands(f,PH_JOIN,26,&other) && other.count==99);
  assert(!air_match_phi_operands(f,PH_JOIN,27,&other));
  air_text_free(p);
}

/* Two different dynamic SSA inputs, each forces some nonzero bit. A
 * third structural input is made reachable by the stale-proof control. */
enum { BR_LEFT=1, BR_RIGHT=3, BR_EXTRA=4, BR_JOIN=5, BR_TRUE=7 };
static const char phi_branch[] =
  "air 3\nfn phibr u64 u64 u64 u64 u64\nslot u64\n"
  "block 0\n0 = arg u64 0 0 0 0 0\njnz 0 3\n"
  "block 1\n1 = arg u64 0 0 0 0 3\n2 = arg u64 0 0 0 0 1\n"
  "3 = imm u64 0 0 0 0 1\n4 = or u64 2 3 0 0 0\n"
  "5 = vset u64 4 0 0 0 0\njmp 5\n"
  "block 2\n6 = imm u64 0 0 0 0 88\nret 6\n"
  "block 3\n7 = arg u64 0 0 0 0 2\n8 = imm u64 0 0 0 0 16\n"
  "9 = or u64 7 8 0 0 0\n10 = vset u64 9 0 0 0 0\njmp 5\n"
  "block 4\n11 = imm u64 0 0 0 0 0\n12 = vset u64 11 0 0 0 0\njmp 5\n"
  "block 5\n13 = arg u64 0 0 0 0 3\n14 = imm u64 0 0 0 0 73\n"
  "15 = nop u64 0 0 0 0 0\n16 = vget u64 0 0 0 0 0\n"
  "17 = imm u64 0 0 0 0 0\n18 = icmp bool 16 17 0 1 0\njnz 18 7\n"
  "block 6\n19 = imm u64 0 0 0 0 99\nret 19\n"
  "block 7\n20 = vget u64 0 0 0 0 0\nret 20\n";

static AirTextProgram *phi_branch_fixture(bool effect) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(phi_branch,sizeof phi_branch-1,&e);
  if (!p) fprintf(stderr,"parse %u: %s\n",e.line,e.message);
  assert(p);
  AirFunction *f=air_text_function(p);
  if (effect)
    f->v[15]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=13,.b=14,
                         .aux=AIR_MEM_VOLATILE|8};
  assert(air_valid(f));
  return p;
}

static void check_phi_branch_consumer(void) {
  unsigned last[21]={0};
  AirAllocation loc={.last=last,.cap=21};
  AirTextProgram *p=phi_branch_fixture(false),*q=phi_branch_fixture(false);
  AirFunction *base=air_text_function(p), *f=air_text_function(q);
  AirValue saved[21];
  memcpy(saved,f->v,sizeof saved);
  assert(air_rewrite_phi_literal_branch(f,&loc,BR_JOIN));
  assert(f->block[BR_JOIN].exit==AIR_JMP && f->block[BR_JOIN].target==BR_TRUE);
  assert(!memcmp(saved,f->v,sizeof saved));
  for (uint64_t n=0;n<1024;n++) {
    uint64_t args[]={n%2,n*17,n*8388609,0}, a,b;
    uint64_t want=args[0]?args[2]|16:args[1]|1;
    assert(air_interpret_scalar(base,args,4,100,&a)==AIR_INTERPRET_OK && a==want);
    assert(air_interpret_scalar(f,args,4,100,&b)==AIR_INTERPRET_OK && b==want);
  }
  air_text_free(q);

  AirCfgPhiTest test;
  AirCfgPhiOperands operands;
  AirCfgPhiBranch proof;
  assert(air_cfg_match_phi_test(base,BR_JOIN,&test));
  assert(air_cfg_query_phi_operands_for_branch(base,BR_JOIN,test.read,&operands));
  assert(air_cfg_prove_phi_outcomes(base,&test,&operands,&proof));
  base->v[8].imm=0; /* The same incoming value ID no longer proves nonzero. */
  assert(!air_cfg_commit_phi_branch(base,&loc,&proof) && base->block[BR_JOIN].exit==AIR_JNZ);
  base->v[8].imm=16;
  base->block[BR_LEFT].exit=AIR_JNZ; base->block[BR_LEFT].result=4;
  base->block[BR_LEFT].target=BR_EXTRA;
  base->block[2].exit=AIR_JMP; base->block[2].result=0; base->block[2].target=BR_JOIN;
  assert(air_valid(base) && !air_cfg_commit_phi_branch(base,&loc,&proof) &&
         base->block[BR_JOIN].exit==AIR_JNZ);
  air_text_free(p);

  for(unsigned bad=0;bad<6;bad++) {
    p=phi_branch_fixture(false); f=air_text_function(p);
    switch (bad) {
    case 0: f->v[5].a=2; break; /* Unconstrained dynamic argument. */
    case 1: f->v[9]=(AirValue){.op=AIR_IMM,.type=AIR_U64}; break; /* Conflicts. */
    case 2: f->block[BR_RIGHT].exit=AIR_JNZ; f->block[BR_RIGHT].result=9;
            f->block[BR_RIGHT].target=BR_EXTRA; f->block[BR_EXTRA].exit=AIR_JMP;
            f->block[BR_EXTRA].target=BR_JOIN; f->v[12].op=AIR_NOP; break;
    case 3: f->v[2]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=1,
                               .aux=AIR_MEM_VOLATILE|8}; break;
    case 4: f->v[17].imm=17; break; /* Mask no longer refutes equality on right. */
    case 5: f->v[17].type=AIR_I64; break;
    }
    assert(air_valid(f) && !air_rewrite_phi_literal_branch(f,&loc,BR_JOIN));
    assert(f->block[BR_JOIN].exit==AIR_JNZ);
    air_text_free(p);
  }

  p=phi_branch_fixture(true); f=air_text_function(p);
  f->v[18].aux=AIR_CC_EQ;
  memset(last,0,sizeof last);
  assert(air_rewrite_phi_literal_branch(f,&loc,BR_JOIN) && f->block[BR_JOIN].exit==AIR_NEXT);
  assert(f->v[15].op==AIR_STORE && air_mem_is_volatile(&f->v[15]) && last[15]);
  air_text_free(p);

#if defined(AIR_CFG_TEST_NATIVE)
  p=phi_branch_fixture(true); f=air_text_function(p);
  AirMachineCode mc={0}; AirRelocs rel={0};
  assert(air_compile_detailed(AIR_CFG_TEST_NATIVE,f,&mc,&rel,NULL) && mc.size && !rel.count);
  /* Blocks are renumbered by unreachable-block cleanup: find the join by
   * its volatile store and check that it branches to the VGET return arm,
   * while the literal false arm is gone. */
  unsigned join2=UINT32_MAX;
  for(unsigned k=0;k<f->nb;k++)
    for(unsigned i=f->block[k].start;i<f->block[k].end;i++)
      if(f->v[i].op==AIR_STORE && air_mem_is_volatile(&f->v[i])) join2=k;
  assert(join2!=UINT32_MAX && f->block[join2].exit==AIR_JMP);
  unsigned arm2=f->block[join2].target;
  assert(arm2<f->nb && f->block[arm2].exit==AIR_RET);
  int arm2_reads_slot=0, arm2_is_false=0;
  for(unsigned i=f->block[arm2].start;i<f->block[arm2].end;i++) {
    arm2_reads_slot|=f->v[i].op==AIR_VGET;
    arm2_is_false|=f->v[i].op==AIR_IMM && f->v[i].imm==99;
  }
  assert(arm2_reads_slot && !arm2_is_false);
  void *exec=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(exec!=MAP_FAILED);
  memcpy(exec,mc.bytes,mc.size);
  __builtin___clear_cache((char *)exec,(char *)exec+mc.size);
  assert(!mprotect(exec,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t,uint64_t,uint64_t,uint64_t *)=exec;
  for (uint64_t n=0;n<1024;n++) {
    uint64_t cell=0,x=n*17,y=n*8388609;
    assert(fn(n%2,x,y,&cell)==(n%2?y|16:x|1) && cell==73);
  }
  assert(!munmap(exec,mc.size));
  air_machine_code_dispose(&mc); air_relocs_dispose(&rel); air_text_free(p);
#endif
}

/* Real induction: preheader supplies x|1, the latch supplies the
 * previous header value plus two, and a separate slot counts iterations. */
enum { LP_PRE, LP_HEAD, LP_DEAD, LP_LATCH, LP_RETURN, LP_UNREACH };
static const char loop_phi[] =
  "air 3\nfn loopphi u64 u64 u64\nslot u64\nslot u64\n"
  "block 0\n0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 1\n"
  "2 = or u64 0 1 0 0 0\n3 = vset u64 2 0 0 0 0\n"
  "4 = arg u64 0 0 0 0 1\n5 = add u64 4 1 0 0 0\n"
  "6 = vset u64 5 0 0 0 1\njmp 1\n"
  "block 1\n7 = vget u64 0 0 0 0 0\n8 = imm u64 0 0 0 0 0\n"
  "9 = icmp bool 7 8 0 1 0\njnz 9 3\n"
  "block 2\n10 = imm u64 0 0 0 0 44\nret 10\n"
  "block 3\n11 = vget u64 0 0 0 0 0\n12 = imm u64 0 0 0 0 2\n"
  "13 = add u64 11 12 0 0 0\n14 = vset u64 13 0 0 0 0\n"
  "15 = vget u64 0 0 0 0 1\n16 = imm u64 0 0 0 0 1\n"
  "17 = sub u64 15 16 0 0 0\n18 = vset u64 17 0 0 0 1\njnz 17 1\n"
  "block 4\n19 = vget u64 0 0 0 0 0\nret 19\n"
  "block 5\n20 = imm u64 0 0 0 0 99\n21 = vset u64 20 0 0 0 0\njmp 1\n";

static void check_loop_phi(void) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(loop_phi,sizeof loop_phi-1,&e);
  if (!p) fprintf(stderr,"parse %u: %s\n",e.line,e.message);
  assert(p);
  AirFunction *f=air_text_function(p);
  assert(air_valid(f));
  AirValue saved[22];
  AirBlock blocks[6];
  memcpy(saved,f->v,sizeof saved);
  memcpy(blocks,f->block,sizeof blocks);
  AirCfgPhiOperands fact;
  assert(air_match_phi_operands(f,LP_HEAD,7,&fact) &&
         air_cfg_phi_operands_current(f,&fact));
  assert(fact.count==2 && fact.preheader==LP_PRE && fact.cyclic_graph &&
         fact.loop_members==(air_cfg_bit(LP_HEAD)|air_cfg_bit(LP_LATCH)));
  const AirCfgPhiOperand *a=fact.operands;
  assert(a[0].pred==LP_PRE && a[0].value==2 && a[0].definition==3 &&
         a[0].type==AIR_U64 && a[0].kind==AIR_CFG_EDGE_JUMP && !a[0].backedge);
  assert(a[1].pred==LP_LATCH && a[1].def_block==LP_LATCH && a[1].value==13 &&
         a[1].definition==14 && a[1].type==AIR_U64 && a[1].kind==AIR_CFG_EDGE_TAKEN &&
         a[1].backedge && f->v[a[1].value].a==11 && f->v[11].op==AIR_VGET);
  assert(!memcmp(saved,f->v,sizeof saved) && !memcmp(blocks,f->block,sizeof blocks));

#if defined(AIR_CFG_TEST_NATIVE)
  AirMachineCode mc={0};
  assert(air_compile_copy(AIR_CFG_TEST_NATIVE,f,&mc) && mc.size);
  void *exec=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(exec!=MAP_FAILED);
  memcpy(exec,mc.bytes,mc.size);
  __builtin___clear_cache((char *)exec,(char *)exec+mc.size);
  assert(!mprotect(exec,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t,uint64_t)=exec;
#endif
  for (uint64_t n=0;n<512;n++) {
    uint64_t args[]={n*17,n%63}, got;
    uint64_t want=(args[0]|1)+2*(args[1]+1);
    assert(air_interpret_scalar(f,args,2,1000,&got)==AIR_INTERPRET_OK && got==want);
#if defined(AIR_CFG_TEST_NATIVE)
    assert(fn(args[0],args[1])==want);
#endif
  }
#if defined(AIR_CFG_TEST_NATIVE)
  assert(!munmap(exec,mc.size));
  air_machine_code_dispose(&mc);
#endif

  AirCfgPhiOperands invalid={.count=99};
  f->v[14].a=11; /* Structurally valid new operand, stale former identity. */
  assert(!air_cfg_phi_operands_current(f,&fact));
  assert(air_match_phi_operands(f,LP_HEAD,7,&invalid) && invalid.operands[1].value==11);
  f->v[14]=saved[14];
  f->block[LP_LATCH].exit=AIR_JMP; f->block[LP_LATCH].result=0;
  assert(!air_cfg_phi_operands_current(f,&fact));
  assert(air_match_phi_operands(f,LP_HEAD,7,&invalid) &&
         invalid.operands[1].kind==AIR_CFG_EDGE_JUMP && invalid.operands[1].backedge);
  for (unsigned bad=0;bad<6;bad++) {
    memcpy(f->v,saved,sizeof saved);
    memcpy(f->block,blocks,sizeof blocks);
    switch (bad) {
    case 0: f->v[14].op=AIR_NOP; break; /* Missing direct latch write. */
    case 1: f->v[14].type=AIR_I64; break;
    case 2: f->block[LP_PRE].exit=AIR_JNZ; f->block[LP_PRE].result=0;
            f->block[LP_PRE].target=LP_LATCH; break; /* Irreducible extra entry. */
    case 3: f->block[LP_PRE].exit=AIR_JNZ; f->block[LP_PRE].result=0;
            f->block[LP_PRE].target=LP_HEAD; break; /* Duplicate physical arms. */
    case 4: f->v[12]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=11,.aux=8}; break;
    case 5: f->block[LP_PRE].exit=AIR_JNZ; f->block[LP_PRE].result=0;
            f->block[LP_PRE].target=LP_UNREACH; break; /* Second external entry to head. */
    }
    invalid.count=99;
    assert(!air_match_phi_operands(f,LP_HEAD,7,&invalid) && invalid.count==99);
    assert(!air_cfg_phi_operands_current(f,&fact));
  }
  memcpy(f->v,saved,sizeof saved);
  memcpy(f->block,blocks,sizeof blocks);
  /* A guard-style preheader: one arm enters the header, the other leaves
   * the loop. It is still the unique outside entry. */
  f->block[LP_PRE].exit=AIR_JNZ; f->block[LP_PRE].result=4;
  f->block[LP_PRE].target=LP_RETURN;
  assert(air_match_phi_operands(f,LP_HEAD,7,&fact));
  memcpy(f->v,saved,sizeof saved);
  memcpy(f->block,blocks,sizeof blocks);
  /* Both producers qualify, but an out-of-loop user forbids the edit. */
  f->v[13]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=3};
  assert(air_match_phi_operands(f,LP_HEAD,7,&fact));
  AirCfgPhiTest test;
  AirCfgPhiBranch edit;
  assert(air_cfg_match_phi_test(f,LP_HEAD,&test));
  assert(!air_cfg_prove_phi_outcomes(f,&test,&fact,&edit));
  assert(air_cfg_query_phi_operands_for_branch(f,LP_HEAD,7,&invalid)==
         !!AIR_EXPERIMENTAL_LOOP_PHI_BRANCH);
  unsigned last[22]={0};
  AirAllocation loc={.last=last,.cap=22};
  assert(!air_rewrite_phi_literal_branch(f,&loc,LP_HEAD));
#if defined(AIR_CFG_TEST_NATIVE)
  AirRelocs rel={0};
  assert(air_compile_detailed(AIR_CFG_TEST_NATIVE,f,&mc,&rel,NULL));
  /* The PHI literal rule still refuses this out-of-loop read, but the
   * separate loop-test rule proves both incoming values nonzero and
   * removes the never-false header test. */
#if AIR_EXPERIMENTAL_LOOP_TEST
  assert(f->block[LP_HEAD].exit==AIR_JMP);
#else
  assert(f->block[LP_HEAD].exit==AIR_JNZ);
#endif
  air_machine_code_dispose(&mc); air_relocs_dispose(&rel);
#endif
  air_text_free(p);
}

/* A loop with a separate countdown and an outer zero-trip bypass.
 * The preheader and latch supply different dynamic, provably nonzero
 * values; only the header comparison reads that slot. */
enum { FL_PRE=1, FL_HEAD=2, FL_OTHER=3, FL_LATCH=4, FL_DONE=5 };
static const char fold_loop[] =
  "air 3\nfn foldloop u64 u64 u64 u64 u64\nslot u64\nslot u64\n"
  "block 0\n0 = arg u64 0 0 0 0 0\n1 = zero bool 0 0 0 0 0\njnz 1 5\n"
  "block 1\n2 = arg u64 0 0 0 0 1\n3 = imm u64 0 0 0 0 1\n"
  "4 = or u64 2 3 0 0 0\n5 = vset u64 4 0 0 0 0\n"
  "6 = arg u64 0 0 0 0 0\n7 = vset u64 6 0 0 0 1\njmp 2\n"
  "block 2\n8 = arg u64 0 0 0 0 3\n9 = nop u64 0 0 0 0 0\n"
  "10 = imm u64 0 0 0 0 1\n11 = nop u64 0 0 0 0 0\n"
  "12 = nop u64 0 0 0 0 0\n13 = vget u64 0 0 0 0 0\n"
  "14 = imm u64 0 0 0 0 0\n15 = icmp bool 13 14 0 1 0\njnz 15 4\n"
  "block 3\n16 = imm u64 0 0 0 0 88\nret 16\n"
  "block 4\n17 = arg u64 0 0 0 0 2\n18 = imm u64 0 0 0 0 16\n"
  "19 = or u64 17 18 0 0 0\n20 = vset u64 19 0 0 0 0\n"
  "21 = vget u64 0 0 0 0 1\n22 = imm u64 0 0 0 0 1\n"
  "23 = sub u64 21 22 0 0 0\n24 = vset u64 23 0 0 0 1\njnz 23 2\n"
  "block 5\n25 = imm u64 0 0 0 0 91\nret 25\n";

static AirTextProgram *fold_loop_fixture(bool taken,bool effects) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(fold_loop,sizeof fold_loop-1,&e);
  if (!p) fprintf(stderr,"parse %u: %s\n",e.line,e.message);
  assert(p);
  AirFunction *f=air_text_function(p);
  if (!taken) {
    f->v[15].aux=AIR_CC_EQ;
    f->block[FL_HEAD].target=FL_DONE;
    f->block[FL_OTHER].exit=AIR_JMP;
    f->block[FL_OTHER].target=FL_LATCH;
    f->block[FL_OTHER].result=0;
  }
  if (effects) {
    f->v[9]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=8,.aux=AIR_MEM_VOLATILE|8};
    f->v[11]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=9,.b=10};
    f->v[12]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=8,.b=11,.aux=AIR_MEM_VOLATILE|8};
  }
  assert(air_valid(f));
  return p;
}

static void check_loop_phi_consumer(void) {
  unsigned last[26]={0};
  AirAllocation loc={.last=last,.cap=26};
  for (unsigned taken=0;taken<2;taken++) {
    AirTextProgram *p=fold_loop_fixture(taken,false),*q=fold_loop_fixture(taken,false);
    AirFunction *base=air_text_function(p), *f=air_text_function(q);
    AirValue values[26];
    memcpy(values,f->v,sizeof values);
    AirExit expected=AIR_EXPERIMENTAL_LOOP_PHI_BRANCH?(taken?AIR_JMP:AIR_NEXT):AIR_JNZ;
    assert(air_rewrite_phi_literal_branch(f,&loc,FL_HEAD)==!!AIR_EXPERIMENTAL_LOOP_PHI_BRANCH);
    assert(f->block[FL_HEAD].exit==expected);
    assert(!memcmp(values,f->v,sizeof values));
    for (uint64_t n=0;n<256;n++) {
      uint64_t args[]={n%32,n*17,n*8388609,0},a,b;
      assert(air_interpret_scalar(base,args,4,1000,&a)==AIR_INTERPRET_OK && a==91);
      assert(air_interpret_scalar(f,args,4,1000,&b)==AIR_INTERPRET_OK && b==a);
    }
    air_text_free(q); air_text_free(p);

#if defined(AIR_CFG_TEST_NATIVE)
    p=fold_loop_fixture(taken,true); f=air_text_function(p);
    AirMachineCode mc={0}; AirRelocs rel={0};
    assert(air_compile_detailed(AIR_CFG_TEST_NATIVE,f,&mc,&rel,NULL) && mc.size && !rel.count);
    assert(f->block[FL_HEAD].exit==expected);
    void *exec=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(exec!=MAP_FAILED);
    memcpy(exec,mc.bytes,mc.size);
    __builtin___clear_cache((char *)exec,(char *)exec+mc.size);
    assert(!mprotect(exec,mc.size,PROT_READ|PROT_EXEC));
    uint64_t (*fn)(uint64_t,uint64_t,uint64_t,uint64_t *)=exec;
    for (uint64_t n=0;n<256;n++) {
      uint64_t cell=37;
      assert(fn(n%32,n*17,n*8388609,&cell)==91 && cell==37+n%32);
    }
    assert(!munmap(exec,mc.size));
    air_machine_code_dispose(&mc); air_relocs_dispose(&rel); air_text_free(p);
#endif
  }

  for (unsigned bad=0;bad<6;bad++) {
    AirTextProgram *p=fold_loop_fixture(true,false);
    AirFunction *f=air_text_function(p);
    switch (bad) {
    case 0: f->v[17]=(AirValue){.op=AIR_VGET,.type=AIR_U64}; break; /* Unproven recurrence. */
    case 1: f->v[19]=(AirValue){.op=AIR_IMM,.type=AIR_U64}; break; /* Conflicting latch. */
    case 2: f->v[25]=(AirValue){.op=AIR_VGET,.type=AIR_U64}; break; /* Read after loop. */
    case 3: f->block[0].target=FL_LATCH; break; /* Irreducible extra entry. */
    case 4: f->v[15].aux=AIR_CC_EQ; break; /* Only surviving edge would be an exit. */
    case 5: f->v[3].imm=0; break; /* Preheader no longer proves nonzero. */
    }
    assert(air_valid(f) && !air_rewrite_phi_literal_branch(f,&loc,FL_HEAD) &&
           f->block[FL_HEAD].exit==AIR_JNZ);
    air_text_free(p);
  }
  if (!AIR_EXPERIMENTAL_LOOP_PHI_BRANCH) return;
  AirTextProgram *p=fold_loop_fixture(true,false);
  AirFunction *f=air_text_function(p);
  AirCfgPhiTest test;
  AirCfgPhiOperands operands;
  AirCfgPhiBranch stale;
  assert(air_cfg_match_phi_test(f,FL_HEAD,&test) &&
         air_cfg_query_phi_operands_for_branch(f,FL_HEAD,test.read,&operands) &&
         air_cfg_prove_phi_outcomes(f,&test,&operands,&stale));
  f->v[18].imm=0;
  assert(!air_cfg_commit_phi_branch(f,&loc,&stale) && f->block[FL_HEAD].exit==AIR_JNZ);
  f->v[18].imm=16;
  f->block[FL_LATCH].exit=AIR_JMP;
  f->block[FL_LATCH].result=0;
  assert(!air_cfg_commit_phi_branch(f,&loc,&stale) && f->block[FL_HEAD].exit==AIR_JNZ);
  air_text_free(p);
}

/* Separate loop latches write different dynamic words. The unrelated
 * tally slot records which latch ran and is read outside the loop. */
enum { ML_HEAD=2, ML_BAIL=3, ML_EVEN=9, ML_ODD=10, ML_READ=10, ML_EVEN_VALUE=43, ML_ODD_VALUE=47 };
static const char multi_latch_phi[] =
  "air 3\nfn mlphi u64 u64 u64 u64\nslot u64\nslot u64\nslot u64\n"
  "block 0\n0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 0\n"
  "2 = vset u64 1 0 0 0 2\n3 = zero bool 0 0 0 0 0\njnz 3 8\n"
  "block 1\n4 = arg u64 0 0 0 0 1\n5 = imm u64 0 0 0 0 1\n"
  "6 = or u64 4 5 0 0 0\n7 = vset u64 6 0 0 0 0\n"
  "8 = arg u64 0 0 0 0 0\n9 = vset u64 8 0 0 0 1\njmp 2\n"
  "block 2\n10 = vget u64 0 0 0 0 0\n11 = imm u64 0 0 0 0 0\n"
  "12 = icmp bool 10 11 0 1 0\njnz 12 4\n"
  "block 3\n13 = imm u64 0 0 0 0 3735928559\nret 13\n"
  "block 4\n14 = vget u64 0 0 0 0 1\n15 = imm u64 0 0 0 0 1\n"
  "16 = and u64 14 15 0 0 0\njnz 16 7\n"
  "block 5\n17 = nop u64 0 0 0 0 0\n18 = nop u64 0 0 0 0 0\n"
  "19 = nop u64 0 0 0 0 0\n20 = nop u64 0 0 0 0 0\n"
  "21 = vget u64 0 0 0 0 2\n22 = imm u64 0 0 0 0 256\n"
  "23 = add u64 21 22 0 0 0\n24 = vset u64 23 0 0 0 2\n"
  "25 = vget u64 0 0 0 0 1\n26 = imm u64 0 0 0 0 1\n"
  "27 = sub u64 25 26 0 0 0\n28 = vset u64 27 0 0 0 1\njnz 27 9\n"
  "block 6\njmp 8\n"
  "block 7\n29 = nop u64 0 0 0 0 0\n30 = nop u64 0 0 0 0 0\n"
  "31 = nop u64 0 0 0 0 0\n32 = nop u64 0 0 0 0 0\n"
  "33 = vget u64 0 0 0 0 2\n34 = imm u64 0 0 0 0 1\n"
  "35 = add u64 33 34 0 0 0\n36 = vset u64 35 0 0 0 2\n"
  "37 = vget u64 0 0 0 0 1\n38 = sub u64 37 34 0 0 0\n"
  "39 = vset u64 38 0 0 0 1\njnz 38 10\n"
  "block 8\n40 = vget u64 0 0 0 0 2\nret 40\n"
  "block 9\n41 = arg u64 0 0 0 0 1\n42 = imm u64 0 0 0 0 2\n"
  "43 = or u64 41 42 0 0 0\n44 = vset u64 43 0 0 0 0\njmp 2\n"
  "block 10\n45 = arg u64 0 0 0 0 2\n46 = imm u64 0 0 0 0 16\n"
  "47 = or u64 45 46 0 0 0\n48 = vset u64 47 0 0 0 0\njmp 2\n"
  "block 11\n49 = imm u64 0 0 0 0 33\nret 49\n";

static void check_multi_latch_phi(void) {
  unsigned last[50]={0};
  AirAllocation loc={.last=last,.cap=50};
  for (unsigned conflict=0;conflict<2;conflict++) {
    AirTextError e={0};
    AirTextProgram *p=air_text_parse(multi_latch_phi,sizeof multi_latch_phi-1,&e);
    AirTextProgram *q=air_text_parse(multi_latch_phi,sizeof multi_latch_phi-1,&e);
    if (!p || !q) fprintf(stderr,"parse %u: %s\n",e.line,e.message);
    assert(p && q);
    AirFunction *base=air_text_function(p), *f=air_text_function(q);
    if (conflict) {
      /* Only the odd route changes; the first two incoming facts remain. */
      base->v[ML_ODD_VALUE-1].imm=0;
      f->v[ML_ODD_VALUE-1].imm=0;
    }
    assert(air_valid(base));
    AirCfgPhiOperands fact;
    assert(air_match_phi_operands(base,ML_HEAD,ML_READ,&fact));
    assert(fact.count==3 && fact.preheader==1 && fact.operands[0].value==6 &&
           !fact.operands[0].backedge && fact.operands[1].pred==ML_EVEN &&
           fact.operands[1].value==ML_EVEN_VALUE && fact.operands[1].backedge &&
           fact.operands[2].pred==ML_ODD && fact.operands[2].value==ML_ODD_VALUE &&
           fact.operands[2].backedge);
    bool should_fold=AIR_EXPERIMENTAL_LOOP_PHI_BRANCH && !conflict;
    assert(air_rewrite_phi_literal_branch(f,&loc,ML_HEAD)==should_fold);
    assert(f->block[ML_HEAD].exit==(should_fold?AIR_JMP:AIR_JNZ));
    assert(!memcmp(f->v,base->v,50*sizeof *f->v));
#if defined(AIR_CFG_TEST_NATIVE)
    AirTextProgram *r=air_text_parse(multi_latch_phi,sizeof multi_latch_phi-1,NULL);
    assert(r);
    AirFunction *native=air_text_function(r);
    native->v[ML_ODD_VALUE-1]=base->v[ML_ODD_VALUE-1];
    AirMachineCode mc={0}; AirRelocs rel={0};
    assert(air_compile_detailed(AIR_CFG_TEST_NATIVE,native,&mc,&rel,NULL) && mc.size && !rel.count);
    assert(native->block[ML_HEAD].exit==(should_fold?AIR_JMP:AIR_JNZ));
    void *exec=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(exec!=MAP_FAILED);
    memcpy(exec,mc.bytes,mc.size);
    __builtin___clear_cache((char *)exec,(char *)exec+mc.size);
    assert(!mprotect(exec,mc.size,PROT_READ|PROT_EXEC));
    uint64_t (*fn)(uint64_t,uint64_t,uint64_t)=exec;
#endif
    for (uint64_t n=0;n<128;n++) {
      uint64_t trips=n%24, args[]={trips,n*17,conflict?0:n*8388609},a,b;
      /* On odd latch conflict, a subsequent header must see the zero.
       * With zero or one trip there is no such subsequent read. */
      uint64_t want=conflict && trips>1 && trips!=2?3735928559:
                    (trips/2)*256+(trips+1)/2;
      assert(air_interpret_scalar(base,args,3,2000,&a)==AIR_INTERPRET_OK && a==want);
      assert(air_interpret_scalar(f,args,3,2000,&b)==AIR_INTERPRET_OK && b==a);
#if defined(AIR_CFG_TEST_NATIVE)
      assert(fn(args[0],args[1],args[2])==want);
#endif
    }
#if defined(AIR_CFG_TEST_NATIVE)
    assert(!munmap(exec,mc.size));
    air_machine_code_dispose(&mc); air_relocs_dispose(&rel); air_text_free(r);
#endif
    if (!conflict) {
      /* A distinct reachable self-loop is outside this header's proof.
       * Observation remains available; edit refuses a multi-loop graph. */
      base->block[8].exit=AIR_JMP; base->block[8].target=11; base->block[8].result=0;
      base->block[11].exit=AIR_JMP; base->block[11].target=11; base->block[11].result=0;
      assert(air_valid(base) && air_match_phi_operands(base,ML_HEAD,ML_READ,&fact));
      assert(!air_cfg_query_phi_operands_for_branch(base,ML_HEAD,ML_READ,&fact));
      assert(!air_rewrite_phi_literal_branch(base,&loc,ML_HEAD));
    }
    air_text_free(q); air_text_free(p);
  }
}

/* Both incoming edges reach the header through a local test of the same
 * slot: the preheader on its fallthrough arm, the latch on its taken arm. */
enum { LT_PRE=0, LT_HEAD=1, LT_EXIT=2, LT_BODY=3, LT_DONE=4 };
static const char loop_test_evidence[] =
  "air 3\nfn looptest u64 u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = vset u64 0 0 0 0 0\n"
  "2 = vget u64 0 0 0 0 0\n"
  "3 = imm u64 0 0 0 0 0\n"
  "4 = icmp bool 2 3 0 0 0\n"
  "jnz 4 2\n"
  "block 1\n"
  "5 = vget u64 0 0 0 0 0\n"
  "6 = imm u64 0 0 0 0 0\n"
  "7 = icmp bool 5 6 0 1 0\n"
  "jnz 7 3\n"
  "block 2\n"
  "8 = imm u64 0 0 0 0 42\n"
  "ret 8\n"
  "block 3\n"
  "9 = vget u64 0 0 0 0 0\n"
  "10 = imm u64 0 0 0 0 1\n"
  "11 = sub u64 9 10 0 0 0\n"
  "12 = and u64 9 11 0 0 0\n"
  "13 = vset u64 12 0 0 0 0\n"
  "14 = vget u64 0 0 0 0 0\n"
  "15 = imm u64 0 0 0 0 0\n"
  "16 = icmp bool 14 15 0 1 0\n"
  "jnz 16 1\n"
  "block 4\n"
  "17 = imm u64 0 0 0 0 7\n"
  "ret 17\n";

static void check_loop_test_evidence(void) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(loop_test_evidence,sizeof loop_test_evidence-1,&e);
  if (!p) fprintf(stderr,"parse %u: %s\n",e.line,e.message);
  assert(p);
  AirTextProgram *q=air_text_parse(loop_test_evidence,sizeof loop_test_evidence-1,&e);
  assert(q);
  AirFunction *f=air_text_function(p), *base=air_text_function(q);
  AirCfgLoopTest proof;
  assert(air_cfg_prove_loop_test(f,LT_HEAD,&proof));
  assert(proof.truth && proof.query.mask==5 && proof.preheader==air_cfg_bit(LT_PRE) &&
         proof.latch==air_cfg_bit(LT_BODY) && proof.tested==(air_cfg_bit(LT_PRE)|air_cfg_bit(LT_BODY)) &&
         !proof.valued);
  unsigned last[18]={0};
  AirAllocation loc={.last=last,.cap=18};
  assert(air_cfg_commit_loop_test(f,&loc,&proof) && f->block[LT_HEAD].exit==AIR_JMP &&
         f->block[LT_HEAD].target==LT_BODY);
  for (uint64_t n=0;n<512;n++) {
    uint64_t arg[]={n*37},want,got;
    assert(air_interpret_scalar(base,arg,1,1000,&want)==AIR_INTERPRET_OK);
    assert(air_interpret_scalar(f,arg,1,1000,&got)==AIR_INTERPRET_OK && got==want);
  }
  air_text_free(q);
  /* Disagreeing incoming tests are refused, not met by majority. */
  p=air_text_parse(loop_test_evidence,sizeof loop_test_evidence-1,&e);
  assert(p);
  f=air_text_function(p);
  f->v[4].aux=AIR_CC_NE; /* Fallthrough into the header now proves false. */
  assert(air_valid(f) && !air_cfg_prove_loop_test(f,LT_HEAD,&proof));
  air_text_free(p);
  p=air_text_parse(loop_test_evidence,sizeof loop_test_evidence-1,&e);
  assert(p);
  f=air_text_function(p);
  f->block[LT_PRE].target=LT_BODY; /* A second outside entry into a member. */
  assert(air_valid(f) && !air_cfg_prove_loop_test(f,LT_HEAD,&proof));
  air_text_free(p);
}

/* Two sequential natural loops in one function: each header proves its own
 * complete incoming set, and committing one does not disturb the other. */
static const char two_loops[] =
  "air 3\nfn twoloops u64 u64 u64\nslot u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = vset u64 0 0 0 0 0\n"
  "2 = vget u64 0 0 0 0 0\n"
  "3 = imm u64 0 0 0 0 0\n"
  "4 = icmp bool 2 3 0 0 0\n"
  "jnz 4 2\n"
  "block 1\n"
  "5 = vget u64 0 0 0 0 0\n"
  "6 = imm u64 0 0 0 0 0\n"
  "7 = icmp bool 5 6 0 1 0\n"
  "jnz 7 7\n"
  "block 2\n"
  "8 = arg u64 0 0 0 0 1\n"
  "9 = vset u64 8 0 0 0 1\n"
  "10 = vget u64 0 0 0 0 1\n"
  "11 = imm u64 0 0 0 0 0\n"
  "12 = icmp bool 10 11 0 0 0\n"
  "jnz 12 4\n"
  "block 3\n"
  "13 = vget u64 0 0 0 0 1\n"
  "14 = imm u64 0 0 0 0 0\n"
  "15 = icmp bool 13 14 0 1 0\n"
  "jnz 15 5\n"
  "block 4\n"
  "16 = imm u64 0 0 0 0 99\n"
  "ret 16\n"
  "block 5\n"
  "17 = vget u64 0 0 0 0 1\n"
  "18 = imm u64 0 0 0 0 1\n"
  "19 = sub u64 17 18 0 0 0\n"
  "20 = and u64 17 19 0 0 0\n"
  "21 = vset u64 20 0 0 0 1\n"
  "22 = vget u64 0 0 0 0 1\n"
  "23 = imm u64 0 0 0 0 0\n"
  "24 = icmp bool 22 23 0 1 0\n"
  "jnz 24 3\n"
  "block 6\n"
  "jmp 4\n"
  "block 7\n"
  "25 = vget u64 0 0 0 0 0\n"
  "26 = imm u64 0 0 0 0 1\n"
  "27 = sub u64 25 26 0 0 0\n"
  "28 = and u64 25 27 0 0 0\n"
  "29 = vset u64 28 0 0 0 0\n"
  "30 = vget u64 0 0 0 0 0\n"
  "31 = imm u64 0 0 0 0 0\n"
  "32 = icmp bool 30 31 0 1 0\n"
  "jnz 32 1\n"
  "block 8\n"
  "33 = imm u64 0 0 0 0 7\n"
  "ret 33\n";

static void check_two_loops(void) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(two_loops,sizeof two_loops-1,&e);
  if (!p) fprintf(stderr,"parse %u: %s\n",e.line,e.message);
  assert(p);
  AirTextProgram *q=air_text_parse(two_loops,sizeof two_loops-1,&e);
  assert(q);
  AirFunction *f=air_text_function(p), *base=air_text_function(q);
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  assert(air_cfg_analyze_predecessors(f,&cfg,pred));
  assert(cfg.headers==(air_cfg_bit(1)|air_cfg_bit(3)));
  AirCfgLoopTest first, second;
  assert(air_cfg_prove_loop_test(f,1,&first) && first.truth &&
         first.preheader==air_cfg_bit(0) && first.latch==air_cfg_bit(7));
  assert(air_cfg_prove_loop_test(f,3,&second) && second.truth &&
         second.preheader==air_cfg_bit(2) && second.latch==air_cfg_bit(5));
  unsigned last[34]={0};
  AirAllocation loc={.last=last,.cap=34};
  assert(air_cfg_commit_loop_test(f,&loc,&first) && f->block[1].exit==AIR_JMP);
  assert(air_cfg_commit_loop_test(f,&loc,&second) && f->block[3].exit==AIR_JMP);
  for (uint64_t n=0;n<256;n++) {
    uint64_t args[]={n%32,n*17},want,got;
    assert(air_interpret_scalar(base,args,2,2000,&want)==AIR_INTERPRET_OK);
    assert(air_interpret_scalar(f,args,2,2000,&got)==AIR_INTERPRET_OK && got==want);
  }
  air_text_free(q); air_text_free(p);
}

/* A self-edge on the taken arm is one inductive fact; a conflicting first
 * entry still declines it. */
static const char self_loop[] =
  "air 3\nfn selfloop u64 u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = imm u64 0 0 0 0 5\n"
  "2 = vset u64 1 0 0 0 0\n"
  "jmp 1\n"
  "block 1\n"
  "3 = vget u64 0 0 0 0 0\n"
  "4 = imm u64 0 0 0 0 0\n"
  "5 = icmp bool 3 4 0 1 0\n"
  "jnz 5 1\n"
  "block 2\n"
  "6 = imm u64 0 0 0 0 42\n"
  "ret 6\n";

static void check_self_loop(void) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(self_loop,sizeof self_loop-1,&e);
  if (!p) fprintf(stderr,"parse %u: %s\n",e.line,e.message);
  assert(p);
  AirFunction *f=air_text_function(p);
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  assert(air_cfg_analyze_predecessors(f,&cfg,pred));
  assert((cfg.headers&air_cfg_bit(1)) && (pred[1]&air_cfg_bit(1)));
  AirCfgLoopTest proof;
  assert(air_cfg_prove_loop_test(f,1,&proof) && proof.truth &&
         proof.tested==air_cfg_bit(1) && proof.valued==air_cfg_bit(0));
  unsigned last[7]={0};
  AirAllocation loc={.last=last,.cap=7};
  assert(air_cfg_commit_loop_test(f,&loc,&proof) && f->block[1].exit==AIR_JMP);
  air_text_free(p);
  /* A first entry that proves the opposite outcome conflicts with the
   * self-edge's inductive fact. */
  p=air_text_parse(self_loop,sizeof self_loop-1,&e);
  assert(p);
  f=air_text_function(p);
  f->v[1].imm=0;
  assert(air_valid(f) && !air_cfg_prove_loop_test(f,1,&proof));
  air_text_free(p);
}

/* Named PHI edges bind by predecessor identity, never by array position. */
static void check_named_phi(void) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(dynamic_phi,sizeof dynamic_phi-1,&e);
  assert(p);
  AirFunction *f=air_text_function(p);
  unsigned a=99,b=99,c=99;
  assert(air_match_named_phi_triple(f,PH_JOIN,26,PH_RIGHT,PH_MIDDLE_EDGE,PH_LEFT_EDGE,&a,&b,&c));
  assert(a==15 && b==21 && c==4);
  /* The named order is independent of ascending predecessor order. */
  assert(air_match_named_phi_triple(f,PH_JOIN,26,PH_MIDDLE_EDGE,PH_LEFT_EDGE,PH_RIGHT,&a,&b,&c));
  assert(a==21 && b==4 && c==15);
  /* Two names cannot claim a three-predecessor join. */
  a=b=99;
  assert(!air_match_named_phi_pair(f,PH_JOIN,26,PH_LEFT_EDGE,PH_RIGHT,&a,&b));
  assert(a==99 && b==99);
  assert(!air_match_named_phi_triple(f,PH_JOIN,26,PH_RIGHT,PH_RIGHT,PH_LEFT_EDGE,&a,&b,&c));
  assert(!air_match_named_phi_triple(f,PH_JOIN,26,PH_RIGHT,PH_MIDDLE_EDGE,PH_STOP,&a,&b,&c));
  /* A snapshot is invalidated by any changed incoming identity. */
  AirCfgPhiOperands fact;
  assert(air_match_phi_operands(f,PH_JOIN,26,&fact) && air_cfg_phi_operands_current(f,&fact));
  AirValue saved=f->v[16];
  f->v[16].a=13;
  assert(!air_cfg_phi_operands_current(f,&fact));
  assert(air_match_named_phi_triple(f,PH_JOIN,26,PH_RIGHT,PH_MIDDLE_EDGE,PH_LEFT_EDGE,&a,&b,&c));
  f->v[16]=saved;
  /* A different slot read no longer describes this join. */
  f->v[26].imm=1;
  assert(!air_match_named_phi_triple(f,PH_JOIN,26,PH_RIGHT,PH_MIDDLE_EDGE,PH_LEFT_EDGE,&a,&b,&c));
  f->v[26].imm=0;
  /* Volatile memory and an escaping local address are outside the model. */
  AirValue saved8=f->v[8];
  f->v[8]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=7,.aux=AIR_MEM_VOLATILE|8};
  assert(air_valid(f));
  assert(!air_match_named_phi_triple(f,PH_JOIN,26,PH_RIGHT,PH_MIDDLE_EDGE,PH_LEFT_EDGE,&a,&b,&c));
  f->v[8]=(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=8};
  assert(air_valid(f));
  assert(!air_match_named_phi_triple(f,PH_JOIN,26,PH_RIGHT,PH_MIDDLE_EDGE,PH_LEFT_EDGE,&a,&b,&c));
  f->v[8]=saved8;
  assert(air_match_named_phi_triple(f,PH_JOIN,26,PH_RIGHT,PH_MIDDLE_EDGE,PH_LEFT_EDGE,&a,&b,&c));
  air_text_free(p);

  /* A loop join keeps its preheader and latch as distinct dynamic values. */
  p=air_text_parse(loop_phi,sizeof loop_phi-1,&e);
  assert(p);
  f=air_text_function(p);
  assert(air_match_named_phi_pair(f,LP_HEAD,7,LP_LATCH,LP_PRE,&a,&b));
  assert(a==13 && b==2);
  assert(air_match_named_phi_pair(f,LP_HEAD,7,LP_PRE,LP_LATCH,&a,&b));
  assert(a==2 && b==13);
  air_text_free(p);
}

/* A loop-header test is removable only when every incoming edge proves the
 * same outcome; the edit revalidates the whole graph first. */
static void check_loop_test(void) {
  AirTextError e={0};
  AirTextProgram *p=fold_loop_fixture(true,false);
  AirFunction *f=air_text_function(p);
  AirValue saved[26];
  memcpy(saved,f->v,sizeof saved);
  AirCfgLoopTest proof;
  assert(air_cfg_prove_loop_test(f,FL_HEAD,&proof));
  assert(proof.owner==f && proof.truth && proof.test.head==FL_HEAD &&
         proof.test.result==15 && proof.query.mask==5 &&
         proof.preheader==air_cfg_bit(FL_PRE) && proof.latch==air_cfg_bit(FL_LATCH) &&
         proof.type==AIR_U64 &&
         (proof.tested|proof.valued)==(proof.preheader|proof.latch));
  /* Stale facts cannot authorize an edit. */
  f->v[3].imm=0;
  unsigned stale_last[26]={0};
  AirAllocation stale_loc={.last=stale_last,.cap=26};
  assert(!air_cfg_commit_loop_test(f,&stale_loc,&proof) &&
         f->block[FL_HEAD].exit==AIR_JNZ);
  f->v[3]=saved[3];
  /* A changed slot read is a different test. */
  f->v[13].imm=1;
  assert(!air_cfg_prove_loop_test(f,FL_HEAD,&proof));
  f->v[13]=saved[13];
  air_text_free(p);

  /* Validated ordinary memory stays in place and does not block the fold:
   * it cannot name or change an addressless slot. */
  for (unsigned kind=0;kind<2;kind++) {
    p=fold_loop_fixture(true,false); f=air_text_function(p);
    f->v[9]=kind? (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=8}
                : (AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=8,.aux=AIR_MEM_VOLATILE|8};
    assert(air_valid(f) && air_cfg_prove_loop_test(f,FL_HEAD,&proof));
    unsigned mlast[26]={0};
    AirAllocation mloc={.last=mlast,.cap=26};
    assert(air_cfg_commit_loop_test(f,&mloc,&proof));
    assert(f->v[9].op==(kind?AIR_FRAME_ADDR:AIR_LOAD));
    if(!kind) assert(air_mem_is_volatile(&f->v[9]));
    air_text_free(p);
  }

  /* Atomic RMW and label-address formation remain uncertain and declined. */
  for (unsigned kind=0;kind<2;kind++) {
    p=fold_loop_fixture(true,false); f=air_text_function(p);
    f->v[9]=kind? (AirValue){.op=AIR_LADDR,.type=AIR_U64,.aux=1}
                : (AirValue){.op=AIR_ATOMIC_RMW,.type=AIR_U64,.a=8,.b=8,.aux=8};
    assert(air_valid(f) && !air_cfg_prove_loop_test(f,FL_HEAD,&proof));
    air_text_free(p);
  }

  /* A second outside predecessor breaks the single dominance entry. */
  p=fold_loop_fixture(true,false); f=air_text_function(p);
  f->block[0].target=FL_HEAD;
  assert(air_valid(f) && !air_cfg_prove_loop_test(f,FL_HEAD,&proof));
  f->block[0].target=FL_DONE;
  assert(air_cfg_prove_loop_test(f,FL_HEAD,&proof));
  /* Commit preserves runtime results and every live-out value. */
  AirTextProgram *q=fold_loop_fixture(true,false);
  AirFunction *base=air_text_function(q);
  unsigned last[26]={0};
  AirAllocation loc={.last=last,.cap=26};
  assert(air_cfg_commit_loop_test(f,&loc,&proof));
  assert(f->block[FL_HEAD].exit==AIR_JMP && f->block[FL_HEAD].target==FL_LATCH &&
         f->block[FL_HEAD].result==0);
  for (uint64_t n=0;n<256;n++) {
    uint64_t args[]={n%32,n*17,n*8388609,0},want,got;
    assert(air_interpret_scalar(base,args,4,1000,&want)==AIR_INTERPRET_OK);
    assert(air_interpret_scalar(f,args,4,1000,&got)==AIR_INTERPRET_OK && got==want);
  }
  air_text_free(q); air_text_free(p);

  /* Memory-bearing exit: a validated volatile access stays in the header
   * and the exit carries the loop's live-out slot value. */
  p=fold_loop_fixture(true,true);
  f=air_text_function(p);
  f->v[25]=(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=0};
  f->v[9].aux=8;  /* The scalar interpreter has no volatile contract. */
  f->v[12].aux=8;
  f->v[1]=(AirValue){.op=AIR_IMM,.type=AIR_BOOL}; /* Enter the loop. */
  q=fold_loop_fixture(true,true);
  base=air_text_function(q);
  base->v[25]=(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=0};
  base->v[9].aux=8;
  base->v[12].aux=8;
  base->v[1]=(AirValue){.op=AIR_IMM,.type=AIR_BOOL};
  assert(air_valid(base) && air_cfg_prove_loop_test(f,FL_HEAD,&proof));
  unsigned llive[26]={0};
  AirAllocation lloc={.last=llive,.cap=26};
  assert(air_cfg_commit_loop_test(f,&lloc,&proof));
  assert(f->v[9].op==AIR_LOAD && !air_mem_is_volatile(&f->v[9]) &&
         f->v[12].op==AIR_STORE);
  for (uint64_t n=0;n<256;n++) {
    uint64_t want,got;
    uint64_t args[]={1+n%31,n*17,n*8388609,64};
    int sa=air_interpret_memory(base,args,4,1000,256,&want);
    int sb=air_interpret_memory(f,args,4,1000,256,&got);
    if(sa||sb)fprintf(stderr,"DBG mem %d %d n=%llu\n",sa,sb,(unsigned long long)n);
    assert(sa==AIR_INTERPRET_OK && sb==AIR_INTERPRET_OK);
    assert(got==want);
  }
  air_text_free(q); air_text_free(p);
}

/* One checked edge split appends an empty bridge on an explicit arm into a
 * join; every old block ID and value stays in place. */
static void check_edge_split(void) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(loop_test_evidence,sizeof loop_test_evidence-1,&e);
  assert(p);
  AirFunction *f=air_text_function(p);
  AirValue values[18];
  AirBlock blocks[5];
  AirCfg before;
  uint64_t before_pred[AIR_CFG_MAX_BLOCKS];
  memcpy(values,f->v,sizeof values);
  memcpy(blocks,f->block,sizeof blocks);
  assert(air_cfg_analyze_predecessors(f,&before,before_pred));
  AirCfgEdgeSplit proof;
  assert(air_cfg_prove_edge_split(f,3,1,&proof));
  assert(proof.edge.from==3 && proof.edge.to==1 &&
         proof.edge.kind==AIR_CFG_EDGE_TAKEN && proof.bridge==f->nb);
  unsigned nb=f->nb, nv=f->nv;
  assert(air_cfg_commit_edge_split(f,&proof) && f->nb==nb+1 && f->nv==nv);
  assert(f->block[3].target==nb && f->block[nb].exit==AIR_JMP &&
         f->block[nb].target==1 && f->block[nb].start==nv && f->block[nb].end==nv &&
         f->block[nb].result==0);
  assert(!memcmp(values,f->v,sizeof values));
  for (unsigned k=0;k<nb;k++)
    if (k!=3) assert(!memcmp(&blocks[k],&f->block[k],sizeof(AirBlock)));
  AirCfg after;
  uint64_t after_pred[AIR_CFG_MAX_BLOCKS];
  assert(air_cfg_analyze_predecessors(f,&after,after_pred) && air_valid(f));
  assert(after_pred[nb]==air_cfg_bit(3) &&
         after_pred[1]==((before_pred[1]&~air_cfg_bit(3))|air_cfg_bit(nb)));
  for (unsigned k=0;k<nb;k++) assert(after.idom[k]==before.idom[k]);
#if defined(AIR_CFG_TEST_NATIVE)
  /* The bridge is a real block, so the object keeps its unconditional jump
   * (59 -> 64 bytes here); no value or memory operation is added. */
  AirTextProgram *r=air_text_parse(loop_test_evidence,sizeof loop_test_evidence-1,&e);
  assert(r);
  AirMachineCode mp={0}, ms={0};
  assert(air_compile_copy(AIR_CFG_TEST_NATIVE,air_text_function(r),&mp) && mp.size);
  assert(air_compile_copy(AIR_CFG_TEST_NATIVE,f,&ms) && ms.size);
  assert(ms.size>=mp.size);
  air_machine_code_dispose(&mp); air_machine_code_dispose(&ms);
  air_text_free(r);
#endif
  air_text_free(p);

  /* JMP arm into a join. */
  p=air_text_parse(two_loops,sizeof two_loops-1,&e);
  assert(p);
  f=air_text_function(p);
  assert(air_cfg_prove_edge_split(f,6,4,&proof));
  nb=f->nb;
  assert(proof.edge.kind==AIR_CFG_EDGE_JUMP && air_cfg_commit_edge_split(f,&proof));
  assert(f->block[6].target==nb && f->block[nb].exit==AIR_JMP &&
         f->block[nb].target==4 && air_valid(f));
  air_text_free(p);

  /* NEXT arm: make block 0 fall through to the header join. */
  p=air_text_parse(loop_test_evidence,sizeof loop_test_evidence-1,&e);
  assert(p);
  f=air_text_function(p);
  f->block[0].exit=AIR_NEXT;
  f->block[0].target=0;
  AirTextProgram *q=air_text_parse(loop_test_evidence,sizeof loop_test_evidence-1,&e);
  assert(q);
  AirFunction *base=air_text_function(q);
  base->block[0].exit=AIR_NEXT;
  base->block[0].target=0;
  assert(air_valid(f) && air_cfg_prove_edge_split(f,0,1,&proof));
  assert(proof.edge.kind==AIR_CFG_EDGE_NEXT);
  unsigned last[18]={0};
  AirAllocation loc={.last=last,.cap=18};
  assert(air_cfg_commit_edge_split(f,&proof));
  assert(f->block[0].exit==AIR_JMP && f->block[0].target==5);
  for (uint64_t n=0;n<512;n++) {
    uint64_t arg[]={n*37},want,got;
    assert(air_interpret_scalar(base,arg,1,1000,&want)==AIR_INTERPRET_OK);
    assert(air_interpret_scalar(f,arg,1,1000,&got)==AIR_INTERPRET_OK && got==want);
  }
  (void)loc;
  air_text_free(q); air_text_free(p);

  /* Not an edge, the implicit fallthrough arm, and a non-join destination. */
  p=air_text_parse(loop_test_evidence,sizeof loop_test_evidence-1,&e);
  assert(p);
  f=air_text_function(p);
  assert(!air_cfg_prove_edge_split(f,0,3,&proof));
  assert(!air_cfg_prove_edge_split(f,0,1,&proof));
  assert(!air_cfg_prove_edge_split(f,1,3,&proof));
  assert(!air_cfg_prove_edge_split(f,1,1,&proof));
  /* A stale proof cannot authorize a split after the arm moved. */
  assert(air_cfg_prove_edge_split(f,3,1,&proof));
  f->block[3].target=2;
  nb=f->nb;
  assert(!air_cfg_commit_edge_split(f,&proof) && f->nb==nb && f->block[3].target==2);
  air_text_free(p);
}

/* Two predecessors deliver the same exact value; retargeting one arm into
 * the empty bridge merges them into one incoming edge. */
static const char phi_merge[] =
  "air 3\nfn phimerge u64 u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = vset u64 0 0 0 0 0\n"
  "jnz 0 2\n"
  "block 1\n"
  "jmp 2\n"
  "block 2\n"
  "2 = vget u64 0 0 0 0 0\n"
  "3 = imm u64 0 0 0 0 0\n"
  "4 = icmp bool 2 3 0 1 0\n"
  "jnz 4 4\n"
  "block 3\n"
  "5 = imm u64 0 0 0 0 7\n"
  "ret 5\n"
  "block 4\n"
  "6 = imm u64 0 0 0 0 9\n"
  "ret 6\n";

static void check_phi_merge(void) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(phi_merge,sizeof phi_merge-1,&e);
  if (!p) fprintf(stderr,"parse %u: %s\n",e.line,e.message);
  assert(p);
  AirTextProgram *q=air_text_parse(phi_merge,sizeof phi_merge-1,&e);
  assert(q);
  AirFunction *f=air_text_function(p), *base=air_text_function(q);
  AirCfgPhiMerge proof;
  assert(air_cfg_prove_phi_merge(f,2,2,0,1,&proof));
  assert(proof.value==0 && proof.type==AIR_U64 && proof.old_exit==AIR_JNZ &&
         proof.old_target==2);
  unsigned last[7]={0};
  AirAllocation loc={.last=last,.cap=7};
  /* A stale proof cannot merge after its source arm moved. */
  f->block[0].target=3;
  assert(!air_cfg_commit_phi_merge(f,&proof) && f->block[0].target==3);
  f->block[0].target=2;
  assert(air_cfg_commit_phi_merge(f,&proof) && f->block[0].target==1);
  /* Both arms now reach the bridge, so the ordinary threading makes the
   * source terminator unconditional without touching values. */
  assert(f->nb==base->nb && f->nv==base->nv);
  for (uint64_t n=0;n<512;n++) {
    uint64_t arg[]={n*37},want,got;
    assert(air_interpret_scalar(base,arg,1,1000,&want)==AIR_INTERPRET_OK);
    assert(air_interpret_scalar(f,arg,1,1000,&got)==AIR_INTERPRET_OK && got==want);
  }
  air_text_free(q); air_text_free(p);

  /* A bridge that no longer reaches the join cannot merge, and neither
   * the join nor the source may be reused as the bridge. */
  p=air_text_parse(phi_merge,sizeof phi_merge-1,&e);
  assert(p);
  f=air_text_function(p);
  f->block[1].target=3;
  assert(air_valid(f) && !air_cfg_prove_phi_merge(f,2,2,0,1,&proof) &&
         !air_cfg_prove_phi_merge(f,2,2,0,2,&proof) &&
         !air_cfg_prove_phi_merge(f,2,2,0,0,&proof));
  air_text_free(p);
}

/* Split an edge, then merge another identical incoming into the bridge the
 * split created: the header ends with exactly one predecessor. */
static const char split_merge[] =
  "air 3\nfn splitmerge u64 u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = imm u64 0 0 0 0 0\n"
  "2 = vset u64 1 0 0 0 0\n"
  "jnz 0 3\n"
  "block 1\n"
  "jmp 3\n"
  "block 2\n"
  "3 = imm u64 0 0 0 0 9\n"
  "ret 3\n"
  "block 3\n"
  "4 = vget u64 0 0 0 0 0\n"
  "5 = imm u64 0 0 0 0 0\n"
  "6 = icmp bool 4 5 0 1 0\n"
  "jnz 6 2\n"
  "block 4\n"
  "7 = imm u64 0 0 0 0 7\n"
  "ret 7\n";

static bool pred_has(const AirFunction *f, unsigned block, unsigned pred) {
  AirCfg cfg;
  uint64_t preds[AIR_CFG_MAX_BLOCKS];
  return air_cfg_analyze_predecessors(f,&cfg,preds) &&
         (preds[block]&air_cfg_bit(pred))!=0;
}

static void check_split_then_merge(void) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(split_merge,sizeof split_merge-1,&e);
  if (!p) fprintf(stderr,"parse %u: %s\n",e.line,e.message);
  assert(p);
  AirTextProgram *q=air_text_parse(split_merge,sizeof split_merge-1,&e);
  assert(q);
  AirFunction *f=air_text_function(p), *base=air_text_function(q);
  unsigned last[8]={0};
  AirAllocation loc={.last=last,.cap=8};
  AirCfgEdgeSplit split;
  assert(air_cfg_prove_edge_split(f,0,3,&split) && air_cfg_commit_edge_split(f,&split));
  unsigned bridge=split.bridge;
  assert(f->block[0].target==bridge && pred_has(f,3,bridge));
  AirCfgPhiMerge merge;
  assert(air_cfg_prove_phi_merge(f,3,4,1,bridge,&merge));
  assert(air_cfg_commit_phi_merge(f,&merge) && f->block[1].target==bridge);
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  assert(air_cfg_analyze_predecessors(f,&cfg,pred) && air_valid(f));
  assert(pred[3]==air_cfg_bit(bridge));
  for (uint64_t n=0;n<512;n++) {
    uint64_t arg[]={n*37},want,got;
    assert(air_interpret_scalar(base,arg,1,1000,&want)==AIR_INTERPRET_OK);
    assert(air_interpret_scalar(f,arg,1,1000,&got)==AIR_INTERPRET_OK && got==want);
  }
  air_text_free(q); air_text_free(p);
}

int main(void) {
  check_dynamic_phi();
  check_named_phi();
  check_loop_test();
  check_loop_test_evidence();
  check_phi_merge();
  check_split_then_merge();
  check_two_loops();
  check_self_loop();
  check_edge_split();
  check_phi_branch_consumer();
  check_loop_phi();
  check_loop_phi_consumer();
  check_multi_latch_phi();
  check_equal();
  check_arm_kinds();
  check_known_and_unknown();
  check_stale_and_effects();
}
