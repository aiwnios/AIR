#undef NDEBUG
/* Standalone: cc -std=c11 -O2 -Iinclude tests/test_air_local.c -o /tmp/test-air */
#define _GNU_SOURCE
/* The bootstrap variant runs this same oracle against the checked-in
 * AIRRules snapshot instead of the build-tree generated C. */
#if defined(AIR_FORCE_BOOTSTRAP_RULES) && AIR_FORCE_BOOTSTRAP_RULES
#undef AIR_USE_GENERATED_REWRITE_RULES
#endif
#include <assert.h>
#include <float.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#include "air/air.h"
#include "air/x64_layout.h"
#else
#include "air/air.h"
#include "air/block_ir.h"
#endif

#define IMM(x) { .op=AIR_IMM, .type=AIR_I64, .imm=(x) }
#define VSET(i) { .op=AIR_VSET, .type=AIR_I64, .a=(i) }
#define VGET { .op=AIR_VGET, .type=AIR_I64 }
#define BLOCK(s,e,x,r,t) { .start=(s), .end=(e), .exit=(x), .result=(r), .target=(t) }
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))

static AirAllocation run(AirValue *v, unsigned nv, AirBlock *b, unsigned nb,
                         AirCall *call, AirRawAsm *raw) {
  AirAllocation a = {0};
  AirVar vars[] = {{.type=AIR_I64}};
  AirFunction f = {
    .v=v, .nv=nv, .block=b, .nb=nb, .vars=vars, .nvars=1,
    .calls=call, .ncalls=call!=NULL, .asms=raw, .nasms=raw!=NULL,
    /* These cases assert exact block indices of the local-combine result;
       the unrelated unreachable-block cleanup would renumber them. */
    .x64_opt_flags=AIR_X64_OPT_NO_CFG_CLEANUP,
  };
  assert(air_valid(&f));
  assert(air_optimize(&f, &a));
  assert(air_valid(&f));
  return a;
}
static void release(AirAllocation a) {
  free(a.last); free(a.reg); free(a.spill);
}

/* No frontend involved: 6*7 and 40+2 become 42 only after AIR folding.
 * The two dispatches share physical case rows, including a range. */
static void folded_switch_returns(void) {
  AirValue v[] = {
    {.op=AIR_ARG}, {.op=AIR_ARG}, IMM(42),
    IMM(6), IMM(7), {.op=AIR_MUL,.a=3,.b=4},
    IMM(40), IMM(2), {.op=AIR_ADD,.a=6,.b=7}, IMM(9)
  };
  AirBlock b[] = {
    BLOCK(0,1,AIR_SWITCH,0,0), BLOCK(1,2,AIR_SWITCH,1,1),
    BLOCK(2,3,AIR_RET,2,0), BLOCK(3,6,AIR_RET,5,0),
    BLOCK(6,9,AIR_RET,8,0), BLOCK(9,10,AIR_RET,9,0)
  };
  AirSwitch sw[] = {{.count=3,.default_block=1}, {.count=3,.default_block=4}};
  AirSwitchCase cases[] = {{.key=0,.block=2}, {.key=1,.span=2,.block=3}, {.key=4,.block=5}};
  AirFunction f = {.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=ARRAY_SIZE(b),.argc=1,
                   .switches=sw,.nswitches=2,.switch_cases=cases,.nswitch_cases=3};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  assert(f.nb==4 && f.nv==4 && sw[0].default_block==1 && sw[1].default_block==2);
  assert(cases[0].block==2 && cases[1].block==2 && cases[1].span==2 && cases[2].block==3);
  assert(v[b[2].result].imm==42 && v[b[3].result].imm==9);
  assert(air_optimize(&f,&a) && air_valid(&f) && f.nb==4);
  release(a);
}

/* The later return must win: block 62 falls through to it after changing
 * the slot. The earlier switch edge must still read the entry value. */
static void fallthrough_slot_returns(void) {
  AirValue v[] = {{.op=AIR_ARG}, VSET(0), VGET, IMM(7), VSET(3), VGET};
  AirBlock b[64] = {BLOCK(0,2,AIR_SWITCH,0,0), BLOCK(2,3,AIR_RET,2,0)};
  for (unsigned k=2; k<62; ++k) b[k]=(AirBlock)BLOCK(3,3,AIR_TRAP,0,0);
  b[62]=(AirBlock)BLOCK(3,5,AIR_NEXT,0,0);
  b[63]=(AirBlock)BLOCK(5,6,AIR_RET,5,0);
  AirSwitch sw = {.count=1,.default_block=62};
  AirSwitchCase row = {.key=1,.block=1};
  AirVar var = {.type=AIR_I64};
  AirFunction f = {.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=ARRAY_SIZE(b),.argc=1,
                   .vars=&var,.nvars=1,.switches=&sw,.nswitches=1,
                   .switch_cases=&row,.nswitch_cases=1};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  assert(f.nb==3 && row.block==2 && sw.default_block==1);
  assert(b[1].exit==AIR_NEXT && v[b[1].end-1].op==AIR_VSET);
  assert(b[2].exit==AIR_RET && v[b[2].result].op==AIR_VGET);
  release(a);
}

static void conditional_returns(void) {
  for (int mode=0; mode<9; ++mode) {
    AirValue v[] = {
      {.op=AIR_ARG}, IMM(42), {.op=AIR_ARG}, IMM(42), {.op=AIR_NOP}
    };
    AirBlock b[] = {
      BLOCK(0,1,AIR_JNZ,0,2), BLOCK(1,2,AIR_RET,1,0), BLOCK(2,5,AIR_RET,3,0)
    };
    AirFunction f = {.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=ARRAY_SIZE(b),.argc=1};
    switch (mode) {
    case 0: break;
    case 1: /* Both results become argument 0 after the identity rewrite. */
      v[1]=(AirValue){.op=AIR_ARG};
      v[3].imm=0;
      v[4]=(AirValue){.op=AIR_ADD,.a=2,.b=3};
      b[2].result=4;
      break;
    case 2: v[4]=(AirValue){.op=AIR_STORE,.a=2,.b=3,.aux=8}; break;
    case 3: v[4]=(AirValue){.op=AIR_LOAD,.a=2,.aux=8|AIR_MEM_VOLATILE}; break;
    case 4: v[4]=(AirValue){.op=AIR_UDIV,.a=3,.b=2}; break;
    case 5: v[3].type=AIR_U64; break;
    case 6: v[3].symbol_kind=AIR_SYMBOL_WASM_TABLE; break;
    case 7: f.x64_opt_flags=AIR_X64_OPT_NO_CFG_CLEANUP; break;
    case 8: v[4]=(AirValue){.op=AIR_LADDR,.aux=2}; break;
    }
    AirAllocation a = {0};
    assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
    if (mode<2) {
      assert(f.nb==2 && b[0].exit==AIR_NEXT && b[1].exit==AIR_RET && !a.last[0]);
      assert(v[b[1].result].op==(mode ? AIR_ARG : AIR_IMM));
    } else {
      assert(f.nb==3 && b[0].exit==AIR_JNZ && b[0].target==2);
    }
    release(a);
  }
}

/* The forward scan sees the latch before the lower-numbered header. A
 * second liveness pass must carry the high destination slot across b4 to b3. */
static void wide_copy_coalescing(int write_src) {
  enum { SRC = 62, DST = 63 };
  AirVar vars[64] = {0};
  vars[SRC].type=vars[DST].type=AIR_I64;
  AirValue v[] = {
    IMM(91), {.op=AIR_VSET,.type=AIR_I64,.a=0,.imm=SRC},
    {.op=AIR_NOP}, {.op=AIR_NOP}, /* DST is initialized by b2 before first read. */
    {.op=AIR_VGET,.type=AIR_I64,.imm=DST}, /* header branch */
    {.op=AIR_VGET,.type=AIR_I64,.imm=SRC},
    {.op=AIR_VSET,.type=AIR_I64,.a=5,.imm=DST}, /* coalescing candidate */
    IMM(0), {.op=write_src?AIR_VSET:AIR_NOP,.type=AIR_I64,.a=7,.imm=SRC},
    {.op=AIR_VGET,.type=AIR_I64,.imm=DST},
  };
  AirBlock b[64] = {
    BLOCK(0,4,AIR_JMP,0,2), BLOCK(4,5,AIR_JNZ,4,63),
    BLOCK(5,7,AIR_NEXT,0,0), BLOCK(7,9,AIR_NEXT,0,0), BLOCK(9,9,AIR_JMP,0,1),
  };
  for (unsigned k=5;k<63;k++) b[k]=(AirBlock)BLOCK(9,9,AIR_TRAP,0,0);
  b[63]=(AirBlock)BLOCK(9,10,AIR_RET,9,0);
  AirFunction f = {.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=ARRAY_SIZE(b),
                   .vars=vars,.nvars=ARRAY_SIZE(vars)};
  assert(air_valid(&f));
  unsigned last[ARRAY_SIZE(v)]={0};
  AirAllocation a={.last=last};
  for(unsigned k=0;k<f.nb;k++) air_liveness_block(&f,&a,&b[k]);
  assert(air_coalesce_slot_copies(&f,&a)==!write_src);
  assert(v[6].op==(write_src?AIR_VSET:AIR_NOP));
  assert(air_valid(&f));
}

/* Last same-block store wins. Other blocks still reload the real variable. */
static void local_and_successor(void) {
  AirValue v[] = {IMM(7), VSET(0), IMM(9), VSET(2), VGET, VGET};
  AirBlock b[] = {
    BLOCK(0,5,AIR_JNZ,4,2),
    BLOCK(5,6,AIR_RET,5,0),
    BLOCK(6,6,AIR_TRAP,0,0),
  };
  AirAllocation a = run(v, ARRAY_SIZE(v), b, ARRAY_SIZE(b), NULL, NULL);
  assert(b[0].exit == AIR_JMP && b[0].target == 2);
  assert(!a.last[4] && a.last[5] && a.last[1] && a.last[3]);
  assert(b[1].result == 5);
  release(a);
}
static void false_and_fallthrough(void) {
  for (unsigned next_target = 0; next_target < 2; next_target++) {
    AirValue v[] = {IMM(next_target), IMM(13), IMM(42)};
    AirBlock b[] = {BLOCK(0,1,AIR_JNZ,0,next_target ? 1 : 2),
                    BLOCK(1,2,AIR_RET,1,0), BLOCK(2,3,AIR_RET,2,0)};
    AirAllocation a = run(v, ARRAY_SIZE(v), b, ARRAY_SIZE(b), NULL, NULL);
    assert(b[0].exit == AIR_NEXT && !a.last[0]);
    /* Leave even apparently unreachable labels in place. */
    assert(b[2].start == 2 && b[2].exit == AIR_RET);
    release(a);
  }
}
static void barrier(AirOp op) {
  AirValue v[] = {IMM(9), VSET(0), {.op=op, .type=AIR_I64}, VGET};
  AirBlock b[] = {BLOCK(0,4,AIR_RET,3,0)};
  AirCall call = {.is_short=1};
  AirRawAsm raw = {0};
  AirAllocation a = run(v, ARRAY_SIZE(v), b, ARRAY_SIZE(b), &call, &raw);
  assert(b[0].result == 3 && a.last[3]);
  release(a);
}
static void lower_indirect_target(void) {
  /* JMPI (LADDR 2) is the direct edge to block 2; the label value stays. */
  AirValue v[] = {{.op=AIR_LADDR,.type=AIR_I64,.aux=2}, IMM(7), IMM(12)};
  AirBlock b[] = {BLOCK(0,1,AIR_JMPI,0,0),
                  BLOCK(1,2,AIR_RET,1,0), BLOCK(2,3,AIR_RET,2,0)};
  AirAllocation a = run(v, ARRAY_SIZE(v), b, ARRAY_SIZE(b), NULL, NULL);
  assert(b[0].exit == AIR_JMP && b[0].target == 2 && v[0].aux == 2);
  release(a);
}

static void empty_block_forwarding(void) {
  /* b0 -> b1 (empty JMP b2) -> b2 (empty NEXT b3) -> b3 (RET 99).
     Also b0 has LADDR(1) which must stay aux=1. */
  AirValue v[] = {{.op=AIR_LADDR,.type=AIR_I64,.aux=1}, IMM(99)};
  AirBlock b[] = {
    BLOCK(0,1,AIR_JMP,0,1),
    BLOCK(1,1,AIR_JMP,0,2),
    BLOCK(1,1,AIR_NEXT,0,0),
    BLOCK(1,2,AIR_RET,1,0),
  };
  AirAllocation a = run(v, ARRAY_SIZE(v), b, ARRAY_SIZE(b), NULL, NULL);
  assert(b[0].exit == AIR_JMP && b[0].target == 3);
  assert(b[1].exit == AIR_JMP && b[1].target == 3);
  assert(v[0].aux == 1);
  release(a);
}

static void empty_cycle_bounded(void) {
  AirValue v[] = {IMM(1)};
  AirBlock b[] = {
    BLOCK(0,0,AIR_JMP,0,1),
    BLOCK(0,0,AIR_JMP,0,0),
    BLOCK(0,1,AIR_RET,0,0),
  };
  AirAllocation a = run(v, ARRAY_SIZE(v), b, ARRAY_SIZE(b), NULL, NULL);
  assert(b[0].exit == AIR_NEXT && b[1].exit == AIR_JMP);
  release(a);
}

static void jnz_same_target_collapses(void) {
  /* Both taken (b2) and fallthrough (b1 -> empty JMP b2) go to b2. */
  AirValue v[] = {VGET, IMM(55)};
  AirBlock b[] = {
    BLOCK(0,1,AIR_JNZ,0,2),
    BLOCK(1,1,AIR_JMP,0,2),
    BLOCK(1,2,AIR_RET,1,0),
  };
  AirAllocation a = run(v, ARRAY_SIZE(v), b, ARRAY_SIZE(b), NULL, NULL);
  assert(b[0].exit == AIR_JMP && b[0].target == 2);
  assert(!a.last[0]); /* condition VGET became dead */
  release(a);
}

static void thread_pure_vget_branch(void) {
  /* b0 sets var0=1 and jumps to b2; b1 sets var0=0 and falls into b2;
     b2 tests VGET(0) and branches to b4 (taken) or b3 (fallthrough). */
  AirValue v[] = {
    IMM(1), VSET(0),       /* b0: var0 = 1 -> JMP b2 -> threads to b4 */
    IMM(0), VSET(2),       /* b1: var0 = 0 -> NEXT b2 -> threads to b3 */
    VGET,                  /* b2: JNZ v4 -> b4 */
    IMM(10),               /* b3: RET 10 */
    IMM(20),               /* b4: RET 20 */
  };
  AirBlock b[] = {
    BLOCK(0,2,AIR_JMP,0,2),
    BLOCK(2,4,AIR_NEXT,0,0),
    BLOCK(4,5,AIR_JNZ,4,4),
    BLOCK(5,6,AIR_RET,5,0),
    BLOCK(6,7,AIR_RET,6,0),
  };
  AirAllocation a = run(v, ARRAY_SIZE(v), b, ARRAY_SIZE(b), NULL, NULL);
  assert(b[0].exit == AIR_JMP && b[0].target == 4);
  assert(b[1].exit == AIR_JMP && b[1].target == 3);
  /* b2 itself stays intact for any other predecessor or indirect target. */
  assert(b[2].exit == AIR_JNZ && b[2].target == 4);
  release(a);
}

static void no_thread_side_effect_branch(void) {
  /* b1 has a side-effecting call before JNZ, so b0 must NOT thread past b1. */
  AirValue v[] = {
    IMM(1), VSET(0),
    {.op=AIR_CALL,.type=AIR_I64,.aux=0}, VGET,
    IMM(10), IMM(20),
  };
  AirBlock b[] = {
    BLOCK(0,2,AIR_JMP,0,1),
    BLOCK(2,4,AIR_JNZ,3,3),
    BLOCK(4,5,AIR_RET,4,0),
    BLOCK(5,6,AIR_RET,5,0),
  };
  AirCall call = {.is_short=1};
  AirAllocation a = run(v, ARRAY_SIZE(v), b, ARRAY_SIZE(b), &call, NULL);
  assert(b[0].exit == AIR_NEXT); /* JMP 1 -> NEXT 1, NOT threaded to 3! */
  release(a);
}

#if defined(__linux__) && defined(__x86_64__)
/* Compare the tiny-block scan and the reverse sweep at the same liveness
   boundaries. Last use is stored as the consuming instruction index + 1,
   so a value consumed at the call is not live across it. */
static void x64_call_clobber_boundaries(unsigned count) {
  unsigned call_at = count - 2;
  AirValue v[64] = {
    {.op=AIR_ARG, .type=AIR_I64},
    IMM(7),
    {.op=AIR_ADD, .type=AIR_I64, .a=0, .b=1},
    {.op=AIR_SUB, .type=AIR_I64, .a=0, .b=1},
    {.op=AIR_XOR, .type=AIR_I64, .a=0, .b=1},
  };
  v[call_at-1]=(AirValue){.op=AIR_STORE, .a=0, .b=2, .aux=8};
  v[call_at]=(AirValue){.op=AIR_CALL, .type=AIR_I64, .a=0};
  v[call_at+1]=(AirValue){.op=AIR_ADD, .type=AIR_I64, .a=call_at, .b=4};
  AirBlock b[]={BLOCK(0,count,AIR_RET,call_at+1,0)};
  uint8_t abi[]={0};
  AirCall calls[]={{.nargs=1}};
  AirCallArg args[]={{.val=3}};
  AirFunction f={
    .v=v,.nv=count,.block=b,.nb=1,.argc=1,.param_f64=abi,
    .calls=calls,.ncalls=1,.call_args=args,.ncall_args=1,
  };
  AirAllocation a={0};
  X64Layout layout={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  assert(a.last[2]==call_at && a.last[3]==call_at+1 && a.last[4]==call_at+2);
  assert(x64_allocate(&f,&a,&layout));
  assert(a.reg[2]>=0 && a.spill[2]==-1);
  assert(a.reg[3]>=0 && a.spill[3]==-1);
  assert(a.reg[4]==-1 && a.spill[4]>=0);
  free(layout.arg_is_reg); free(layout.arg_loc);
  release(a);
}

/* Execute the actual native emitter output from a valid, synthetic function.
   Test both outcomes of a folded branch and values crossing its merge. */
static void native_execution(unsigned constant) {
  typedef uint64_t (*NativeFn)(void);
  AirValue v[] = {
    IMM(constant),                 /* entry: fold branch to block 2 or fall through */
    IMM(12), VSET(1),             /* block 1: a distinct reaching definition */
    IMM(90), VSET(3),             /* block 2: the other reaching definition */
    VGET, VSET(5), VGET,          /* block 3: forward only the second load */
    IMM(31),
    {.op=AIR_ADD, .type=AIR_I64, .a=7, .b=8},
  };
  AirBlock b[] = {
    BLOCK(0,1,AIR_JNZ,0,2),
    BLOCK(1,3,AIR_JMP,0,3),
    BLOCK(3,5,AIR_NEXT,0,0),
    BLOCK(5,10,AIR_RET,9,0),
  };
  /* Identity tags survive renumbering by the unreachable-block cleanup. */
  v[5].line=5005; v[7].line=5007;
  AirVar vars[] = {{.type=AIR_I64,.uses=4}};
  AirFunction f = {
    .v=v, .nv=ARRAY_SIZE(v), .block=b, .nb=ARRAY_SIZE(b),
    .vars=vars, .nvars=1,
  };
  AirOffsets off = {0};
  X64Layout layout = {0};
  X64Stream code = {0};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a) && air_valid(&f));
  unsigned id5=UINT32_MAX, id7=UINT32_MAX;
  for (unsigned i=0;i<f.nv;i++) {
    if (f.v[i].line==5005) id5=i;
    if (f.v[i].line==5007) id7=i;
  }
  assert(id5!=UINT32_MAX && a.last[id5] && (id7==UINT32_MAX || !a.last[id7]));
  assert(x64_allocate(&f, &a, &layout) && x64_generate(&f, &a, &layout, &off, &code));
  void *buf = mmap(NULL, code.len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(buf != MAP_FAILED);
  memcpy(buf, code.bytes, code.len);
  assert(!mprotect(buf, code.len, PROT_READ|PROT_EXEC));
  NativeFn fn = (NativeFn)buf;
  assert(fn() == 31 + (constant ? 90 : 12));
  assert(!munmap(buf, code.len));
  release(a);
  free(a.var_reg); free(a.var_slot);
  free(layout.arg_is_reg); free(layout.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
}
#endif

static void bitwise_fold(AirOp outer, AirOp inner, int swap, int constant,
                         uint64_t expected) {
  AirValue v[] = {VGET, VGET, IMM(UINT64_MAX),
    {.op=inner, .type=AIR_I64, .a=0, .b=constant ? 2 : 1},
    {.op=outer, .type=AIR_I64, .a=swap ? 0 : 3, .b=swap ? 3 : 0}};
  v[1].imm = 1;
  AirVar vars[] = {{.type=AIR_I64}, {.type=AIR_I64}};
  AirBlock b[] = {BLOCK(0,5,AIR_RET,4,0)};
  AirFunction f = {.v=v,.nv=5,.block=b,.nb=1,.vars=vars,.nvars=2};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a) && air_valid(&f));
  assert(!a.last[3]);
  if (inner == AIR_BNOT || constant)
    assert(b[0].result == 4 && v[4].op == AIR_IMM && v[4].imm == expected);
  else
    assert(b[0].result == expected);
  release(a);
}

static void frame_reload(unsigned variant, int enabled, int cyclic) {
  AirValue v[]={
    {.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)-32},
    {.op=AIR_LOAD,.type=AIR_I64,.a=0,.aux=8},
    {.op=AIR_IMM,.type=AIR_I64,.imm=17},
    {.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)-16},
    {.op=AIR_STORE,.a=3,.b=2,.aux=4},
    {.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)-32},
    {.op=AIR_LOAD,.type=AIR_I64,.a=5,.aux=8},
    {.op=AIR_ADD,.type=AIR_I64,.a=1,.b=6},
    {.op=AIR_NOP},
    {.op=AIR_IMM}
  };
  AirCall call={.is_short=1};
  if (variant==1) v[3].imm=(uint64_t)-28; /* Partially overlaps. */
  if (variant==2) v[4]=(AirValue){.op=AIR_CALL};
  if (variant==3) v[3]=(AirValue){.op=AIR_IMM,.imm=123}; /* Unknown address. */
  if (variant==4) v[8]=(AirValue){.op=AIR_COPY,.a=5}; /* Frame address escapes. */
  if (variant==5) v[6].aux=4; /* Different width. */
  if (variant==6) v[4]=(AirValue){.op=AIR_ATOMIC_RMW,.a=3,.b=2,.aux=4};
  if (variant==7) v[0].imm=v[5].imm=(uint64_t)16; /* Incoming area. */
  if (variant==8) v[4]=(AirValue){.op=AIR_NOP};
  if (variant==9) v[0].imm=v[5].imm=(uint64_t)16; /* Declared home. */
  AirRawAsm raw={0};
  if (variant>=10) v[4]=(AirValue){.op=AIR_RAW_ASM,.aux=0};
  if (variant==10) { raw.contract=1; raw.memory=0; } /* no memory effect */
  if (variant==11) { raw.contract=1; raw.memory=AIR_ASM_MEMORY_WRITE; }
  AirBlock b[]={BLOCK(0,9,AIR_RET,7,0),BLOCK(9,10,AIR_RET,9,0)};
  if (cyclic) b[0].exit=AIR_JNZ; /* Backedge to block 0 with a fallthrough. */
  AirFunction f={.v=v,.nv=9+(unsigned)cyclic,.block=b,.nb=1+(unsigned)cyclic,
                 .frame_size=32,
                 .calls=&call,.ncalls=variant==2,.neg_span=variant==9?16:0,
                 .asms=variant>=10?&raw:NULL,.nasms=variant>=10};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize_target(&f,&a,enabled) && air_valid(&f));
  int reuse=enabled && (variant==0 || variant==8 || variant==10 ||
                       (!cyclic && (variant==4 || variant==9)));
  assert(v[6].op==(reuse?AIR_COPY:AIR_LOAD));
  if (reuse) assert(v[7].b==1 && a.last[1] && !a.last[6]);
  release(a);
}

static void frame_forward_with_escape(unsigned variant) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_I64},
    {.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)-32},
    {.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)-16},
    {.op=AIR_STORE,.a=1,.b=0,.aux=8},
    {.op=AIR_STORE,.a=2,.b=0,.aux=8},
    {.op=AIR_LOAD,.type=AIR_I64,.a=1,.aux=8|16},
    {.op=AIR_CALL},
    {.op=AIR_LOAD,.type=AIR_I64,.a=1,.aux=8|16},
    {.op=AIR_ADD,.type=AIR_I64,.a=5,.b=7},
  };
  AirCall call={.is_short=1,.nargs=1};
  AirCallArg arg={.val=2};
  uint8_t param=0;
  if (variant==1) v[2].imm=(uint64_t)-28; /* Aligned access not required. */
  if (variant==2) v[4].a=0;              /* Unknown store could alias. */
  if (variant==3) arg.val=1;             /* The callback gets this slot itself. */
  if (variant==4) v[3].aux=4;            /* Truncating store is not a full def. */
  if (variant==5) v[4].op=AIR_ATOMIC_RMW; /* Keep atomics as barriers. */
  if (variant==6) v[2].imm=(uint64_t)-32; /* Same slot, later store wins. */
  AirBlock b[]={BLOCK(0,9,AIR_RET,8,0)};
  AirFunction f={.v=v,.nv=9,.block=b,.nb=1,.frame_size=32,
                 .calls=&call,.ncalls=1,.call_args=&arg,.ncall_args=1,
                 .argc=1,.param_f64=&param};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  if (v[5].op!=((variant==0 || variant==3 || variant==6)?AIR_COPY:AIR_LOAD))
    fprintf(stderr,"forward escape variant %d\n",variant);
  assert(v[5].op==((variant==0 || variant==3 || variant==6)?AIR_COPY:AIR_LOAD));
  assert(v[7].op==AIR_LOAD);
  release(a);
}

static void frame_reload_distance_and_block(int split) {
  AirValue v[22]={0};
  v[0]=(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)-8};
  v[1]=(AirValue){.op=AIR_LOAD,.type=AIR_I64,.a=0,.aux=8};
  v[20]=(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)-8};
  v[21]=(AirValue){.op=AIR_LOAD,.type=AIR_I64,.a=20,.aux=8};
  AirBlock b[]={BLOCK(0,22,AIR_RET,21,0),BLOCK(20,22,AIR_RET,21,0)};
  if (split) {
    b[0]=(AirBlock)BLOCK(0,20,AIR_NEXT,0,0);
    /* Put the first load next to the boundary: distance itself is small. */
    v[18]=v[0]; v[19]=v[1]; v[19].a=18;
    v[0].op=v[1].op=AIR_NOP;
  }
  AirFunction f={.v=v,.nv=22,.block=b,.nb=1+(unsigned)split,.frame_size=8};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  assert(v[21].op==AIR_LOAD && a.last[21]);
  release(a);
}


/* The generated cached-LOAD predicate keeps the incumbent exact-width
 * reuse, but a 4-byte pair also has to be the draft's zero-extending
 * U32-to-U64 shape. Volatile accesses, aliasing writes and an intervening
 * same-slot write keep both loads. */
static void frame_reload_proof_controls(int variant) {
  AirValue v[]={
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=4},
    {.op=AIR_IMM,.type=AIR_U64,.imm=7},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},
    {.op=AIR_NOP},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=4},
    {.op=AIR_ADD,.type=AIR_U64,.a=1,.b=5},
    {.op=AIR_NOP}
  };
  switch (variant) {
  case 0: break;                                  /* zero-extended 4-byte pair */
  case 1: v[1].type=v[5].type=AIR_I64; break;      /* sign-extended 4-byte pair */
  case 2: v[1].aux=v[5].aux=8; break;              /* incumbent 8-byte pair */
  case 3: v[5].aux=4|AIR_MEM_VOLATILE; break;      /* volatile later load */
  case 4: v[1].aux=4|AIR_MEM_VOLATILE; break;      /* volatile earlier load */
  case 5: v[4]=(AirValue){.op=AIR_STORE,.a=3,.b=2,.aux=8}; break;
  case 6: v[3]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=123};
          v[4]=(AirValue){.op=AIR_STORE,.a=3,.b=2,.aux=8}; break;
  case 7: v[7]=(AirValue){.op=AIR_COPY,.a=0}; break; /* frame address escapes */
  case 8: v[0].imm=v[3].imm=(uint64_t)-9; break;     /* unaligned private slot */
  case 9: v[0].imm=v[3].imm=(uint64_t)16; break;     /* incoming home, not private */
  default: assert(0);
  }
  AirBlock b[]={BLOCK(0,8,AIR_RET,6,0)};
  AirFunction f={.v=v,.nv=8,.block=b,.nb=1,.frame_size=8,.neg_span=16};
  AirAllocation a={0};
  if (!air_valid(&f)) { fprintf(stderr,"proof control invalid variant %d\n",variant); abort(); }
  /* The generated ownership predicate is the draft's private-frame proof:
   * exact 4-byte U64 pair, aligned negative slot, no escape. Intervening
   * effects are the separate availability certificate. */
  int64_t pair_offset=0;
  int owned = variant==0 || variant==5 || variant==6;
  assert(air_rule_frame_private_load_pair(&f,1,5,&pair_offset)==owned);
  if (owned) assert(pair_offset==-8);
  assert(air_optimize_target(&f,&a,1) && air_valid(&f));
  int reuse = variant==0 || variant==2;
  assert(v[5].op==(reuse?AIR_COPY:AIR_LOAD));
  if (reuse) assert(v[6].b==1 && a.last[1] && !a.last[5]);
  else assert(v[6].b==5 && a.last[5]);
  release(a);
}

/* Store-to-load forwarding consumes the generated private store/load
 * predicate: exact slot, width and type, no intervening write that may
 * alias, no volatile or opaque operation, no frame escape. */
static void frame_store_forward_controls(int variant) {
  AirValue v[]={
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},
    {.op=AIR_IMM,.type=AIR_U64,.imm=42},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-16},
    {.op=AIR_IMM,.type=AIR_U64,.imm=9},
    {.op=AIR_STORE,.a=0,.b=1,.aux=8},
    {.op=AIR_NOP},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8},
    {.op=AIR_ADD,.type=AIR_U64,.a=6,.b=1}
  };
  switch (variant) {
  case 0: break;                                   /* exact pair */
  case 1: v[5]=(AirValue){.op=AIR_STORE,.a=0,.b=3,.aux=8}; break; /* intervening write */
  case 2: v[5]=(AirValue){.op=AIR_STORE,.a=1,.b=3,.aux=8}; break; /* possible alias */
  case 3: v[5]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=0,
                         .aux=8|AIR_MEM_VOLATILE}; break;        /* volatile between */
  case 4: v[5]=(AirValue){.op=AIR_COPY,.a=0}; break;             /* frame address escapes */
  case 5: v[6].aux=4; break;                       /* width mismatch */
  case 6: v[6].type=AIR_U32; break;                /* type mismatch */
  case 7: v[5]=(AirValue){.op=AIR_STORE,.a=2,.b=3,.aux=8}; break; /* disjoint store */
  default: assert(0);
  }
  AirBlock b[]={BLOCK(0,8,AIR_RET,7,0)};
  AirFunction f={.v=v,.nv=8,.block=b,.nb=1,.frame_size=16};
  AirAllocation a={0};
  if (!air_valid(&f)) { fprintf(stderr,"forward control invalid variant %d\n",variant); abort(); }
  int64_t pair_offset=0;
  int admitted = variant==0 || variant==7;
  assert(air_rule_frame_private_store_load(&f,4,6,&pair_offset)==admitted);
  if (admitted) assert(pair_offset==-8);
  assert(air_optimize_target(&f,&a,1) && air_valid(&f));
  if (variant==1) assert(v[6].op==AIR_COPY && v[6].a==3 && !a.last[6]);
  else if (admitted) assert(v[6].op==AIR_COPY && v[6].a==1 && !a.last[6]);
  else assert(v[6].op==AIR_LOAD && v[7].a==6 && a.last[6]);
  release(a);
}

static void local_combine_chain(int variant) {
  AirValue v[]={
      {.op=AIR_ARG,.type=AIR_I64},
      IMM(12), {.op=AIR_ADD,.a=0,.b=1},
      IMM(8), {.op=AIR_SUB,.a=2,.b=3},
      {.op=AIR_ADD,.a=2,.b=4}
  };
  if (variant==2) {
    v[1].imm=0xff;
    v[2].op=v[4].op=AIR_AND;
    v[3].imm=0xf;
  }
  if (variant>=3) {
    v[1].imm=variant==3?3:40;
    v[3].imm=variant==3?4:30;
    v[2].op=v[4].op=variant==5?AIR_SAR:AIR_SHR;
  }
  AirBlock b[]={BLOCK(0,variant==1?6u:5u,AIR_RET,variant==1?5u:4u,0)};
  AirFunction f={.v=v,.nv=b[0].end,.block=b,.nb=1,.argc=1};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  if (variant==1) {
    assert(v[2].op==AIR_ADD && v[4].op==AIR_SUB && v[5].a==2);
  } else if (variant==4) {
    assert(v[4].op==AIR_IMM && !v[4].imm);
  } else {
    static const unsigned expected[]={4,0,15,7,0,63};
    assert(v[2].op==AIR_IMM && v[2].imm==expected[variant]);
    assert(v[4].a==0 && v[4].b==2);
  }
  release(a);
}

static void local_combine_width(AirType type) {
  AirValue v[]={
      {.op=AIR_ARG,.type=type},
      {.op=AIR_IMM,.type=type,.imm=12},
      {.op=AIR_ADD,.type=type,.a=0,.b=1},
      {.op=AIR_IMM,.type=type,.imm=13},
      {.op=AIR_SUB,.type=type,.a=2,.b=3}
  };
  AirBlock b[]={BLOCK(0,5,AIR_RET,4,0)};
  AirFunction f={.v=v,.nv=5,.block=b,.nb=1,.argc=1};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  assert(v[2].op==AIR_IMM && v[2].type==type);
  assert(v[2].imm==(UINT64_MAX>>(64-air_int_width(type))));
  assert(v[4].op==AIR_ADD && v[4].a==0 && v[4].b==2);
  release(a);
}

/* Narrow shift chains use the width proof in both rule embeddings. */
static void local_combine_narrow_shift(AirType type, AirOp op, int in_range) {
  const unsigned width=air_int_width(type);
  const unsigned step=in_range ? width/4 : width/2;
  AirValue v[]={
      {.op=AIR_ARG,.type=type},
      {.op=AIR_IMM,.type=type,.imm=step},
      {.op=op,.type=type,.a=0,.b=1},
      {.op=AIR_IMM,.type=type,.imm=step},
      {.op=op,.type=type,.a=2,.b=3}
  };
  AirBlock b[]={BLOCK(0,5,AIR_RET,4,0)};
  AirFunction f={.v=v,.nv=5,.block=b,.nb=1,.argc=1};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  if (in_range) {
    assert(v[2].op==AIR_IMM && v[2].type==type && v[2].imm==2*step);
    assert(v[4].op==op && v[4].a==0 && v[4].b==2);
  } else {
    assert(v[2].op==op && v[4].op==op && v[4].a==2);
  }
  release(a);
}

/* Each permutation leaves b defined after the first product. Reusing the
 * earlier row would introduce a forward reference in valid straight-line IR. */
static void local_product_permutations(AirType t) {
  for (unsigned k=0;k<16;k++) {
    AirOp op=k&8?AIR_SUB:AIR_ADD;
    AirValue v[]={
      {.op=AIR_ARG,.type=t}, {.op=AIR_ARG,.type=t,.imm=1},
      {.op=AIR_MUL,.type=t,.a=k&1?1u:0u,.b=k&1?0u:1u},
      {.op=AIR_ARG,.type=t,.imm=2},
      {.op=AIR_MUL,.type=t,.a=k&2?3u:0u,.b=k&2?0u:3u},
      {.op=op,.type=t,.a=k&4?4u:2u,.b=k&4?2u:4u},
    };
    AirBlock b[]={BLOCK(0,6,AIR_RET,5,0)};
    AirFunction f={.v=v,.nv=6,.block=b,.nb=1,.argc=3};
    AirAllocation a={0};
    assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
    assert(!a.last[2] && v[5].op==AIR_MUL && v[5].a==0 && v[5].b==4);
    assert(v[4].op==op && v[4].type==t);
    /* ADD may canonicalize its operand order. SUB never may. */
    unsigned lhs=k&4?3u:1u,rhs=k&4?1u:3u;
    assert((v[4].a==lhs && v[4].b==rhs) ||
           (op==AIR_ADD && v[4].a==rhs && v[4].b==lhs));
    release(a);
  }
}

/* Keep costly or semantically different shapes out of this combine. The
 * shared-product guard includes non-arithmetic users, e.g. a call argument. */
static void local_product_declines(void) {
  for(unsigned k=0;k<8;k++) {
    unsigned root=k==0?21:6;
    AirValue v[23]={0};
    v[0]=(AirValue){.op=AIR_ARG,.type=AIR_U64};
    v[1]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1};
    v[2]=(AirValue){.op=AIR_MUL,.type=AIR_U64,.a=0,.b=1};
    v[3]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=2};
    v[4]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=3};
    v[5]=(AirValue){.op=AIR_MUL,.type=AIR_U64,.a=0,.b=3};
    for(unsigned j=6;j<root;j++)v[j]=(AirValue){.op=AIR_NOP};
    v[root]=(AirValue){.op=AIR_SUB,.type=AIR_U64,.a=2,.b=5};
    unsigned last=root;
    switch(k) {
    case 0: break;                                      /* Live-range cap. */
    case 1: v[2].op=AIR_UMULHI; break;                  /* High half. */
    case 2: v[3]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=19};break;
    case 3: v[3].type=AIR_I64;break;                    /* Different type. */
    case 4: v[5].a=4;break;                             /* Different IDs. */
    case 5: v[2].aux=7;break;                           /* Nonplain product. */
    case 6: v[root].aux=1;break;                        /* Nonplain join. */
    case 7: v[++last]=(AirValue){.op=AIR_CALL,.type=AIR_U64};break;
    }
    AirCall call={.is_short=1,.nargs=1};
    AirCallArg arg={.val=2};
    AirBlock b[]={BLOCK(0,last+1,AIR_RET,root,0)};
    AirFunction f={.v=v,.nv=last+1,.block=b,.nb=1,.argc=4,
                   .calls=&call,.ncalls=1,.call_args=&arg,.ncall_args=1};
    AirAllocation a={0};
    assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
    assert(v[root].op!=AIR_MUL);
    release(a);
  }
}

/* Narrow inputs may use different sign extensions: the final sign and all
 * observable low bits must stay untouched. Wider or shared observers veto. */
static void local_product_extensions(void) {
  for (unsigned l=1;l<=4;l*=2) for (unsigned r=1;r<=4;r*=2)
  for (unsigned outer=1;outer<=4;outer*=2) for (unsigned k=0;k<16;k++)
  for (unsigned use=0;use<4;use++) {
    AirOp op=k&8?AIR_SUB:AIR_ADD;
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64}, {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_MUL,.type=AIR_U64,.a=0,.b=1},
      {.op=k&1?AIR_SEXT:AIR_ZEXT,.type=AIR_U64,.aux=(int)l,.a=2},
      {.op=AIR_ARG,.type=AIR_U64,.imm=2},
      {.op=AIR_MUL,.type=AIR_U64,.a=4,.b=0},
      {.op=k&2?AIR_SEXT:AIR_ZEXT,.type=AIR_U64,.aux=(int)r,.a=5},
      {.op=op,.type=AIR_U64,.a=6,.b=3},
      {.op=k&4?AIR_SEXT:AIR_ZEXT,.type=AIR_U64,.aux=(int)outer,.a=7},
      {.op=AIR_XOR,.type=AIR_U64,.a=8,.b=use==1?7u:use==2?3u:2u}
    };
    unsigned end=use?10:9;
    AirBlock b[]={BLOCK(0,end,AIR_RET,end-1,0)};
    AirFunction f={.v=v,.nv=end,.block=b,.nb=1,.argc=3};
    AirAllocation a={0};
    assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
    if (!use && l>=outer && r>=outer) {
      assert(!a.last[2] && !a.last[5] && v[7].op==AIR_MUL);
      assert(v[6].op==op && v[7].a==0 && v[7].b==6);
      assert(v[8].op==(k&4?AIR_SEXT:AIR_ZEXT) && v[8].aux==(int)outer);
    } else {
      /* Other combines may remap the products. The protected observing
       * join must not itself become the factored multiply. */
      assert(v[7].op!=AIR_MUL);
    }
    release(a);
  }
}

static void local_combine_predicates(unsigned variant) {
  AirValue v[]={
      {.op=AIR_ARG,.type=AIR_I64,.imm=0},
      {.op=AIR_ARG,.type=AIR_I64,.imm=1},
      IMM(0), IMM(1), IMM(3), IMM(15), IMM(256),
      {.op=AIR_NOP}, {.op=AIR_NOP}, {.op=AIR_NOP}
  };
  unsigned result=9;
  switch (variant) {
  case 0:
    v[7]=(AirValue){.op=AIR_ICMP,.a=0,.b=1,.aux=AIR_CC_ULT};
    v[8]=(AirValue){.op=AIR_ICMP,.a=0,.b=1,.aux=AIR_CC_EQ};
    v[9]=(AirValue){.op=AIR_OR,.a=7,.b=8};
    break;
  case 1:
    v[7]=(AirValue){.op=AIR_ICMP,.a=0,.b=2,.aux=AIR_CC_EQ};
    v[8]=(AirValue){.op=AIR_ICMP,.a=1,.b=2,.aux=AIR_CC_EQ};
    v[9]=(AirValue){.op=AIR_AND,.a=7,.b=8};
    break;
  case 2:
    v[7]=(AirValue){.op=AIR_SUB,.a=0,.b=1};
    v[9]=(AirValue){.op=AIR_ICMP,.a=7,.b=2,.aux=AIR_CC_EQ};
    break;
  case 3:
    v[7]=(AirValue){.op=AIR_LOAD,.a=0,.aux=1};
    v[9]=(AirValue){.op=AIR_ICMP,.a=7,.b=6,.aux=AIR_CC_EQ};
    break;
  case 4:
    v[7]=(AirValue){.op=AIR_ADD,.a=0,.b=4};
    v[8]=(AirValue){.op=AIR_AND,.a=7,.b=5};
    v[9]=(AirValue){.op=AIR_ICMP,.a=8,.b=2,.aux=AIR_CC_EQ};
    break;
  case 5:
    v[7]=(AirValue){.op=AIR_ZEXT,.a=0,.aux=1};
    v[6].imm=255;
    v[9]=(AirValue){.op=AIR_AND,.a=7,.b=6};
    result=7;
    break;
  case 6:
    v[9]=(AirValue){.op=AIR_SELECT,.a=3,.b=0,.c=1};
    result=0;
    break;
  case 7:
    v[9]=(AirValue){.op=AIR_SELECT,.a=0,.b=1,.c=1};
    result=1;
    break;
  case 8:
    v[7]=(AirValue){.op=AIR_SELECT,.a=0,.b=0,.c=1};
    v[9]=(AirValue){.op=AIR_SELECT,.a=0,.b=7,.c=1};
    break;
  case 9:
    v[7]=(AirValue){.op=AIR_ADD,.a=0,.b=1};
    v[9]=(AirValue){.op=AIR_SUB,.a=7,.b=0};
    result=1;
    break;
  }
  AirBlock b[]={BLOCK(0,10,AIR_RET,9,0)};
  AirFunction f={.v=v,.nv=10,.block=b,.nb=1,.argc=2};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  assert(b[0].result==result);
  if (variant==0) assert(v[9].op==AIR_ICMP && v[9].aux==AIR_CC_ULE && !a.last[7] && !a.last[8]);
  if (variant==1) assert(v[9].a==8 && v[8].op==AIR_OR && !a.last[7]);
  if (variant==2) assert(v[9].a==0 && v[9].b==1 && !a.last[7]);
  if (variant==3) assert(v[9].op==AIR_IMM && v[9].imm==0 && a.last[7]);
  if (variant==4) assert(v[8].a==0 && v[9].b==7 && v[7].op==AIR_IMM && v[7].imm==13);
  if (variant==8) assert(v[9].b==0 && v[9].c==1 && !a.last[7]);
  release(a);
}

/* NaR is the minimum posit encoding, so signed compares against it are
 * decided. The rule must not touch the non-constant predicates or any
 * unsigned bit test. */
static void posit_nar_compare(AirCc cc, int nar_lhs, int expect) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_I32,.imm=0},
    {.op=AIR_IMM,.type=AIR_I32,.imm=UINT32_C(0x80000000)},
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=nar_lhs?1:0,.b=nar_lhs?0:1,.aux=cc}
  };
  AirBlock b[]={BLOCK(0,3,AIR_RET,2,0)};
  AirFunction f={.v=v,.nv=3,.block=b,.nb=1,.argc=1};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  if (expect>=0) assert(v[2].op==AIR_IMM && v[2].imm==(uint64_t)expect);
  else assert(v[2].op==AIR_ICMP);
  release(a);
}

/* Only a sign extension preserves the source signed order. */
static void posit_nar_extended(AirOp ext, int expect) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_I64,.imm=0},
    {.op=ext,.type=AIR_I64,.a=0,.aux=4},
    {.op=AIR_IMM,.type=AIR_I64,.imm=UINT64_C(0xffffffff80000000)},
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=1,.b=2,.aux=AIR_CC_SGE}
  };
  AirBlock b[]={BLOCK(0,4,AIR_RET,3,0)};
  AirFunction f={.v=v,.nv=4,.block=b,.nb=1,.argc=1};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  if (expect>=0) assert(v[3].op==AIR_IMM && v[3].imm==(uint64_t)expect);
  else assert(v[3].op==AIR_ICMP);
  release(a);
}

static uint64_t local_rand(uint64_t *s) {  *s^=*s<<13; *s^=*s>>7; *s^=*s<<17;
  return *s;
}

static uint64_t local_eval(const AirFunction *f,uint64_t x,uint64_t y) {
  uint64_t val[64]={0};
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    uint64_t a=val[v->a], b=val[v->b], out=0;
    switch (v->op) {
    case AIR_NOP: break;
    case AIR_ARG: out=v->imm?y:x; break;
    case AIR_IMM: out=v->imm; break;
    case AIR_COPY: out=a; break;
    case AIR_SELECT: out=a?b:val[v->c]; break;
    case AIR_ICMP: out=air_fold_icmp((AirCc)v->aux,a,b); break;
    case AIR_ZEXT: case AIR_NEG: case AIR_BNOT: case AIR_ZERO:
      assert(air_fold_un(v->op,v->aux,a,&out)); break;
    case AIR_ADD: case AIR_SUB: case AIR_AND: case AIR_OR: case AIR_XOR:
    case AIR_SHL: case AIR_SHR: case AIR_SAR:
      out=air_fold_bin(v->op,a,b); break;
    default: assert(0);
    }
    val[i]=out;
  }
  return val[f->block[0].result];
}

static void local_combine_random(void) {
  uint64_t rng=UINT64_C(0xbef23a17d8435109);
  AirAllocation alloc={0};
  for (unsigned trial=0;trial<6000;trial++) {
    AirValue v[40]={
      {.op=AIR_ARG,.imm=0},{.op=AIR_ARG,.imm=1},IMM(0),IMM(1),IMM(255),
      IMM(15),IMM(8),IMM(32),IMM(64),IMM(UINT64_MAX)
    };
    static const AirOp ops[]={AIR_ADD,AIR_SUB,AIR_AND,AIR_OR,AIR_XOR,AIR_SHL,
      AIR_SHR,AIR_SAR,AIR_ICMP,AIR_SELECT,AIR_COPY,AIR_ZEXT,AIR_NEG,AIR_ZERO};
    for (unsigned j=10;j<40;j++) {
      AirOp op=ops[local_rand(&rng)%ARRAY_SIZE(ops)];
      unsigned a=(unsigned)(local_rand(&rng)%j);
      unsigned b=(unsigned)(local_rand(&rng)%j);
      unsigned c=(unsigned)(local_rand(&rng)%j);
      if ((j&3)==1) a=j-1;
      int aux=op==AIR_ICMP?(int)(local_rand(&rng)%10u):op==AIR_ZEXT?1:0;
      v[j]=(AirValue){.op=op,.a=a,.b=b,.c=c,.aux=aux};
    }
    AirValue before[40]; memcpy(before,v,sizeof v);
    AirBlock a[]={BLOCK(0,40,AIR_RET,39,0)}, b[]={BLOCK(0,40,AIR_RET,39,0)};
    AirFunction f={.v=v,.nv=40,.block=a,.nb=1,.argc=2}, ref=f;
    ref.v=before; ref.block=b;
    assert(air_valid(&f) && air_optimize(&f,&alloc) && air_valid(&f));
    for (unsigned k=0;k<8;k++) {
      uint64_t val=local_rand(&rng), val2=local_rand(&rng);
      assert(local_eval(&f,val,val2)==local_eval(&ref,val,val2));
    }
  }
  release(alloc);
}


static void reusable_optimizer_scratch(void) {
  /* There are more blocks than values: jump scratch must not overlap
     exit facts even in a function made mostly of empty blocks. */
  AirValue v[]={IMM(42)};
  AirBlock original[]={
    BLOCK(0,0,AIR_JMP,0,2),
    BLOCK(0,0,AIR_NEXT,0,0),
    BLOCK(0,0,AIR_NEXT,0,0),
    BLOCK(0,1,AIR_RET,0,0)
  };
  AirAllocation a={0};
  AirOptimizerScratch scratch={0};
  unsigned *source=NULL;
  uint64_t *exit_imm=NULL;
  for (unsigned i=0;i<2;i++) {
    AirBlock blocks[ARRAY_SIZE(original)];
    memcpy(blocks,original,sizeof blocks);
    AirFunction f={.v=v,.nv=1,.block=blocks,.nb=ARRAY_SIZE(blocks)};
    assert(air_valid(&f) && air_optimize_target_scratch(&f,&a,1,&scratch));
    /* Cleanup renumbers blocks: resolve the return block by content. */
    unsigned ret=UINT32_MAX;
    for (unsigned k=0;k<f.nb;k++) if (f.block[k].exit==AIR_RET) ret=k;
    assert(ret!=UINT32_MAX && f.block[0].exit==AIR_JMP && f.block[0].target==ret);
    if (!i) { source=scratch.source; exit_imm=scratch.exit_imm; }
    else assert(source==scratch.source && exit_imm==scratch.exit_imm);
  }
  air_optimizer_scratch_dispose(&scratch);
  assert(!scratch.source && !scratch.exit_imm);
  release(a);
}

#if defined(__linux__) && defined(__x86_64__)
/* Disjoint lexical loops don't make the intervening block hot. */
static void x64_loop_weights(void) {
  AirValue v[] = {VGET,VGET,VGET,VGET,VGET,VGET,VGET,VGET};
  for (unsigned i=0;i<ARRAY_SIZE(v);i++) v[i].imm=i;
  AirBlock b[] = {
    BLOCK(0,1,AIR_NEXT,0,0), BLOCK(1,2,AIR_NEXT,0,0),
    BLOCK(2,3,AIR_JNZ,2,1), BLOCK(3,4,AIR_NEXT,0,0),
    BLOCK(4,5,AIR_NEXT,0,0), BLOCK(5,6,AIR_JNZ,5,4),
    BLOCK(6,7,AIR_NEXT,0,0), BLOCK(7,8,AIR_RET,7,0),
  };
  unsigned last[] = {1,2,3,4,0,6,7,8};
  int weights[ARRAY_SIZE(v)];
  AirAllocation a = {.last=last};
  AirFunction f = {.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=ARRAY_SIZE(b),
                   .nvars=ARRAY_SIZE(v)};
  assert(x64_loop_slot_weights(&f,&a,weights));
  int expected[] = {1,8,8,1,0,8,1,1};
  assert(!memcmp(weights,expected,sizeof weights));
  b[2].exit=b[5].exit=AIR_NEXT;
  assert(!x64_loop_slot_weights(&f,&a,weights));
  /* An acyclic backward jump (non-dominating target) must not be weighted as a loop. */
  AirBlock ac[] = {
    BLOCK(0,1,AIR_JNZ,0,2),
    BLOCK(1,2,AIR_RET,1,0),
    BLOCK(2,3,AIR_JMP,0,1),
    BLOCK(3,4,AIR_JMP,0,0), /* unreachable block targeting entry */
  };
  unsigned alast[] = {1,2,3,4};
  AirAllocation aa = {.last=alast};
  AirFunction af = {.v=v,.nv=4,.block=ac,.nb=ARRAY_SIZE(ac),.nvars=4};
  assert(!x64_loop_slot_weights(&af,&aa,weights));
  AirSwitch sw = {.count=2,.default_block=3};
  AirSwitchCase cases[] = {{.key=1,.block=1}, {.key=2,.block=1}};
  b[2]=(AirBlock)BLOCK(2,3,AIR_SWITCH,2,0);
  f.switches=&sw; f.nswitches=1;
  f.switch_cases=cases; f.nswitch_cases=ARRAY_SIZE(cases);
  assert(x64_loop_slot_weights(&f,&a,weights));
  assert(weights[1]==8 && weights[2]==8 && weights[3]==1 && weights[5]==1);
}

/* A loop elsewhere in the function must not disqualify an unrolled
 * sequence. Test the ranking in isolation before loads can be folded. */
static void x64_unrolled_frame_weights(void) {
  AirValue v[11] = {{.op=AIR_ARG,.type=AIR_I64},
                    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, IMM(1),
                    {.op=AIR_STORE,.a=1,.b=2,.aux=8}};
  unsigned last[11];
  int spill[11];
  for (unsigned i=0;i<ARRAY_SIZE(v);i++) {
    if (i>=4) v[i]=(AirValue){.op=AIR_LOAD,.type=AIR_I64,.a=1,.aux=8};
    last[i]=i+1;
    spill[i]=i==1 ? AIR_FRAME_FOLDED : -1;
  }
  AirBlock b[]={BLOCK(0,1,AIR_JNZ,0,0),BLOCK(1,11,AIR_RET,10,0)};
  AirFunction f={.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=2,.frame_size=8};
  AirAllocation a={.last=last,.spill=spill};
  unsigned weights[X64_FRAME_WORDS]={0};
  assert(x64_frame_weights(&f,&a,weights)==1 && weights[0]==8);
  last[4]=0;
  memset(weights,0,sizeof weights);
  assert(!x64_frame_weights(&f,&a,weights));
  last[4]=5;
  uint32_t counts[]={100,0};
  f.block_counts=counts;
  memset(weights,0,sizeof weights);
  assert(!x64_frame_weights(&f,&a,weights) && !weights[0]);
}

static uint64_t frame_call_trace;
static uint64_t frame_note(uint64_t j) {
  frame_call_trace=10*frame_call_trace+j;
  return j;
}

static void x64_sparse_deep_frame_promotion(unsigned mode) {
  enum { PAD = 276, NB_MAX = 4 + PAD };
  int64_t deep_off = -2392;
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I64},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)deep_off}, IMM(4),
    {.op=AIR_STORE,.a=1,.b=2,.aux=8},
    /* mode 1 overwrites v[4..6] with a partial overlap store at -2390;
     * otherwise they are harmless NOPs. */
    {.op=AIR_NOP}, {.op=AIR_NOP}, {.op=AIR_NOP},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)deep_off},
    {.op=AIR_LOAD,.type=AIR_I64,.a=7,.aux=8},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)deep_off},
    IMM(1),
    {.op=AIR_SUB,.type=AIR_I64,.a=8,.b=10},
    {.op=AIR_STORE,.a=9,.b=11,.aux=8},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)deep_off},
    {.op=AIR_LOAD,.type=AIR_I64,.a=13,.aux=8},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)deep_off},
    {.op=AIR_LOAD,.type=AIR_I64,.a=15,.aux=8},
    IMM(42),
    {.op=AIR_ADD,.type=AIR_I64,.a=16,.b=17},
  };
  if (mode == 1) {
    v[4] = (AirValue){.op=AIR_FRAME_ADDR,.imm=(uint64_t)(deep_off + 2)};
    v[5] = (AirValue)IMM(0);
    v[6] = (AirValue){.op=AIR_STORE,.a=4,.b=5,.aux=2};
  }
  AirBlock b[NB_MAX];
  unsigned nb = 0;
  if (mode == 2) {
    b[nb++] = (AirBlock)BLOCK(0,1,AIR_NEXT,0,0);
    for (unsigned p = 0; p < PAD; p++)
      b[nb++] = (AirBlock)BLOCK(1,1,AIR_NEXT,0,0);
    b[nb++] = (AirBlock)BLOCK(1,7,AIR_NEXT,0,0);
    unsigned loop = nb;
    b[nb++] = (AirBlock)BLOCK(7,15,AIR_JNZ,14,loop);
    b[nb++] = (AirBlock)BLOCK(15,19,AIR_RET,18,0);
  } else {
    b[nb++] = (AirBlock)BLOCK(0,1,AIR_NEXT,0,0);
    b[nb++] = (AirBlock)BLOCK(1,7,AIR_NEXT,0,0);
    unsigned loop = nb;
    b[nb++] = (AirBlock)BLOCK(7,15,AIR_JNZ,14,loop);
    b[nb++] = (AirBlock)BLOCK(15,19,AIR_RET,18,0);
  }
  uint8_t abi = 0;
  AirFunction f = {.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=nb,
                   .frame_size=3072,.argc=1,.param_f64=&abi};
  /* The only backedges are switch cases, including a range. The default
   * exits when the decremented word reaches zero. */
  AirSwitch sw = {.count=2,.default_block=3};
  AirSwitchCase cases[] = {{.key=1,.block=2}, {.key=2,.span=1,.block=2}};
  if (mode == 3) {
    b[2] = (AirBlock)BLOCK(7,15,AIR_SWITCH,14,0);
    f.switches = &sw; f.nswitches = 1;
    f.switch_cases = cases; f.nswitch_cases = ARRAY_SIZE(cases);
  }
  AirAllocation a = {0};
  X64Layout l = {0};
  assert(air_valid(&f) && air_optimize(&f,&a) && x64_allocate(&f,&a,&l));
  if (mode == 1) {
    assert(l.registered_frame_slots == 0u);
  } else {
    assert(l.n_frame_slots == 1 && l.frame_slot_offs[0] == deep_off);
    assert(l.registered_frame_slots == 1u);
    assert(x64_verify_allocation(&f,&a,&l));
    AirOffsets off = {0};
    X64Stream code = {0};
    assert(x64_generate(&f,&a,&l,&off,&code));
    void *page = mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(page != MAP_FAILED);
    memcpy(page,code.bytes,code.len);
    assert(!mprotect(page,code.len,PROT_READ|PROT_EXEC));
    uint64_t (*fn)(uint64_t) = page;
    assert(fn(42) == 42 && fn(0) == 42);
    assert(!munmap(page,code.len));
    free(off.value); free(off.end); free(off.block);
    free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
  }
  release(a);
  free(a.var_reg); free(a.var_slot);
  free(l.arg_is_reg); free(l.arg_loc);
}

static void x64_private_frame_loop(unsigned mode) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I64},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, IMM(4),
    {.op=AIR_STORE,.a=1,.b=2,.aux=8},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},
    {.op=AIR_LOAD,.type=AIR_I64,.a=4,.aux=8},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-12}, /* disjoint narrow read */
    {.op=AIR_LOAD,.type=AIR_I64,.a=6,.aux=4},
    IMM((uintptr_t)frame_note), {.op=AIR_CALL,.type=AIR_I64,.a=8},
    IMM(1), {.op=AIR_SUB,.type=AIR_I64,.a=5,.b=10},
    {.op=AIR_STORE,.a=4,.b=11,.aux=8}, IMM(71),
  };
  AirBlock b[] = {
    BLOCK(0,1,AIR_NEXT,0,0), BLOCK(1,4,AIR_NEXT,0,0),
    BLOCK(4,13,AIR_JNZ,11,2), BLOCK(13,14,AIR_RET,13,0),
  };
  AirCall call={.nargs=1};
  AirCallArg ca={.val=5};
  uint8_t abi=0;
  AirFunction f={.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=ARRAY_SIZE(b),
                 .frame_size=16,.argc=1,.param_f64=&abi,
                 .calls=&call,.ncalls=1,.call_args=&ca,.ncall_args=1};
  if (mode==1) b[0]=(AirBlock)BLOCK(0,1,AIR_JNZ,0,2); /* skips initialization */
  if (mode==2) v[6].imm=(uint64_t)-7; /* partial overlap */
  if (mode==3) ca.val=4; /* escapes through call */
  /* mode 4 is the private-frame-overwrite probe from optimizer-rule-dsl.md:
   * deleting the earlier of two full 8-byte writes must not disable slot
   * promotion, but it does, so the elision draft stays inspection-only. */
  if (mode==4) v[3]=(AirValue){.op=AIR_NOP};
  /* Either a case or the default can reach the load before the store. */
  AirSwitch sw={.count=1,.default_block=mode==5 ? 2 : 1};
  AirSwitchCase row={.key=17,.block=mode==5 ? 1 : 2};
  if (mode==5 || mode==6) {
    b[0]=(AirBlock)BLOCK(0,1,AIR_SWITCH,0,0);
    f.switches=&sw; f.nswitches=1;
    f.switch_cases=&row; f.nswitch_cases=1;
  }
  AirAllocation a={0};
  X64Layout l={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && x64_allocate(&f,&a,&l));
  assert(l.registered_frame_slots == (mode ? 0u : 1u));
  if (!mode) {
    AirOffsets off={0};
    X64Stream code={0};
    assert(x64_generate(&f,&a,&l,&off,&code));
    void *page=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(page!=MAP_FAILED);
    memcpy(page,code.bytes,code.len);
    assert(!mprotect(page,code.len,PROT_READ|PROT_EXEC));
    uint64_t (*fn)(uint64_t)=page;
    frame_call_trace=0;
    assert(fn(0)==71 && frame_call_trace==4321);
    munmap(page,code.len);
    free(off.value); free(off.end); free(off.block);
    free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
  }
  release(a);
  free(a.var_reg); free(a.var_slot);
  free(l.arg_is_reg); free(l.arg_loc);
}

static void reusable_x64_arguments(void) {
  AirValue v[]={
      {.op=AIR_ARG,.type=AIR_I64,.imm=0},
      {.op=AIR_ARG,.type=AIR_I64,.imm=1},
      {.op=AIR_ADD,.type=AIR_I64,.a=0,.b=1}
  };
  AirBlock b[]={BLOCK(0,3,AIR_RET,2,0)};
  uint8_t param[]={0,0};
  AirFunction f={.v=v,.nv=3,.block=b,.nb=1,.argc=2,.param_f64=param};
  AirAllocation a={0};
  X64ArgScratch args={0};
  X64Layout l={0};
  assert(air_valid(&f) && air_optimize(&f,&a));
  assert(x64_allocate_with_args(&f,&a,&l,&args));
  int *data=args.data;
  assert(l.arg_is_reg[0] && l.arg_is_reg[1] && l.arg_loc[0]!=l.arg_loc[1]);
  assert(x64_allocate_with_args(&f,&a,&l,&args) && args.data==data);
  assert(l.arg_is_reg==data && l.arg_loc==data+args.cap);
  x64_arg_scratch_dispose(&args);
  assert(!args.data && !args.cap);
  release(a);
}
#endif

static void literal_diamond(int extra_edge, int zero) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I64},
    {.op=AIR_IMM,.type=AIR_I64,.imm=5},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_SLT,.a=0,.b=1},
    {.op=AIR_IMM,.type=AIR_I64,.imm=1},
    {.op=AIR_VSET,.type=AIR_I64,.a=3},
    {.op=AIR_IMM,.type=AIR_I64,.imm=2},
    {.op=AIR_VSET,.type=AIR_I64,.a=5},
    {.op=AIR_VGET,.type=AIR_I64},
  };
  if (zero) v[5].imm=0;
  AirBlock b[] = {
    {.end=3,.exit=AIR_JNZ,.result=2,.target=2},
    {.start=3,.end=5,.exit=AIR_JMP,.target=3},
    {.start=5,.end=7,.exit=AIR_NEXT},
    {.start=7,.end=8,.exit=AIR_RET,.result=7},
    {.start=8,.end=8,.exit=AIR_JMP,.target=1},
  };
  AirVar vars[]={{.type=AIR_I64}};
  AirFunction f={.v=v,.nv=8,.block=b,.nb=extra_edge ? 5 : 4,.vars=vars,
                 .nvars=1,.argc=1};
  AirAllocation alloc={0};
  assert(air_valid(&f) && air_optimize(&f,&alloc) && air_valid(&f));
  if (extra_edge) {
    assert(b[0].exit==AIR_JNZ && v[4].op==AIR_VSET && v[6].op==AIR_VSET);
  } else {
    assert(b[0].end==7 && b[0].exit==AIR_NEXT && v[5].op==AIR_SELECT);
    assert(v[v[5].b].imm==(zero?0u:2u) && v[v[5].c].imm==1);
    air_plan_native_operands(&f,&alloc,1);
    assert(alloc.spill[2]==AIR_CMP_SELECT_FUSED && !alloc.last[2]);
    assert(alloc.last[0]==6 && alloc.last[1]==6);
  }
  free(alloc.last); free(alloc.reg); free(alloc.spill);
}

/* Each branch reads a separate virtual slot, but the exact values stored
 * there were computed in the head. Check the optimized IR and execute it
 * against an independent unsigned C expression, including high-bit values. */
static void saved_slot_diamond(unsigned mode) {
  enum { TWO_SLOTS, FALSE_IMM, TRUE_IMM, EXTRA_PRED, PROFILE, PROBABILITY,
         PRIOR_BLOCK_DEF, UNSUPPORTED_DEF, MEMORY_SOURCE, SIGNED_PAIR };
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0}, {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_ARG,.type=AIR_U64,.imm=2},
    {.op=AIR_VSET,.type=AIR_U64,.a=1,.imm=1},
    {.op=AIR_ADD,.type=AIR_U64,.a=1,.b=2},
    {.op=AIR_VSET,.type=AIR_U64,.a=4,.imm=1}, /* overwrite: last writer wins */
    {.op=AIR_VSET,.type=AIR_U64,.a=2,.imm=2},
    {.op=AIR_VGET,.type=AIR_U64,.imm=1}, {.op=AIR_VSET,.type=AIR_U64,.a=7},
    {.op=AIR_VGET,.type=AIR_U64,.imm=2}, {.op=AIR_VSET,.type=AIR_U64,.a=9},
    {.op=AIR_VGET,.type=AIR_U64},
  };
  if (mode == FALSE_IMM) v[7] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=0};
  if (mode == TRUE_IMM) v[9] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_MAX};
  if (mode == UNSUPPORTED_DEF) v[4].op=AIR_MUL; /* valid, not on this rule's list */
  AirBlock b[]={BLOCK(0,7,AIR_JNZ,0,2),BLOCK(7,9,AIR_JMP,0,3),
                BLOCK(9,11,AIR_NEXT,0,0),BLOCK(11,12,AIR_RET,11,0),
                BLOCK(12,12,AIR_JMP,0,1)};
  AirVar vars[]={{.type=AIR_U64},{.type=AIR_U64},{.type=AIR_U64},{.type=AIR_U64}};
  uint8_t abi[3]={0};
  const uint32_t counts[]={100,40,60,100};
  const uint16_t prob[]={39321,0,0,0};
  AirFunction f={.v=v,.nv=12,.block=b,.nb=mode==EXTRA_PRED?5:4,.vars=vars,
                 .nvars=4,.argc=3,.param_f64=abi,.block_counts=mode==PROFILE?counts:NULL,
                 .branch_prob=mode==PROBABILITY?prob:NULL};
  unsigned head=0;
  if (mode == PRIOR_BLOCK_DEF) {
    /* The false-arm slot is valid, but its reaching store is not in the head. */
    memmove(b+1,b,4*sizeof *b); f.nb=5; head=1;
    b[0]=(AirBlock)BLOCK(0,3,AIR_NEXT,0,0);
    b[1]=(AirBlock)BLOCK(3,7,AIR_JNZ,3,3); b[2].target=4;
    v[2]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=1,.imm=3};
    v[3]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=0};
    v[4]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=2};
    v[6].a=4; v[7].imm=3;
  }
  if (mode == MEMORY_SOURCE)
    v[4]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=1,.aux=8};
  if (mode == SIGNED_PAIR) {
    for(unsigned i=0;i<ARRAY_SIZE(v);i++) v[i].type=AIR_I64;
    for(unsigned i=0;i<ARRAY_SIZE(vars);i++) vars[i].type=AIR_I64;
  }
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  int converted = b[head].exit == AIR_NEXT && b[head].end == 11 && v[9].op == AIR_SELECT;
  assert(converted == (mode <= TRUE_IMM || mode == SIGNED_PAIR));
  if (converted) {
    assert(v[9].a==0 && v[9].b==(mode==TRUE_IMM?8u:2u) && v[9].c==(mode==FALSE_IMM?7u:4u));
  } else {
    assert(b[head].exit==AIR_JNZ);
  }
#if defined(__linux__) && defined(__x86_64__)
  {
    AirOffsets off={0}; X64Layout layout={0}; X64Stream code={0};
    assert(x64_allocate(&f,&a,&layout) && x64_generate(&f,&a,&layout,&off,&code));
    void *buf=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(buf!=MAP_FAILED);
    memcpy(buf,code.bytes,code.len);
    assert(!mprotect(buf,code.len,PROT_READ|PROT_EXEC));
    typedef uint64_t (*Fn)(uint64_t,uint64_t,uint64_t);
    Fn fn=(Fn)buf;
    const uint64_t values[]={0,1,7,UINT64_MAX,UINT64_C(0x8000000000000000)};
    for(unsigned i=0;i<ARRAY_SIZE(values);i++) for(unsigned j=0;j<ARRAY_SIZE(values);j++)
      for(unsigned k=0;k<ARRAY_SIZE(values);k++) {
        uint64_t cond=values[i], x=values[j], y=values[k];
        uint64_t no = mode==FALSE_IMM?0:mode==UNSUPPORTED_DEF?x*y:
                      (mode==MEMORY_SOURCE || mode==PRIOR_BLOCK_DEF)?x:x+y;
        uint64_t arg = mode==MEMORY_SOURCE?(uintptr_t)&x:x;
        uint64_t yes=mode==TRUE_IMM?UINT64_MAX:y;
        assert(fn(cond,arg,y)==(cond?yes:no));
      }
    assert(!munmap(buf, code.len)); free(a.var_reg); free(a.var_slot);
    free(layout.arg_is_reg); free(layout.arg_loc); free(off.value); free(off.end);
    free(off.block); free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
  }
#endif
  release(a);
}

static void nested_bounds(int outer_max, int unsigned_order, uint64_t inner,
                          uint64_t outer, int expect) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I64},
    {.op=AIR_IMM,.type=AIR_I64,.imm=inner},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=unsigned_order?AIR_CC_UGT:AIR_CC_SGT,.a=0,.b=1},
    {.op=AIR_SELECT,.type=AIR_I64,.a=2,.b=0,.c=1},
    {.op=AIR_IMM,.type=AIR_I64,.imm=outer},
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=4,.b=3,
     .aux=outer_max?(unsigned_order?AIR_CC_ULE:AIR_CC_SLE):
                    (unsigned_order?AIR_CC_UGE:AIR_CC_SGE)},
    {.op=AIR_SELECT,.type=AIR_I64,.a=5,.b=3,.c=4},
  };
  AirBlock b={.end=7,.exit=AIR_RET,.result=6};
  AirFunction f={.v=v,.nv=7,.block=&b,.nb=1,.argc=1};
  AirAllocation alloc={0};
  assert(air_valid(&f) && air_optimize(&f,&alloc) && air_valid(&f));
  assert(b.result==(unsigned)expect);
  free(alloc.last); free(alloc.reg); free(alloc.spill);
}

/* select(c,x,y) OP select(c,y,x) is x OP y for a commutative OP. The pair is
 * a min/max pair when c orders x and y, but the proof never inspects c.
 * negative: 1 = arms not swapped, 2 = different condition values. */
static void minmax_pair(AirOp op, int negative) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},        /* 0 x */
    {.op=AIR_ARG,.type=AIR_U64,.imm=1}, /* 1 y */
    {.op=AIR_ICMP,.type=AIR_U64,.aux=AIR_CC_ULT,.a=0,.b=1}, /* 2 cond */
    {.op=AIR_ICMP,.type=AIR_U64,.aux=AIR_CC_ULT,.a=1,.b=0}, /* 3 other cond */
    {.op=AIR_SELECT,.type=AIR_U64,.a=2,.b=0,.c=1},          /* 4 min */
    {.op=AIR_SELECT,.type=AIR_U64,.a=negative==2?3:2,
     .b=negative==1?0:1,.c=negative==1?2:0},                /* 5 max or near miss */
    {.op=op,.type=AIR_U64,.a=4,.b=5,.aux=op==AIR_ICMP?AIR_CC_EQ:0}, /* 6 */
  };
  AirBlock b={.end=7,.exit=AIR_RET,.result=6};
  AirFunction f={.v=v,.nv=7,.block=&b,.nb=1,.argc=2};
  AirAllocation alloc={0};
  assert(air_valid(&f) && air_optimize(&f,&alloc) && air_valid(&f));
  if (negative) assert(v[6].a==4 && v[6].b==5);
  else assert(v[6].a==0 && v[6].b==1);
  free(alloc.last); free(alloc.reg); free(alloc.spill);
}

/* A non-commutative operation over the same pair must keep both selects. */
static void minmax_pair_noncommutative(void) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_ICMP,.type=AIR_U64,.aux=AIR_CC_ULT,.a=0,.b=1},
    {.op=AIR_SELECT,.type=AIR_U64,.a=2,.b=0,.c=1},
    {.op=AIR_SELECT,.type=AIR_U64,.a=2,.b=1,.c=0},
    {.op=AIR_SUB,.type=AIR_U64,.a=3,.b=4},
  };
  AirBlock b={.end=6,.exit=AIR_RET,.result=5};
  AirFunction f={.v=v,.nv=6,.block=&b,.nb=1,.argc=2};
  AirAllocation alloc={0};
  assert(air_valid(&f) && air_optimize(&f,&alloc) && air_valid(&f));
  assert(v[5].op==AIR_SUB && v[5].a==3 && v[5].b==4);
  free(alloc.last); free(alloc.reg); free(alloc.spill);
}

/* select(c, x, -x) == 0 is x == 0 for every selector c. */
static void select_neg_zero(int negative) {  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},       /* 0 x */
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},/* 1 z */
    {.op=AIR_NEG,.type=AIR_U64,.a=0},  /* 2 -x */
    {.op=AIR_ICMP,.type=AIR_U64,.aux=AIR_CC_ULT,.a=0,.b=1}, /* 3 any condition */
    {.op=AIR_SELECT,.type=AIR_U64,.a=3,.b=negative==2?0:2,
     .c=negative==2?1:0},             /* 4 select(c,-x,x), or unrelated arms */
    {.op=AIR_IMM,.type=AIR_U64,.imm=negative==1?1:0}, /* 5 zero, or nonzero */
    {.op=AIR_ICMP,.type=AIR_U64,.aux=AIR_CC_EQ,.a=4,.b=5}, /* 6 */
  };
  AirBlock b={.end=7,.exit=AIR_RET,.result=6};
  AirFunction f={.v=v,.nv=7,.block=&b,.nb=1,.argc=2};
  AirAllocation alloc={0};
  assert(air_valid(&f) && air_optimize(&f,&alloc) && air_valid(&f));
  if (negative) assert(v[6].a==4 && v[6].b==5);
  else assert(v[6].a==0 && v[6].b==5 && v[6].aux==AIR_CC_EQ);
  free(alloc.last); free(alloc.reg); free(alloc.spill);
}

/* min(min(x,y),z) / max(max(x,y),z) keep the inner select when z is one of
 * its inputs; the mixed min(max(x,y),z) / max(min(x,y),z) keep z. */
static void minmax_absorb(int inner_max, int survivor_is_input, int outer_max,
                          int expect) {
  unsigned survivor = survivor_is_input ? 0u : 2u;
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I64},
    {.op=AIR_ARG,.type=AIR_I64,.imm=1},
    {.op=AIR_ARG,.type=AIR_I64,.imm=2},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_SLT,.a=0,.b=1},
    {.op=AIR_SELECT,.type=AIR_I64,.a=3,.b=inner_max?1:0,.c=inner_max?0:1},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=outer_max?AIR_CC_SGT:AIR_CC_SLT,.a=4,.b=survivor},
    {.op=AIR_SELECT,.type=AIR_I64,.a=5,.b=4,.c=survivor},
  };
  AirBlock b={.end=7,.exit=AIR_RET,.result=6};
  AirFunction f={.v=v,.nv=7,.block=&b,.nb=1,.argc=3};
  AirAllocation alloc={0};
  assert(air_valid(&f) && air_optimize(&f,&alloc) && air_valid(&f));
  assert(b.result==(unsigned)expect);
  free(alloc.last); free(alloc.reg); free(alloc.spill);
}

/* min(max(x,a),max(x,b)) and friends: the dominating existing select wins.
 * outer_max picks the larger literal, otherwise the smaller one. */
static void minmax_bound(int outer_max, int same_input, int same_direction,
                         uint64_t a, uint64_t b, int expect_second) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I64},        /* 0 x */
    {.op=AIR_ARG,.type=AIR_I64,.imm=1}, /* 1 y */
    {.op=AIR_IMM,.type=AIR_I64,.imm=(uint64_t)a}, /* 2 */
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_SGT,.a=0,.b=2},
    {.op=AIR_SELECT,.type=AIR_I64,.a=3,.b=0,.c=2}, /* 4 max(x,a) */
    {.op=AIR_IMM,.type=AIR_I64,.imm=(uint64_t)b}, /* 5 */
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=same_direction?AIR_CC_SGT:AIR_CC_SLT,
     .a=same_input?0:1,.b=5},
    {.op=AIR_SELECT,.type=AIR_I64,.a=6,.b=same_input?0:1,.c=5}, /* 7 bound */
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=outer_max?AIR_CC_SGT:AIR_CC_SLT,.a=4,.b=7},
    {.op=AIR_SELECT,.type=AIR_I64,.a=8,.b=4,.c=7}, /* 9 */
  };
  AirBlock blk={.end=10,.exit=AIR_RET,.result=9};
  AirFunction f={.v=v,.nv=10,.block=&blk,.nb=1,.argc=2};
  AirAllocation alloc={0};
  assert(air_valid(&f) && air_optimize(&f,&alloc) && air_valid(&f));
  assert(blk.result==(expect_second==-1?9u:expect_second?7u:4u));
  free(alloc.last); free(alloc.reg); free(alloc.spill);
}

/* min(x,y) < max(x,y) is x != y; the other ordered predicates normalize to a
 * self-comparison (true/false) or x == y. Mismatched signedness or a selector
 * that is not an ordering compare must not fire. */
static void minmax_ordered(AirCc inner, AirCc outer, int swapped, int expect) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I64},
    {.op=AIR_ARG,.type=AIR_I64,.imm=1},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=inner,.a=0,.b=1},
    {.op=AIR_SELECT,.type=AIR_I64,.a=2,.b=0,.c=1}, /* min under inner */
    {.op=AIR_SELECT,.type=AIR_I64,.a=2,.b=swapped?1:0,.c=swapped?0:1},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=outer,.a=3,.b=4},
  };
  AirBlock b={.end=6,.exit=AIR_RET,.result=5};
  AirFunction f={.v=v,.nv=6,.block=&b,.nb=1,.argc=2};
  AirAllocation alloc={0};
  assert(air_valid(&f) && air_optimize(&f,&alloc) && air_valid(&f));
  if (expect==-1) assert(v[5].aux==outer && v[5].a==3 && v[5].b==4);
  else switch (expect) {
  case 0: assert(v[5].aux==AIR_CC_NE && v[5].a==0 && v[5].b==1); break;
  case 1: assert(v[5].aux==AIR_CC_SLE && v[5].a==0 && v[5].b==0); break;
  case 2: assert(v[5].aux==AIR_CC_SGT && v[5].a==0 && v[5].b==0); break;
  case 3: assert(v[5].aux==AIR_CC_EQ && v[5].a==0 && v[5].b==1); break;
  }
  free(alloc.last); free(alloc.reg); free(alloc.spill);
}

/* select(c,x,-x) + select(c,-x,x) is zero for every selector c. */
static void minmax_neg_sum(int negative) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},       /* 0 x */
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},/* 1 z */
    {.op=AIR_NEG,.type=AIR_U64,.a=negative?1:0}, /* 2 -x (or -z) */
    {.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=0,.c=2}, /* 3 select(c,x,-x) */
    {.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=negative?2:2,.c=negative?0:0}, /* 4 */
    {.op=AIR_ADD,.type=AIR_U64,.a=3,.b=4}, /* 5 */
  };
  AirBlock b={.end=6,.exit=AIR_RET,.result=5};
  AirFunction f={.v=v,.nv=6,.block=&b,.nb=1,.argc=2};
  AirAllocation alloc={0};
  assert(air_valid(&f) && air_optimize(&f,&alloc) && air_valid(&f));
  if (negative) assert(v[5].op==AIR_ADD);
  else assert(v[5].op==AIR_IMM && v[5].imm==0);
  free(alloc.last); free(alloc.reg); free(alloc.spill);
}

static void interval_fold(int ordered, int keep_other_use, int is_unsigned) {
  uint64_t lo = is_unsigned ? UINT64_MAX - 100 : (uint64_t)-40;
  uint64_t hi = is_unsigned ? UINT64_MAX - 30 : 30;
  if (!ordered) { uint64_t t=lo; lo=hi; hi=t; }
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=hi},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=is_unsigned?AIR_CC_UGE:AIR_CC_SGE,.a=1,.b=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=lo},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=is_unsigned?AIR_CC_ULE:AIR_CC_SLE,.a=3,.b=0},
    {.op=AIR_AND,.type=AIR_BOOL,.a=4,.b=2},
    {.op=AIR_ADD,.type=AIR_U64,.a=5,.b=2},
  };
  AirBlock b={.end=keep_other_use?7u:6u,.exit=AIR_RET,.result=keep_other_use?6u:5u};
  AirFunction f={.v=v,.nv=b.end,.block=&b,.nb=1,.argc=1};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  if (!ordered) assert(v[5].op==AIR_IMM && !v[5].imm);
  else if (keep_other_use) assert(v[5].op==AIR_AND && v[2].op==AIR_ICMP);
  else {
    assert(v[2].op==AIR_IMM && v[2].imm==hi-lo);
    assert(v[4].op==AIR_SUB && v[4].a==0 && v[4].b==3);
    assert(v[5].op==AIR_ICMP && v[5].aux==AIR_CC_ULE);
  }
  free(a.last); free(a.reg); free(a.spill);
}

/* Both edges, swapped operands, mutable slots and an independent entry. */
static void edge_facts(int mode) {
  AirValue v[] = {
    VGET, IMM(8), {.op=AIR_ICMP,.type=AIR_BOOL,.a=0,.b=1,.aux=AIR_CC_ULT},
    IMM(5),
    VGET, IMM(16), {.op=AIR_ICMP,.type=AIR_BOOL,.a=5,.b=4,.aux=AIR_CC_UGT},
    IMM(10), IMM(20), IMM(30)
  };
  AirBlock b[] = {
    BLOCK(0,3,AIR_JNZ,2,2), BLOCK(3,4,AIR_RET,3,0),
    BLOCK(4,7,AIR_JNZ,6,4), BLOCK(7,8,AIR_RET,7,0),
    BLOCK(8,9,AIR_RET,8,0), BLOCK(9,10,AIR_RET,9,0)
  };
  if (mode == 1) {  /* Independent entry to b2. */
    b[5] = (AirBlock)BLOCK(9,10,AIR_JMP,0,2);
  } else if (mode == 2) { /* righthand block can be entered indirectly. */
    v[9] = (AirValue){.op=AIR_LADDR,.type=AIR_I64,.aux=2};
  } else if (mode == 3) { /* False edge implies x >= 8. */
    b[0].target = 4;
    b[1] = (AirBlock)BLOCK(3,7,AIR_JNZ,6,4);
    b[2] = (AirBlock)BLOCK(7,7,AIR_JMP,0,3);
    v[5].imm = 8;
  } else if (mode == 4) { /* Predicated old value differs from successor's value. */
    v[3] = (AirValue)VSET(1);
    b[0].end = b[1].start = 4;
    b[1] = (AirBlock)BLOCK(4,4,AIR_JMP,0,5);
  } else if (mode == 5) { /* A comparison with a different value. */
    v[5].imm = 6;
  } else if (mode == 6) { /* ARG rereads are deliberately outside the rule. */
    v[0].op = v[4].op = AIR_ARG;
  } else if (mode == 7) { /* Taken and fallthrough eventually reach the same block. */
    b[1] = (AirBlock)BLOCK(3,4,AIR_JMP,0,2);
  } else if (mode == 8) { /* A bare nonzero test establishes x != 0. */
    b[0].result = 0;
    v[6] = (AirValue){.op=AIR_ZERO,.type=AIR_BOOL,.a=4};
  }

  /* Stable identity tags: unreachable-block cleanup renumbers blocks and
   * compacts values. */
  for (unsigned k=0;k<ARRAY_SIZE(b);k++) b[k].line=(int)(1000+k);
  v[6].line=6006;
  AirVar vars[] = {{.type=AIR_I64}};
  uint8_t param[] = {0};
  AirFunction f = {.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=ARRAY_SIZE(b),
                   .vars=vars,.nvars=1,.argc=1,.param_f64=param};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  unsigned tag[6];
  for (unsigned k=0;k<6;k++) {
    tag[k]=UINT32_MAX;
    for (unsigned j=0;j<f.nb;j++) if (b[j].line==(int)(1000+k)) tag[k]=j;
  }
  unsigned cmp=UINT32_MAX;
  for (unsigned i=0;i<f.nv;i++) if (f.v[i].line==6006) cmp=i;
  int cmp_dead = cmp==UINT32_MAX || !a.last[cmp];
  if (mode == 0) {
    /* The right arm's test folds to a jump, threading retargets the entry
     * branch straight to block 4 and cleanup drops the empty forwarder. */
    assert(tag[0]!=UINT32_MAX && tag[4]!=UINT32_MAX && tag[2]==UINT32_MAX &&
           b[tag[0]].exit == AIR_JNZ && b[tag[0]].target == tag[4] && cmp_dead);
  } else if (mode == 3) {
    assert(tag[1]!=UINT32_MAX && b[tag[1]].exit == AIR_NEXT && cmp_dead);
  } else if (mode == 8) {
    /* The bare test makes the block a fallthrough; threading retargets the
     * entry branch and cleanup drops the now-unreachable block. */
    assert(tag[0]!=UINT32_MAX && tag[3]!=UINT32_MAX && tag[2]==UINT32_MAX &&
           b[tag[0]].exit == AIR_JNZ && b[tag[0]].target == tag[3] && cmp_dead);
  } else {
    assert(tag[2]!=UINT32_MAX && b[tag[2]].exit == AIR_JNZ &&
           cmp!=UINT32_MAX && a.last[cmp]);
  }
  release(a);
}

static void edge_outcome_oracle(void) {
  const uint64_t edge[] = {0,1,7,8,9,15,16,17,INT64_MAX,UINT64_C(1)<<63,
                           (UINT64_C(1)<<63)+1,UINT64_MAX-1,UINT64_MAX};
  for (int a=0;a<10;a++)
    for (int b=0;b<10;b++)
      for (unsigned i=0;i<ARRAY_SIZE(edge);i++)
        for (unsigned j=0;j<ARRAY_SIZE(edge);j++)
          for (int taken=0;taken<2;taken++) {
            AirEdgeTest fact = {0,(unsigned)air_local_cc_mask(a)^(taken?0:7),
                                air_local_cc_family(a),edge[i]};
            AirEdgeTest query = {0,(unsigned)air_local_cc_mask(b),
                                 air_local_cc_family(b),edge[j]};
            unsigned outcomes=air_edge_outcomes(&fact,&query);
            unsigned hits=outcomes&query.mask;
            if (hits && hits!=outcomes) continue;
            for (unsigned k=0;k<ARRAY_SIZE(edge);k++)
              if (air_fold_icmp((AirCc)a,edge[k],edge[i])==(unsigned)taken)
                assert(air_fold_icmp((AirCc)b,edge[k],edge[j]) == !!hits);
          }
}

#if defined(__linux__) && defined(__x86_64__)
static void indexed_literal_base(void) {
  uint64_t cells[] = {17, 81, 33, 54};
  AirValue v[] = {
    IMM((uintptr_t)cells), {.op=AIR_ARG}, IMM(3),
    {.op=AIR_SHL,.a=1,.b=2}, {.op=AIR_ADD,.a=0,.b=3},
    {.op=AIR_LOAD,.a=4,.aux=8},
  };
  AirBlock b = BLOCK(0,6,AIR_RET,5,0);
  uint8_t abi[]={0};
  AirFunction f={.v=v,.nv=6,.block=&b,.nb=1,.argc=1,.param_f64=abi};
  AirAllocation a={0};
  X64Layout l={0};
  AirOffsets off={0};
  X64Stream code={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && x64_allocate(&f,&a,&l));
  assert(a.spill[4] == X64_SCALED_ADDRESS && !a.last[3] && !a.last[4]);
  assert(x64_generate(&f,&a,&l,&off,&code));
  void *page=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page != MAP_FAILED);
  memcpy(page,code.bytes,code.len);
  assert(!mprotect(page,code.len,PROT_READ|PROT_EXEC));
  uint64_t (*read_cell)(uint64_t)=page;
  for (unsigned i=0;i<4;i++) assert(read_cell(i)==cells[i]);
  munmap(page,code.len);
  release(a);
  free(l.arg_is_reg); free(l.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
}
static void adjacent_literal_bases(int shared) {
  uint64_t cells[] = {17, 81, 33, 54}, other[] = {11, 42, 22, 6};
  uint64_t literal=(uintptr_t)cells, second=shared ? literal : (uintptr_t)other;
  AirValue v[] = {IMM(literal),IMM(second),{.op=AIR_ARG},{.op=AIR_ARG,.imm=1},
    IMM(3),{.op=AIR_SHL,.a=2,.b=4},{.op=AIR_ADD,.a=0,.b=5},
    {.op=AIR_LOAD,.a=6,.aux=8},{.op=AIR_SHL,.a=3,.b=4},
    {.op=AIR_ADD,.a=1,.b=8},{.op=AIR_LOAD,.a=9,.aux=8},{.op=AIR_ADD,.a=7,.b=10}};
  AirBlock b = BLOCK(0,12,AIR_RET,11,0);
  uint8_t abi[]={0,0};
  AirFunction f={.v=v,.nv=ARRAY_SIZE(v),.block=&b,.nb=1,.argc=2,.param_f64=abi};
  AirAllocation a={0};
  X64Layout l={0};
  AirOffsets off={0};
  X64Stream code={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && x64_allocate(&f,&a,&l));
  assert(a.spill[6] == X64_SCALED_ADDRESS && a.spill[9] == X64_SCALED_ADDRESS);
  assert(x64_generate(&f,&a,&l,&off,&code));
  unsigned count=0;
  for (unsigned i=0;i+sizeof literal<=code.len;i++)
    count+=!memcmp(code.bytes+i,&literal,sizeof literal) ||
           (!shared && !memcmp(code.bytes+i,&second,sizeof second));
  assert(count == (shared ? 1u : 2u));
  void *page=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page != MAP_FAILED);
  memcpy(page,code.bytes,code.len);
  assert(!mprotect(page,code.len,PROT_READ|PROT_EXEC));
  uint64_t (*read_cells)(uint64_t,uint64_t)=page;
  for (unsigned i=0;i<4;i++) for (unsigned j=0;j<4;j++)
    assert(read_cells(i,j)==cells[i]+(shared ? cells[j] : other[j]));
  munmap(page,code.len);
  release(a);
  free(l.arg_is_reg); free(l.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
}
static void masked_frame_branch(int barrier) {
  AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},
    {.op=AIR_STORE,.a=1,.b=0,.aux=1},
    {.op=AIR_LOAD,.type=AIR_I64,.a=1,.aux=1|16},
    IMM(0),{.op=AIR_NOP},IMM(0xc0),
    {.op=AIR_AND,.type=AIR_I64,.a=3,.b=6},
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=7,.b=4,.aux=AIR_CC_EQ},IMM(17),IMM(99)};
  if (barrier) v[5]=(AirValue){.op=AIR_STORE,.a=1,.b=4,.aux=1};
  AirBlock b[]={BLOCK(0,9,AIR_JNZ,8,2),BLOCK(9,10,AIR_RET,9,0),
                BLOCK(10,11,AIR_RET,10,0)};
  uint8_t abi=0;
  AirFunction f={.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=ARRAY_SIZE(b),
                 .frame_size=8,.argc=1,.param_f64=&abi};
  AirAllocation a={0};
  X64Layout l={0};
  AirOffsets off={0};
  X64Stream code={0};
  assert(air_valid(&f) && air_optimize_target(&f,&a,0) && x64_allocate(&f,&a,&l));
  assert(a.spill[b[0].result]==AIR_MASKED_BRANCH_FUSED);
  assert((a.spill[3]==X64_MASK_BYTE_FRAME)==!barrier);
  assert(x64_generate(&f,&a,&l,&off,&code));
  void *page=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page != MAP_FAILED);
  memcpy(page,code.bytes,code.len);
  assert(!mprotect(page,code.len,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t)=page;
  for (unsigned j=0;j<256;j++) assert(fn(j)==((j&0xc0)?17u:99u));
  munmap(page,code.len);
  release(a);
  free(l.arg_is_reg); free(l.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
}
static void displaced_address(int64_t disp, int swapped, int store, int shared) {
  AirValue v[] = {{.op=AIR_ARG,.type=AIR_U64}, IMM((uint64_t)disp),
                  {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
                  {.op=AIR_ARG,.type=AIR_I64,.imm=1},
                  {.op=AIR_LOAD,.type=AIR_I64,.a=2,.aux=4|16},
                  {.op=AIR_NOP,.type=AIR_I64}};
  if (swapped) { v[2].a=1; v[2].b=0; }
  if (store) v[4]=(AirValue){.op=AIR_STORE,.a=2,.b=3,.aux=4};
  if (shared) v[5]=(AirValue){.op=AIR_COPY,.type=AIR_U64,.a=2};
  AirBlock b = BLOCK(0,6,AIR_RET,shared ? 5 : store ? 3 : 4,0);
  uint8_t abi[]={0,0};
  AirFunction f={.v=v,.nv=ARRAY_SIZE(v),.block=&b,.nb=1,.argc=2,.param_f64=abi};
  AirAllocation a={0};
  X64Layout l={0};
  AirOffsets off={0};
  X64Stream code={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && x64_allocate(&f,&a,&l));
  int fits=disp>=INT32_MIN && disp<=INT32_MAX;
  assert((a.spill[2]==X64_DISP_ADDRESS) == (fits && !shared));
  assert(x64_generate(&f,&a,&l,&off,&code));
  void *page=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page != MAP_FAILED);
  memcpy(page,code.bytes,code.len);
  assert(!mprotect(page,code.len,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t,uint64_t)=page;
  int32_t field=-42;
  uint64_t base=(uintptr_t)&field-(uint64_t)disp;
  uint64_t out=fn(base,17);
  assert(out==(shared ? (uint64_t)(uintptr_t)&field : store ? 17u : (uint64_t)-42));
  assert(field==(store ? 17 : -42));
  munmap(page,code.len);
  release(a);
  free(l.arg_is_reg); free(l.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
}
static void associated_displaced_address(int swapped) {
  /* (base + index) + 8 must fold like (base + 8) + index. */
  AirValue v[] = {{.op=AIR_ARG,.type=AIR_U64}, {.op=AIR_ARG,.type=AIR_U64,.imm=1},
                  {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1}, IMM(8),
                  {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=3},
                  {.op=AIR_LOAD,.type=AIR_I64,.a=4,.aux=8|16},
                  {.op=AIR_NOP,.type=AIR_I64}};
  if (swapped) { v[4].a=3; v[4].b=2; }
  AirBlock b = BLOCK(0,7,AIR_RET,5,0);
  uint8_t abi[]={0,0};
  AirFunction f={.v=v,.nv=ARRAY_SIZE(v),.block=&b,.nb=1,.argc=2,.param_f64=abi};
  AirAllocation a={0};
  X64Layout l={0};
  AirOffsets off={0};
  X64Stream code={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && x64_allocate(&f,&a,&l));
  assert(a.spill[4]==X64_STRUCT_ADDRESS);
  assert(x64_generate(&f,&a,&l,&off,&code));
  void *page=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page != MAP_FAILED);
  memcpy(page,code.bytes,code.len);
  assert(!mprotect(page,code.len,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t,uint64_t)=page;
  int64_t field=-42;
  assert(fn((uint64_t)(uintptr_t)&field-8,0)==(uint64_t)field);
  munmap(page,code.len);
  release(a);
  free(l.arg_is_reg); free(l.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
}

static void sub_displaced_address(int store) {
  /* base - 8 folds as [base-8]; the emitted form must match ADD base,-8. */
  AirValue v[] = {{.op=AIR_ARG,.type=AIR_U64}, IMM(8),
                  {.op=AIR_SUB,.type=AIR_U64,.a=0,.b=1},
                  {.op=AIR_ARG,.type=AIR_I64,.imm=1},
                  {.op=AIR_LOAD,.type=AIR_I64,.a=2,.aux=8|16},
                  {.op=AIR_NOP,.type=AIR_I64}};
  if (store) v[4]=(AirValue){.op=AIR_STORE,.a=2,.b=3,.aux=8};
  AirBlock b = BLOCK(0,6,AIR_RET,store ? 3 : 4,0);
  uint8_t abi[]={0,0};
  AirFunction f={.v=v,.nv=ARRAY_SIZE(v),.block=&b,.nb=1,.argc=2,.param_f64=abi};
  AirAllocation a={0};
  X64Layout l={0};
  AirOffsets off={0};
  X64Stream code={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && x64_allocate(&f,&a,&l));
  assert(a.spill[2]==X64_DISP_ADDRESS);
  assert(x64_generate(&f,&a,&l,&off,&code));
  void *page=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page != MAP_FAILED);
  memcpy(page,code.bytes,code.len);
  assert(!mprotect(page,code.len,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t,uint64_t)=page;
  int64_t field=-42;
  uint64_t out=fn((uint64_t)(uintptr_t)&field+8,17);
  assert(out==(store ? 17u : (uint64_t)field));
  assert(field==(store ? 17 : -42));
  munmap(page,code.len);
  release(a);
  free(l.arg_is_reg); free(l.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
}

static void indexed_address_plan(int keep_shift, int keep_address) {
  AirValue v[] = {
    {.op=AIR_ARG}, {.op=AIR_ARG,.imm=1}, IMM(2),
    {.op=AIR_SHL,.a=1,.b=2}, {.op=AIR_ADD,.a=0,.b=3},
    {.op=AIR_LOAD,.a=4,.aux=4}, {.op=AIR_ADD,.a=5,.b=5},
  };
  if (keep_shift) v[6].b=3;
  if (keep_address) v[6].b=4;
  AirBlock b = BLOCK(0,7,AIR_RET,6,0);
  uint8_t abi[2]={0};
  AirFunction f={.v=v,.nv=7,.block=&b,.nb=1,.argc=2,.param_f64=abi};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a));
  air_plan_native_operands(&f,&a,1);
  x64_plan_scaled_addresses(&f,&a);
  if (keep_address) {
    assert(a.last[4] && a.spill[4] == -1);
  } else {
    assert(!a.last[4]);
    assert(a.spill[4] == (keep_shift ? X64_INDEX_ADDRESS : X64_SCALED_ADDRESS));
    assert(!!a.last[3] == keep_shift && a.last[0] == 6);
    if (!keep_shift) assert(a.last[1] == 6);
  }
  release(a);
}

static void disp_scaled_address(int32_t disp, unsigned logscale, int store) {
  /* (base + disp) + (idx << logscale) without AIR_ADD_FIELD_HINT. */
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    IMM((uint64_t)(int64_t)disp),
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=2},
    IMM(logscale),
    {.op=AIR_SHL,.type=AIR_U64,.a=1,.b=4},
    {.op=AIR_ADD,.type=AIR_U64,.a=3,.b=5},
    IMM(0x5a),
    store ? (AirValue){.op=AIR_STORE,.type=AIR_U64,.a=6,.b=7,.aux=1}
          : (AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=6,.aux=1},
  };
  AirBlock b = BLOCK(0, 9, AIR_RET, store ? 7 : 8, 0);
  uint8_t abi[] = {0, 0};
  AirFunction f = {.v=v,.nv=ARRAY_SIZE(v),.block=&b,.nb=1,.argc=2,.param_f64=abi};
  AirAllocation a = {0};
  X64Layout l = {0};
  AirOffsets off = {0};
  X64Stream code = {0};
  assert(air_valid(&f) && air_optimize(&f, &a) && x64_allocate(&f, &a, &l));
  assert(a.spill[6] == X64_STRUCT_ADDRESS && !a.last[6] && !a.last[3] && !a.last[5]);
  assert(x64_generate(&f, &a, &l, &off, &code));
  void *page = mmap(NULL, code.len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, code.bytes, code.len);
  assert(!mprotect(page, code.len, PROT_READ | PROT_EXEC));
  uint64_t (*fn)(uint64_t, uint64_t) = page;
  uint8_t buf[512];
  for (int i = 0; i < 512; i++) buf[i] = (uint8_t)(i * 7 + 3);
  uint8_t *base = buf + 256;
  for (int idx = -12; idx <= 12; idx++) {
    uint8_t *p = base + disp + (ptrdiff_t)idx * (1 << logscale);
    *p = (uint8_t)(idx + 40);
    uint64_t out = fn((uint64_t)(uintptr_t)base, (uint64_t)(int64_t)idx);
    assert(out == (store ? 0x5au : (uint64_t)(uint8_t)(idx + 40)));
    assert(*p == (store ? 0x5a : (uint8_t)(idx + 40)));
  }
  munmap(page, code.len);
  release(a);
  free(l.arg_is_reg); free(l.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
}

static void imul_imm_coalesce_and_zero_test(void) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I64,.imm=0},
    {.op=AIR_ARG,.type=AIR_I64,.imm=1},
    IMM(48),
    {.op=AIR_MUL,.type=AIR_I64,.a=0,.b=2},
    {.op=AIR_ADD,.type=AIR_I64,.a=3,.b=1},
    IMM(0),
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=4,.b=5,.aux=AIR_CC_EQ},
    IMM(1),
    IMM(2),
  };
  AirBlock b[] = {
    BLOCK(0, 7, AIR_JNZ, 6, 2),
    BLOCK(7, 8, AIR_RET, 7, 0),
    BLOCK(8, 9, AIR_RET, 8, 0),
  };
  uint8_t abi[] = {0, 0};
  AirFunction f = {.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=3,.argc=2,.param_f64=abi};
  AirAllocation a = {0};
  X64Layout l = {0};
  AirOffsets off = {0};
  X64Stream code = {0};
  assert(air_valid(&f) && air_optimize(&f, &a) && x64_allocate(&f, &a, &l));
  assert(a.reg[3] >= 0 && a.reg[4] == a.reg[3]);
  assert(x64_generate(&f, &a, &l, &off, &code));
  void *page = mmap(NULL, code.len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, code.bytes, code.len);
  assert(!mprotect(page, code.len, PROT_READ | PROT_EXEC));
  int64_t (*fn)(int64_t, int64_t) = page;
  assert(fn(2, -96) == 2);
  assert(fn(2, -95) == 1);
  munmap(page, code.len);
  release(a);
  free(l.arg_is_reg); free(l.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
}
#endif

/* One load at the same address and width may absorb a new extension.
 * A later reload must not inherit the now-signed value from the cache.
 * Keeping both representations live must also inhibit producer mutation. */
static void extend_load_shape(int shared) {
  AirValue v[]={
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-4},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=4},
    {.op=AIR_SEXT,.type=AIR_U64,.a=1,.aux=4},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=4},
    {.op=AIR_SUB,.type=AIR_U64,.a=2,.b=shared?1:3}
  };
  AirBlock b[]={BLOCK(0,5,AIR_RET,4,0)};
  AirFunction f={.v=v,.nv=5,.block=b,.nb=1,.frame_size=16};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  if (shared) {
    assert(v[1].aux==4 && a.last[2]);
  } else {
    assert(v[1].aux==(4|16) && !a.last[2]);
    assert(v[3].op==AIR_LOAD && v[3].aux==4);
    assert(v[4].a==1 && v[4].b==3);
  }
  release(a);
}

/* Equality is invariant under a common translation in a fixed-size word.
 * Signed/unsigned ordering can change on wrap; reversed subtraction is
 * not the same translation. A narrowing compare must not discard high bits. */
static void equal_cancel_shape(AirType word, AirOp op, AirCc cc,
                               int swapped, int wider_input, int expect) {
  AirValue v[]={
    {.op=AIR_ARG,.type=wider_input?AIR_U64:word,.imm=0},
    {.op=AIR_ARG,.type=word,.imm=1}, {.op=AIR_ARG,.type=word,.imm=2},
    {.op=op,.type=word,.a=0,.b=2},
    {.op=op,.type=word,.a=swapped?2:1,.b=swapped?1:2},
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=3,.b=4,.aux=cc}
  };
  uint8_t abi[]={0,0,0};
  AirBlock b[]={BLOCK(0,6,AIR_RET,5,0)};
  AirFunction f={.v=v,.nv=6,.block=b,.nb=1,.argc=3,.param_f64=abi};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  assert(v[5].op==AIR_ICMP && v[5].aux==cc);
  assert(v[5].a==(expect?0u:3u) && v[5].b==(expect?1u:4u));
  release(a);
}

/* Equality cancels a matching pair of bijective unary wrappers (BNOT, NEG);
 * ordering must not, since they do not preserve order. */
static void equal_cancel_unary(AirType word, AirOp op, AirCc cc, int expect) {
  AirValue v[]={
    {.op=AIR_ARG,.type=word,.imm=0},
    {.op=AIR_ARG,.type=word,.imm=1},
    {.op=op,.type=word,.a=0},
    {.op=op,.type=word,.a=1},
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=2,.b=3,.aux=cc}
  };
  AirBlock b[]={BLOCK(0,5,AIR_RET,4,0)};
  AirFunction f={.v=v,.nv=5,.block=b,.nb=1,.argc=2};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  assert(v[4].op==AIR_ICMP && v[4].aux==cc);
  assert(v[4].a==(expect?0u:2u) && v[4].b==(expect?1u:3u));
  release(a);
}

static uint64_t f64_bits(double d) {
  uint64_t u = 0;
  memcpy(&u, &d, 8);
  return u;
}

static uint32_t f32_bits(float f) {
  uint32_t u = 0;
  memcpy(&u, &f, 4);
  return u;
}

static double bits_to_f64(uint64_t u) {
  double d = 0.0;
  memcpy(&d, &u, 8);
  return d;
}

static void fp_fold_unary_case(AirOp op, AirType dst_ty, AirType src_ty,
                               uint64_t in_bits, uint64_t expected_bits) {
  AirValue v[] = {
    {.op=AIR_IMM, .type=src_ty, .imm=in_bits},
    {.op=op, .type=dst_ty, .a=0},
  };
  AirBlock b[] = {BLOCK(0, 2, AIR_RET, 1, 0)};
  AirFunction f = {
    .v=v, .nv=2, .block=b, .nb=1,
    .ret_f64=(uint8_t)air_is_float_type(dst_ty),
  };
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a) && air_valid(&f));
  assert(v[1].op == AIR_IMM && v[1].type == dst_ty && v[1].imm == expected_bits);
  release(a);
}

static void fp_fdiv_pow2_shape(AirType ty, uint64_t divisor_bits, int expect_fold,
                               int shared_fdiv_only, int shared_mixed) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=ty, .imm=0},
    {.op=AIR_ARG, .type=ty, .imm=1},
    {.op=AIR_IMM, .type=ty, .imm=divisor_bits},
    {.op=AIR_FDIV, .type=ty, .a=0, .b=2},
    {.op=AIR_NOP},
    {.op=AIR_NOP},
  };
  unsigned nv = 4;
  unsigned res = 3;
  if (shared_fdiv_only) {
    v[4] = (AirValue){.op=AIR_FDIV, .type=ty, .a=1, .b=2};
    v[5] = (AirValue){.op=AIR_FADD, .type=ty, .a=3, .b=4};
    nv = 6;
    res = 5;
  } else if (shared_mixed) {
    v[4] = (AirValue){.op=AIR_FADD, .type=ty, .a=1, .b=2};
    v[5] = (AirValue){.op=AIR_FADD, .type=ty, .a=3, .b=4};
    nv = 6;
    res = 5;
  }
  uint8_t abi[2] = {1, 1};
  AirBlock b[] = {BLOCK(0, nv, AIR_RET, res, 0)};
  AirFunction f = {
    .v=v, .nv=nv, .block=b, .nb=1, .argc=2, .param_f64=abi, .ret_f64=1,
  };
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a) && air_valid(&f));
  if (expect_fold && !shared_mixed) {
    assert(v[3].op == AIR_FMUL);
    if (shared_fdiv_only) assert(v[4].op == AIR_FMUL);
  } else {
    assert(v[3].op == AIR_FDIV);
    assert(v[2].imm == divisor_bits);
    if (shared_fdiv_only) assert(v[4].op == AIR_FDIV);
  }
  release(a);
}

#if defined(__linux__) && defined(__x86_64__)
static void fp_f2i_sat_native_exec(AirTarget target, AirType src, unsigned use_avx) {
  typedef int64_t (*F32Fn)(float);
  typedef int64_t (*F64Fn)(double);
  typedef int64_t (__attribute__((ms_abi)) *WinF32Fn)(float);
  typedef int64_t (__attribute__((ms_abi)) *WinF64Fn)(double);
  static const struct { uint64_t bits; int64_t expected; } cases[2][15] = {
    {
      {0x0000000000000000, 0}, {0x8000000000000000, 0}, /* signed zeros */
      {0x0000000000000001, 0}, {0x800fffffffffffff, 0}, /* subnormals */
      {0x0010000000000000, 0},                          /* smallest normal */
      {0x3fefffffffffffff, 0}, {0xc009000000000000, -3},
      {0x43dfffffffffffff, INT64_MAX - 1023},
      {0xc3dfffffffffffff, INT64_MIN + 1024},
      {0x43e0000000000000, INT64_MAX}, {0xc3e0000000000000, INT64_MIN},
      {0x7ff0000000000000, INT64_MAX}, {0xfff0000000000000, INT64_MIN},
      {0x7ff8000000001234, 0}, {0x7ff0000000000001, 0},
    },
    {
      {0x00000000, 0}, {0x80000000, 0},
      {0x00000001, 0}, {0x807fffff, 0},
      {0x00800000, 0},
      {0x3f7fffff, 0}, {0xc0480000, -3},
      {0x5effffff, INT64_MAX - (INT64_C(1) << 39) + 1},
      {0xdeffffff, INT64_MIN + (INT64_C(1) << 39)},
      {0x5f000000, INT64_MAX}, {0xdf000000, INT64_MIN},
      {0x7f800000, INT64_MAX}, {0xff800000, INT64_MIN},
      {0x7fc01234, 0}, {0x7f800001, 0},
    },
  };
  AirValue v[] = {{.op=AIR_ARG, .type=src, .imm=0},
                  {.op=AIR_F2I, .type=AIR_I64, .a=0}};
  AirBlock b[] = {BLOCK(0, 2, AIR_RET, 1, 0)};
  uint8_t abi[] = {1};
  AirFunction f = {.v=v, .nv=2, .block=b, .nb=1, .argc=1,
                   .param_f64=abi, .use_avx=use_avx};
  AirMachineCode code = {0};
  assert(air_compile_copy(target, &f, &code));
  void *buf = mmap(NULL, code.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(buf != MAP_FAILED);
  memcpy(buf, code.bytes, code.size);
  assert(!mprotect(buf, code.size, PROT_READ|PROT_EXEC));
  unsigned single = src == AIR_F32;
  for (size_t i = 0; i < ARRAY_SIZE(cases[0]); ++i) {
    int64_t got;
    if (single) {
      uint32_t bits = (uint32_t)cases[single][i].bits;
      float value;
      memcpy(&value, &bits, sizeof value);
      got = target == AIR_TARGET_X64_WIN64 ? ((WinF32Fn)buf)(value) : ((F32Fn)buf)(value);
    } else {
      double value = bits_to_f64(cases[single][i].bits);
      got = target == AIR_TARGET_X64_WIN64 ? ((WinF64Fn)buf)(value) : ((F64Fn)buf)(value);
    }
    assert(got == cases[single][i].expected);
  }
  assert(!munmap(buf, code.size));
  air_machine_code_dispose(&code);
}

static void fp_fdiv_pow2_native_exec(uint64_t divisor_bits) {
  typedef double (*F64DivFn)(double);
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_F64, .imm=0},
    {.op=AIR_IMM, .type=AIR_F64, .imm=divisor_bits},
    {.op=AIR_FDIV, .type=AIR_F64, .a=0, .b=1},
  };
  uint8_t abi[1] = {1};
  AirBlock b[] = {BLOCK(0, 3, AIR_RET, 2, 0)};
  AirFunction f = {.v=v, .nv=3, .block=b, .nb=1, .argc=1, .param_f64=abi, .ret_f64=1};
  AirOffsets off = {0};
  X64Layout layout = {0};
  X64Stream code = {0};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a) && air_valid(&f));
  assert(v[2].op == AIR_FMUL);
  assert(x64_allocate(&f, &a, &layout) && x64_generate(&f, &a, &layout, &off, &code));
  void *buf = mmap(NULL, code.len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(buf != MAP_FAILED);
  memcpy(buf, code.bytes, code.len);
  assert(!mprotect(buf, code.len, PROT_READ|PROT_EXEC));
  F64DivFn fn = (F64DivFn)buf;

  volatile double d = bits_to_f64(divisor_bits);
  const uint64_t inputs[] = {
    f64_bits(0.0),
    f64_bits(-0.0),
    f64_bits(1.0),
    f64_bits(-3.25),
    f64_bits(4294967295.0),
    f64_bits(DBL_MIN),                 /* 2^-1022 smallest normal */
    f64_bits(-DBL_MIN),
    f64_bits(DBL_TRUE_MIN),            /* 2^-1074 smallest subnormal */
    f64_bits(-DBL_TRUE_MIN),
    UINT64_C(0x000fffffffffffff),      /* largest positive subnormal */
    UINT64_C(0x800fffffffffffff),      /* largest negative subnormal */
    f64_bits(DBL_MAX),
    f64_bits(-DBL_MAX),
    UINT64_C(0x7ff0000000000000),      /* +inf */
    UINT64_C(0xfff0000000000000),      /* -inf */
    UINT64_C(0x7ff8000000001234),      /* qNaN with payload */
    UINT64_C(0xfff8000000005678),      /* negative qNaN with payload */
  };
  for (size_t i = 0; i < ARRAY_SIZE(inputs); i++) {
    volatile double x = bits_to_f64(inputs[i]);
    double got = fn(x);
    double ref = x / d;
    assert(f64_bits(got) == f64_bits(ref));
  }
  assert(!munmap(buf, code.len));
  release(a);
  free(a.var_reg); free(a.var_slot);
  free(layout.arg_is_reg); free(layout.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
}
#endif

static void fp_constant_folding_and_pow2_recip(void) {
  /* Integer <-> float conversions. */
  fp_fold_unary_case(AIR_I2F, AIR_F64, AIR_I64, (uint64_t)-42, f64_bits(-42.0));
  fp_fold_unary_case(AIR_I2F, AIR_F64, AIR_I32, (uint64_t)(uint32_t)-42, f64_bits(-42.0));
  fp_fold_unary_case(AIR_I2F, AIR_F64, AIR_I64, UINT64_C(4294967296), f64_bits(4294967296.0));
  fp_fold_unary_case(AIR_I2F, AIR_F32, AIR_I64, (uint64_t)-17, f32_bits(-17.0f));
  fp_fold_unary_case(AIR_U2F, AIR_F64, AIR_U64, UINT64_C(4294967296), f64_bits(4294967296.0));
  fp_fold_unary_case(AIR_U2F, AIR_F64, AIR_U32, UINT64_C(0xffffffff), f64_bits(4294967295.0));
  fp_fold_unary_case(AIR_U2F, AIR_F32, AIR_U32, UINT64_C(0x80000000), f32_bits(2147483648.0f));

  /* Float -> integer conversions including saturation & NaN -> 0. */
  fp_fold_unary_case(AIR_F2I, AIR_I64, AIR_F64, f64_bits(-123.75), (uint64_t)(int64_t)-123);
  fp_fold_unary_case(AIR_F2I, AIR_I64, AIR_F64, UINT64_C(0x7ff8000000000000), 0);
  fp_fold_unary_case(AIR_F2I, AIR_I64, AIR_F64, f64_bits(1e30), (uint64_t)INT64_MAX);
  fp_fold_unary_case(AIR_F2I, AIR_I64, AIR_F64, f64_bits(-1e30), (uint64_t)INT64_MIN);
  fp_fold_unary_case(AIR_F2U, AIR_U64, AIR_F64, f64_bits(-5.0), 0);
  fp_fold_unary_case(AIR_F2U, AIR_U64, AIR_F64, f64_bits(1e30), UINT64_MAX);
  fp_fold_unary_case(AIR_F2U, AIR_U64, AIR_F32, f32_bits(65535.9f), 65535);

  /* Bitcasts (verify F32 ignores upper 32 bits) and FCONVERT / FABS / FNEG. */
  fp_fold_unary_case(AIR_BITCAST_I2F, AIR_F64, AIR_I64,
                     UINT64_C(0x400921fb54442d18), UINT64_C(0x400921fb54442d18));
  fp_fold_unary_case(AIR_BITCAST_I2F, AIR_F32, AIR_I64,
                     UINT64_C(0xdeadbeef3f800000), UINT64_C(0x3f800000));
  fp_fold_unary_case(AIR_BITCAST_F2I, AIR_I64, AIR_F64,
                     UINT64_C(0x8000000000000000), UINT64_C(0x8000000000000000));
  fp_fold_unary_case(AIR_FABS, AIR_F64, AIR_F64,
                     f64_bits(-0.0), f64_bits(0.0));
  fp_fold_unary_case(AIR_FNEG, AIR_F32, AIR_F32,
                     f32_bits(1.5f), f32_bits(-1.5f));
  fp_fold_unary_case(AIR_FCONVERT, AIR_F64, AIR_F32,
                     f32_bits(-0.25f), f64_bits(-0.25));

  /* Exact IEEE-754 power-of-2 FDIV -> FMUL folding and boundaries. */
  static const uint64_t f64_valid_pow2[] = {
    UINT64_C(0x0010000000000000), /* +2^-1022 */
    UINT64_C(0x8010000000000000), /* -2^-1022 */
    UINT64_C(0x3df0000000000000), /* +2^-32 */
    UINT64_C(0xbfe0000000000000), /* -0.5 */
    UINT64_C(0x3ff0000000000000), /* +1.0 */
    UINT64_C(0xbff0000000000000), /* -1.0 */
    UINT64_C(0x41f0000000000000), /* +2^32 (4294967296.0) */
    UINT64_C(0xc1f0000000000000), /* -2^32 */
    UINT64_C(0x7fd0000000000000), /* +2^1022 (recip = 2^-1022 normal) */
    UINT64_C(0xffd0000000000000), /* -2^1022 */
  };
  for (size_t i = 0; i < ARRAY_SIZE(f64_valid_pow2); i++) {
    fp_fdiv_pow2_shape(AIR_F64, f64_valid_pow2[i], 1, 0, 0);
    fp_fdiv_pow2_shape(AIR_F64, f64_valid_pow2[i], 1, 1, 0);
    fp_fdiv_pow2_shape(AIR_F64, f64_valid_pow2[i], 1, 0, 1);
  }
  static const uint64_t f64_invalid_pow2[] = {
    UINT64_C(0x0000000000000000), /* +0.0 */
    UINT64_C(0x8000000000000000), /* -0.0 */
    UINT64_C(0x0008000000000000), /* +2^-1023 (subnormal) */
    UINT64_C(0x0000000000000001), /* +2^-1074 (subnormal) */
    UINT64_C(0x7fe0000000000000), /* +2^1023 (recip = subnormal -> NOT folded!) */
    UINT64_C(0xffe0000000000000), /* -2^1023 */
    UINT64_C(0x7ff0000000000000), /* +inf */
    UINT64_C(0x7ff8000000000000), /* qNaN */
    UINT64_C(0x4008000000000000), /* 3.0 (non-pow2) */
  };
  for (size_t i = 0; i < ARRAY_SIZE(f64_invalid_pow2); i++)
    fp_fdiv_pow2_shape(AIR_F64, f64_invalid_pow2[i], 0, 0, 0);

  static const uint64_t f32_valid_pow2[] = {
    UINT64_C(0x00800000), /* +2^-126 */
    UINT64_C(0xbf800000), /* -1.0f */
    UINT64_C(0x4f800000), /* +2^32 */
    UINT64_C(0xfe800000), /* -2^126 */
  };
  for (size_t i = 0; i < ARRAY_SIZE(f32_valid_pow2); i++)
    fp_fdiv_pow2_shape(AIR_F32, f32_valid_pow2[i], 1, 0, 0);
  static const uint64_t f32_invalid_pow2[] = {
    UINT64_C(0x00400000), /* +2^-127 subnormal */
    UINT64_C(0x7f000000), /* +2^127 (recip = subnormal -> NOT folded!) */
    UINT64_C(0x40400000), /* 3.0f */
    UINT64_C(0x7f800000), /* +inf */
  };
  for (size_t i = 0; i < ARRAY_SIZE(f32_invalid_pow2); i++)
    fp_fdiv_pow2_shape(AIR_F32, f32_invalid_pow2[i], 0, 0, 0);

#if defined(__linux__) && defined(__x86_64__)
  for (size_t i = 0; i < ARRAY_SIZE(f64_valid_pow2); i++)
    fp_fdiv_pow2_native_exec(f64_valid_pow2[i]);
#endif
}

#if defined(__linux__) && defined(__x86_64__)
static double sysv_clobber_xmm_helper(double x) {
  /* Clobber all SysV caller-saved XMMs (xmm0..xmm15) before returning x + 0.5. */
  double res = x + 0.5;
  __asm__ volatile(
    "pxor %%xmm1, %%xmm1\n\t" "pxor %%xmm2, %%xmm2\n\t"
    "pxor %%xmm3, %%xmm3\n\t" "pxor %%xmm4, %%xmm4\n\t"
    "pxor %%xmm5, %%xmm5\n\t" "pxor %%xmm6, %%xmm6\n\t"
    "pxor %%xmm7, %%xmm7\n\t" "pxor %%xmm8, %%xmm8\n\t"
    "pxor %%xmm9, %%xmm9\n\t" "pxor %%xmm10, %%xmm10\n\t"
    "pxor %%xmm11, %%xmm11\n\t" "pxor %%xmm12, %%xmm12\n\t"
    "pxor %%xmm13, %%xmm13\n\t" "pxor %%xmm14, %%xmm14\n\t"
    "pxor %%xmm15, %%xmm15\n\t"
    : "+x"(res)
    :
    : "xmm1","xmm2","xmm3","xmm4","xmm5","xmm6","xmm7",
      "xmm8","xmm9","xmm10","xmm11","xmm12","xmm13","xmm14","xmm15");
  return res;
}

static double __attribute__((ms_abi)) win64_clobber_volatile_xmm(double x) {
  /* Clobber Win64 volatile XMMs (xmm0..xmm5) while respecting callee-saved xmm6..15. */
  double res = x + 0.25;
  __asm__ volatile(
    "pxor %%xmm1, %%xmm1\n\t" "pxor %%xmm2, %%xmm2\n\t"
    "pxor %%xmm3, %%xmm3\n\t" "pxor %%xmm4, %%xmm4\n\t"
    "pxor %%xmm5, %%xmm5\n\t"
    : "+x"(res)
    :
    : "xmm1","xmm2","xmm3","xmm4","xmm5");
  return res;
}

static void x64_f64_var_promotion(void) {
  /* 1. Call-free SysV F64 loop accumulator: promotes both F64 AirVars to XMM regs. */
  {
    uint8_t pf[2] = {0, 1};
    AirVar vars[3] = {
      {.type = AIR_I64, .uses = 4},
      {.type = AIR_F64, .uses = 4},
      {.type = AIR_F64, .uses = 4},
    };
    AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0},
      {.op = AIR_IMM, .type = AIR_F64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_F64, .a = 2, .imm = 1},
      {.op = AIR_ARG, .type = AIR_F64, .imm = 1},
      {.op = AIR_VSET, .type = AIR_F64, .a = 4, .imm = 2},
      /* B1: header */
      {.op = AIR_VGET, .type = AIR_I64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
      {.op = AIR_ICMP, .type = AIR_BOOL, .a = 6, .b = 7, .aux = AIR_CC_SLE},
      /* B2: body */
      {.op = AIR_VGET, .type = AIR_F64, .imm = 1},
      {.op = AIR_VGET, .type = AIR_F64, .imm = 2},
      {.op = AIR_FADD, .type = AIR_F64, .a = 9, .b = 10},
      {.op = AIR_VSET, .type = AIR_F64, .a = 11, .imm = 1},
      {.op = AIR_VGET, .type = AIR_I64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 1},
      {.op = AIR_SUB, .type = AIR_I64, .a = 13, .b = 14},
      {.op = AIR_VSET, .type = AIR_I64, .a = 15, .imm = 0},
      /* B3: ret */
      {.op = AIR_VGET, .type = AIR_F64, .imm = 1},
    };
    AirBlock b[] = {
      BLOCK(0, 6, AIR_NEXT, 0, 0),
      BLOCK(6, 9, AIR_JNZ, 8, 3),
      BLOCK(9, 17, AIR_JMP, 0, 1),
      BLOCK(17, 18, AIR_RET, 17, 0),
    };
    AirFunction f = {
      .v = v, .nv = ARRAY_SIZE(v), .block = b, .nb = ARRAY_SIZE(b),
      .vars = vars, .nvars = 3, .param_f64 = pf, .argc = 2, .ret_f64 = 1,
    };
    assert(air_valid(&f));
    AirAllocation a = {0};
    X64Layout L = {0};
    X64Stream s = {0};
    AirOffsets off = {0};
    assert(air_optimize(&f, &a));
    assert(x64_allocate(&f, &a, &L));
    assert(a.var_reg[1] >= 4 && a.var_reg[1] <= 13);
    assert(a.var_reg[2] >= 4 && a.var_reg[2] <= 13);
    assert(a.var_reg[1] != a.var_reg[2]);
    assert(a.var_slots == 0);
    assert(x64_generate_mode(&f, &a, &L, &off, &s, 0) && !s.failed);

    void *mem = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED);
    memcpy(mem, s.bytes, s.len);
    assert(mprotect(mem, 4096, PROT_READ | PROT_EXEC) == 0);
    double (*fn)(int64_t, double) = (double (*)(int64_t, double))mem;
    assert(fn(0, 0.25) == 0.0);
    assert(fn(1000, 0.25) == 250.0);
    assert(fn(4096, 1.5) == 6144.0);
    assert(munmap(mem, 4096) == 0);

    /* Guard checks: has_setjmp, x64_no_sse, and nasms must suppress XMM promotion. */
    free(L.arg_is_reg); free(L.arg_loc);
    AirFunction fg = f;
    fg.has_setjmp = 1;
    assert(x64_allocate(&fg, &a, &L));
    assert(a.var_reg[1] == -1 && a.var_reg[2] == -1);
    free(L.arg_is_reg); free(L.arg_loc);
    fg = f; fg.x64_no_sse = 1;
    assert(x64_allocate(&fg, &a, &L));
    assert(a.var_reg[1] == -1 && a.var_reg[2] == -1);
    free(L.arg_is_reg); free(L.arg_loc);
    AirRawAsm dummy_asm = {0};
    fg = f; fg.asms = &dummy_asm; fg.nasms = 1;
    assert(x64_allocate(&fg, &a, &L));
    assert(a.var_reg[1] == -1 && a.var_reg[2] == -1);

    free(s.bytes); free(a.last); free(a.reg); free(a.spill);
    free(a.var_reg); free(a.var_slot);
    free(L.arg_is_reg); free(L.arg_loc);
    free(off.value); free(off.end); free(off.block);
    free(off.blob_refs); free(off.laddr_refs);
  }

  /* 2. Incoming FP arg reservation: with 6 FP args (xmm0..xmm5), promoted F64
   * AirVar must skip xmm0..xmm5 and pick xmm6..xmm13. */
  {
    uint8_t pf[6] = {1, 1, 1, 1, 1, 1};
    AirVar vars[1] = {{.type = AIR_F64, .uses = 4}};
    AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_F64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_F64, .imm = 4},
      {.op = AIR_ARG, .type = AIR_F64, .imm = 5},
      {.op = AIR_FADD, .type = AIR_F64, .a = 0, .b = 1},
      {.op = AIR_FADD, .type = AIR_F64, .a = 3, .b = 2},
      {.op = AIR_VSET, .type = AIR_F64, .a = 4, .imm = 0},
      {.op = AIR_VGET, .type = AIR_F64, .imm = 0},
    };
    AirBlock b[] = {
      BLOCK(0, 6, AIR_NEXT, 0, 0),
      BLOCK(6, 7, AIR_RET, 6, 0),
    };
    AirFunction f = {
      .v = v, .nv = ARRAY_SIZE(v), .block = b, .nb = ARRAY_SIZE(b),
      .vars = vars, .nvars = 1, .param_f64 = pf, .argc = 6, .ret_f64 = 1,
    };
    AirAllocation a = {0};
    X64Layout L = {0};
    assert(air_optimize(&f, &a));
    assert(x64_allocate(&f, &a, &L));
    assert(a.var_reg[0] >= 6 && a.var_reg[0] <= 13);
    free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
    free(L.arg_is_reg); free(L.arg_loc);
  }

  /* 3. Call-crossing SysV vs Win64 F64 loop accumulator:
   * - SysV must NOT promote F64 AirVar across calls (var_reg == -1), surviving
   *   a callee that clobbers all XMM0..XMM15.
   * - Win64 DOES promote F64 AirVar to callee-saved XMM6..XMM15 (emitting 16B
   *   movdqu save/restore in prologue/epilogue) and executes live under ms_abi! */
  {
    uint8_t pf[2] = {0, 1};
    AirVar vars[3] = {
      {.type = AIR_I64, .uses = 4},
      {.type = AIR_F64, .uses = 6},
      {.type = AIR_F64, .uses = 4},
    };
    AirCall calls[1] = {{.arg_start = 0, .nargs = 1, .ret_f64 = 1}};
    AirCallArg cargs[1] = {{.val = 10, .is_f64 = 1}};
    AirValue v[] = {
      /* B0 */
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0},
      {.op = AIR_IMM, .type = AIR_F64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_F64, .a = 2, .imm = 1},
      {.op = AIR_ARG, .type = AIR_F64, .imm = 1},
      {.op = AIR_VSET, .type = AIR_F64, .a = 4, .imm = 2},
      /* B1: header */
      {.op = AIR_VGET, .type = AIR_I64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
      {.op = AIR_ICMP, .type = AIR_BOOL, .a = 6, .b = 7, .aux = AIR_CC_SLE},
      /* B2: body: acc += helper(step); n -= 1; */
      {.op = AIR_VGET, .type = AIR_F64, .imm = 1},          /* 9: acc */
      {.op = AIR_VGET, .type = AIR_F64, .imm = 2},          /* 10: step */
      {.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(uintptr_t)&sysv_clobber_xmm_helper}, /* 11 */
      {.op = AIR_CALL, .type = AIR_F64, .a = 11, .aux = 0}, /* 12: helper(step) */
      {.op = AIR_FADD, .type = AIR_F64, .a = 9, .b = 12},   /* 13: acc + helper(step) */
      {.op = AIR_VSET, .type = AIR_F64, .a = 13, .imm = 1}, /* 14 */
      {.op = AIR_VGET, .type = AIR_I64, .imm = 0},          /* 15 */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 1},           /* 16 */
      {.op = AIR_SUB, .type = AIR_I64, .a = 15, .b = 16},   /* 17 */
      {.op = AIR_VSET, .type = AIR_I64, .a = 17, .imm = 0}, /* 18 */
      /* B3: ret */
      {.op = AIR_VGET, .type = AIR_F64, .imm = 1},          /* 19 */
    };
    AirBlock b[] = {
      BLOCK(0, 6, AIR_NEXT, 0, 0),
      BLOCK(6, 9, AIR_JNZ, 8, 3),
      BLOCK(9, 19, AIR_JMP, 0, 1),
      BLOCK(19, 20, AIR_RET, 19, 0),
    };
    AirFunction f = {
      .v = v, .nv = ARRAY_SIZE(v), .block = b, .nb = ARRAY_SIZE(b),
      .vars = vars, .nvars = 3, .calls = calls, .ncalls = 1,
      .call_args = cargs, .ncall_args = 1, .param_f64 = pf, .argc = 2, .ret_f64 = 1,
    };
    assert(air_valid(&f));

    /* SysV check: var_reg[1] and var_reg[2] MUST stay on stack across calls. */
    AirAllocation a = {0};
    X64Layout L = {0};
    assert(air_optimize(&f, &a));
    assert(x64_allocate(&f, &a, &L));
    assert(a.var_reg[1] == -1 && a.var_reg[2] == -1 && a.var_slots >= 2);
    free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
    free(L.arg_is_reg); free(L.arg_loc);

    AirMachineCode mc_sysv = {0};
    assert(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &mc_sysv));
    void *m_sysv = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(m_sysv != MAP_FAILED);
    memcpy(m_sysv, mc_sysv.bytes, mc_sysv.size);
    assert(mprotect(m_sysv, 4096, PROT_READ | PROT_EXEC) == 0);
    double (*fn_sysv)(int64_t, double) = (double (*)(int64_t, double))m_sysv;
    assert(fn_sysv(100, 1.0) == 150.0); /* 100 * (1.0 + 0.5) */
    assert(munmap(m_sysv, 4096) == 0);
    air_machine_code_dispose(&mc_sysv);

    /* Win64 cross-target check: uses ms_abi callee, promotes F64 AirVars to xmm6..15,
     * emits 16B movdqu save (f3 0f 7f) and restore (f3 0f 6f), and runs live! */
    v[11].imm = (uint64_t)(uintptr_t)&win64_clobber_volatile_xmm;
    AirMachineCode mc_win = {0};
    assert(air_compile_copy(AIR_TARGET_X64_WIN64, &f, &mc_win));
    int found_save = 0, found_restore = 0;
    for (size_t i = 0; i + 3 <= mc_win.size; i++) {
      if (mc_win.bytes[i] == 0xf3 && mc_win.bytes[i + 1] == 0x0f && mc_win.bytes[i + 2] == 0x7f)
        found_save = 1;
      if (mc_win.bytes[i] == 0xf3 && mc_win.bytes[i + 1] == 0x0f && mc_win.bytes[i + 2] == 0x6f)
        found_restore = 1;
    }
    assert(found_save && found_restore);

    void *m_win = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(m_win != MAP_FAILED);
    memcpy(m_win, mc_win.bytes, mc_win.size);
    assert(mprotect(m_win, 4096, PROT_READ | PROT_EXEC) == 0);
    double (__attribute__((ms_abi)) *volatile fn_win)(int64_t, double) =
        (double (__attribute__((ms_abi)) *)(int64_t, double))m_win;
    assert(fn_win(100, 1.0) == 125.0); /* 100 * (1.0 + 0.25) */
    assert(fn_win(0, 3.0) == 0.0);
    assert(munmap(m_win, 4096) == 0);
    air_machine_code_dispose(&mc_win);
  }
}
#endif

static void store_unwrap_extension(void) {
  AirValue v[] = {
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},
    {.op=AIR_ARG,.type=AIR_I64,.imm=0},
    {.op=AIR_SEXT,.type=AIR_I64,.a=1,.aux=4},
    {.op=AIR_STORE,.type=AIR_I64,.a=0,.b=2,.aux=4},
    {.op=AIR_SEXT,.type=AIR_I64,.a=1,.aux=2},
    {.op=AIR_STORE,.type=AIR_I64,.a=0,.b=4,.aux=4},
  };
  AirBlock b = BLOCK(0, 6, AIR_RET, 1, 0);
  uint8_t abi[] = {0};
  AirFunction f = {.v=v,.nv=6,.block=&b,.nb=1,.argc=1,.param_f64=abi,.frame_size=16};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a) && air_valid(&f));
  assert(v[3].b == 1 && !a.last[2]);
  assert(v[5].b == 4 && a.last[4]);
  release(a);
}

/* A mask may discard upper bits without changing a narrow store. The
 * destination width, volatility and unrelated users must remain intact. */
static void store_unwrap_mask(unsigned sw, AirOp op, int flipped, int partial, int shared, int vol) {
  uint64_t low = (UINT64_C(1) << (sw * 8u)) - 1;
  uint64_t mask = ((op == AIR_AND ? low : 0) ^ (partial ? 1u : 0u)) | (UINT64_C(1) << (sw * 8u));
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=mask},
    {.op=op,.type=AIR_U64,.a=flipped?2:1,.b=flipped?1:2},
    {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=3,.aux=sw | (vol ? AIR_MEM_VOLATILE : 0)},
  };
  AirBlock b = BLOCK(0, 5, AIR_RET, shared?3:1, 0);
  uint8_t abi[] = {0,0};
  AirFunction f = {.v=v,.nv=5,.block=&b,.nb=1,.argc=2,.param_f64=abi};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a) && air_valid(&f));
  assert(v[4].op == AIR_STORE && v[4].aux == (sw | (vol ? AIR_MEM_VOLATILE : 0)));
  assert(v[4].b == ((partial || shared)?3u:1u));
  assert(!!a.last[3] == !!(partial || shared));
#if defined(__linux__) && defined(__x86_64__)
  X64Layout l={0};
  AirOffsets off={0};
  X64Stream code={0};
  assert(x64_allocate(&f,&a,&l) && x64_generate(&f,&a,&l,&off,&code));
  void *page=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page != MAP_FAILED);
  memcpy(page,code.bytes,code.len);
  assert(!mprotect(page,code.len,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t,uint64_t)=page;
  uint64_t x=UINT64_C(0xb6fca921b8c2);
  for(unsigned i=0;i<256;i++) {
    x=x*UINT64_C(6364136223846793005)+1;
    uint64_t dst=UINT64_MAX, expect=op==AIR_AND ? x&mask : op==AIR_OR ? x|mask : x^mask;
    assert(fn((uintptr_t)&dst,x)==(shared?expect:x));
    assert(dst==((UINT64_MAX & ~low) | (expect & low)));
  }
  munmap(page,code.len);
  free(l.arg_is_reg); free(l.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
#endif
  release(a);
}

static void redundant_ext_bits_and_var(void) {
  /* XOR(u32, u8) and SHR(u32, 8) already have upper 32 bits zero. */
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=4},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=1},
    {.op=AIR_XOR,.type=AIR_U64,.a=1,.b=2},
    {.op=AIR_ZEXT,.type=AIR_U64,.a=3,.aux=4},
    IMM(8),
    {.op=AIR_SHR,.type=AIR_U64,.a=1,.b=5},
    {.op=AIR_ZEXT,.type=AIR_U64,.a=6,.aux=4},
    {.op=AIR_ADD,.type=AIR_U64,.a=4,.b=7},
  };
  AirBlock b = BLOCK(0, 9, AIR_RET, 8, 0);
  uint8_t abi[] = {0};
  AirFunction f = {.v=v,.nv=9,.block=&b,.nb=1,.argc=1,.param_f64=abi};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a) && air_valid(&f));
  assert(!a.last[4] && !a.last[7] && v[8].a == 3 && v[8].b == 6);
  release(a);

  /* Cross-block AirVar initialized with ZEXT(4) preserves zero upper 32 bits
   * when all writes are 32-bit zero-extended, but mixed writes stay guarded. */
  AirValue cv[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_ZEXT,.type=AIR_U64,.a=0,.aux=4},
    {.op=AIR_VSET,.type=AIR_U64,.a=1,.imm=0},
    {.op=AIR_VSET,.type=AIR_U64,.a=0,.imm=1},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_ZEXT,.type=AIR_U64,.a=4,.aux=4},
    {.op=AIR_VGET,.type=AIR_U64,.imm=1},
    {.op=AIR_ZEXT,.type=AIR_U64,.a=6,.aux=4},
    {.op=AIR_ADD,.type=AIR_U64,.a=5,.b=7},
  };
  AirBlock cb[] = {BLOCK(0, 4, AIR_JMP, 0, 1), BLOCK(4, 9, AIR_RET, 8, 0)};
  AirVar vars[2] = {{.type=AIR_U64}, {.type=AIR_U64}};
  AirFunction cf = {.v=cv,.nv=9,.block=cb,.nb=2,.vars=vars,.nvars=2,.argc=1,.param_f64=abi};
  AirAllocation ca = {0};
  assert(air_valid(&cf) && air_optimize(&cf, &ca) && air_valid(&cf));
  assert(!ca.last[5] && ca.last[7] && cv[8].a == 4 && cv[8].b == 7);
  release(ca);
}

/* One block through the production local optimizer. */
static AirAllocation local_run(AirValue *v, unsigned nv, AirBlock *b) {
  AirFunction f = {.v=v, .nv=nv, .block=b, .nb=1, .argc=2};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a) && air_valid(&f));
  return a;
}

/* Positive shape and near miss for every generated block-local rule that
 * previously had no include site. */
static void local_generated_folds(void) {
  { /* NEG(NEG(x)) is x; a mixed pair does not cancel. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},
                  {.op=AIR_NEG,.type=AIR_U64,.a=0},
                  {.op=AIR_NEG,.type=AIR_U64,.a=1}};
    AirBlock b[]={BLOCK(0,3,AIR_RET,2,0)};
    AirAllocation a=local_run(v,3,b);
    assert(b[0].result==0 && !a.last[1] && !a.last[2]);
    release(a);
  }
  { AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},
                  {.op=AIR_BNOT,.type=AIR_U64,.a=0},
                  {.op=AIR_NEG,.type=AIR_U64,.a=1}};
    AirBlock b[]={BLOCK(0,3,AIR_RET,2,0)};
    AirAllocation a=local_run(v,3,b);
    assert(b[0].result==2 && a.last[2]);
    release(a);
  }
  { /* ZEXT_4(ZEXT_1(x)) keeps only the inner extension. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},
                  {.op=AIR_ZEXT,.type=AIR_U64,.a=0,.aux=1},
                  {.op=AIR_ZEXT,.type=AIR_U64,.a=1,.aux=4}};
    AirBlock b[]={BLOCK(0,3,AIR_RET,2,0)};
    AirAllocation a=local_run(v,3,b);
    assert(b[0].result==1);
    release(a);
  }
  { /* The truncating direction keeps the outer op but reads the source. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},
                  {.op=AIR_SEXT,.type=AIR_U64,.a=0,.aux=4},
                  {.op=AIR_SEXT,.type=AIR_U64,.a=1,.aux=1}};
    AirBlock b[]={BLOCK(0,3,AIR_RET,2,0)};
    AirAllocation a=local_run(v,3,b);
    assert(b[0].result==2 && v[2].op==AIR_SEXT && v[2].a==0 && v[2].aux==1);
    release(a);
  }
  { /* (x << 3) << 5 combines to one shift by 8. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},IMM(3),
                  {.op=AIR_SHL,.type=AIR_U64,.a=0,.b=1},
                  IMM(5),{.op=AIR_SHL,.type=AIR_U64,.a=2,.b=3}};
    AirBlock b[]={BLOCK(0,5,AIR_RET,4,0)};
    AirAllocation a=local_run(v,5,b);
    assert(v[4].op==AIR_SHL && v[4].a==0 && v[4].b==2 && v[2].op==AIR_IMM && v[2].imm==8);
    release(a);
  }
  { /* Overshift sum is outside the generated proof and keeps the old
     fallback: a logical left shift by the full width is zero. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},IMM(40),
                  {.op=AIR_SHL,.type=AIR_U64,.a=0,.b=1},
                  IMM(30),{.op=AIR_SHL,.type=AIR_U64,.a=2,.b=3}};
    AirBlock b[]={BLOCK(0,5,AIR_RET,4,0)};
    AirAllocation a=local_run(v,5,b);
    assert(v[4].op==AIR_IMM && v[4].imm==0);
    release(a);
  }
  { /* x /u 8 is x >> 3, x %u 8 is x & 7. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},IMM(8),
                  {.op=AIR_UDIV,.type=AIR_U64,.a=0,.b=1}};
    AirBlock b[]={BLOCK(0,3,AIR_RET,2,0)};
    AirAllocation a=local_run(v,3,b);
    assert(v[2].op==AIR_SHR && v[1].imm==3);
    release(a);
  }
  { /* A shared power-of-two literal is rewritten for all its users. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},{.op=AIR_ARG,.type=AIR_U64,.imm=1},IMM(8),
                  {.op=AIR_UDIV,.type=AIR_U64,.a=0,.b=2},
                  {.op=AIR_UDIV,.type=AIR_U64,.a=1,.b=2},
                  {.op=AIR_ADD,.type=AIR_U64,.a=3,.b=4}};
    AirBlock b[]={BLOCK(0,6,AIR_RET,5,0)};
    AirAllocation a=local_run(v,6,b);
    assert(v[3].op==AIR_SHR && v[4].op==AIR_SHR && v[2].imm==3);
    release(a);
  }
  { /* A non-division user keeps the shared literal intact. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},{.op=AIR_ARG,.type=AIR_U64,.imm=1},IMM(8),
                  {.op=AIR_UDIV,.type=AIR_U64,.a=0,.b=2},
                  {.op=AIR_ADD,.type=AIR_U64,.a=1,.b=2},
                  {.op=AIR_ADD,.type=AIR_U64,.a=3,.b=4}};
    AirBlock b[]={BLOCK(0,6,AIR_RET,5,0)};
    AirAllocation a=local_run(v,6,b);
    assert(v[3].op==AIR_UDIV && v[2].imm==8);
    release(a);
  }
  { AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},IMM(8),
                  {.op=AIR_UMOD,.type=AIR_U64,.a=0,.b=1}};
    AirBlock b[]={BLOCK(0,3,AIR_RET,2,0)};
    AirAllocation a=local_run(v,3,b);
    assert(v[2].op==AIR_AND && v[1].imm==7);
    release(a);
  }
  { /* A non-power of two divisor is unchanged. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},IMM(6),
                  {.op=AIR_UMOD,.type=AIR_U64,.a=0,.b=1}};
    AirBlock b[]={BLOCK(0,3,AIR_RET,2,0)};
    AirAllocation a=local_run(v,3,b);
    assert(v[2].op==AIR_UMOD && v[1].imm==6);
    release(a);
  }
  { /* Remainder by one, high multiply by zero and one are zero. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},IMM(1),
                  {.op=AIR_UMOD,.type=AIR_U64,.a=0,.b=1},
                  {.op=AIR_SMOD,.type=AIR_U64,.a=0,.b=1},
                  {.op=AIR_UMULHI,.type=AIR_U64,.a=0,.b=1}};
    AirBlock b[]={BLOCK(0,5,AIR_RET,2,0)};
    AirAllocation a=local_run(v,5,b);
    assert(v[2].op==AIR_IMM && !v[2].imm);
    assert(v[3].op==AIR_IMM && !v[3].imm);
    assert(v[4].op==AIR_IMM && !v[4].imm);
    release(a);
  }
  { /* Refexive compares use every predicate's reflexivity. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},
                  {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=0,.aux=AIR_CC_SLT},
                  {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_NE}};
    AirBlock b[]={BLOCK(0,3,AIR_RET,1,0)};
    AirAllocation a=local_run(v,3,b);
    assert(v[1].op==AIR_IMM && !v[1].imm);
    assert(v[2].op==AIR_ICMP); /* two distinct values are not decided */
    release(a);
  }
  { /* (~x) & (~y) becomes ~(x | y) when both complements are private. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},{.op=AIR_ARG,.type=AIR_U64},
                  {.op=AIR_BNOT,.type=AIR_U64,.a=0},
                  {.op=AIR_BNOT,.type=AIR_U64,.a=1},
                  {.op=AIR_AND,.type=AIR_U64,.a=2,.b=3}};
    AirBlock b[]={BLOCK(0,5,AIR_RET,4,0)};
    AirAllocation a=local_run(v,5,b);
    assert(v[4].op==AIR_BNOT && v[4].a==2 && v[2].op==AIR_OR && v[2].a==0 && v[2].b==1);
    release(a);
  }
  { /* A shared complement is left alone. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},{.op=AIR_ARG,.type=AIR_U64},
                  {.op=AIR_BNOT,.type=AIR_U64,.a=0},
                  {.op=AIR_BNOT,.type=AIR_U64,.a=1},
                  {.op=AIR_AND,.type=AIR_U64,.a=2,.b=3},
                  {.op=AIR_XOR,.type=AIR_U64,.a=2,.b=1}};
    AirBlock b[]={BLOCK(0,6,AIR_RET,4,0)};
    AirAllocation a=local_run(v,6,b);
    assert(v[4].op==AIR_AND && v[2].op==AIR_BNOT);
    release(a);
  }
  { /* (x & ~0xf0) | (y & 0xf0) canonicalizes the operand order. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},{.op=AIR_ARG,.type=AIR_U64,.imm=1},
                  {.op=AIR_IMM,.type=AIR_U64,.imm=~UINT64_C(0xf0)},
                  {.op=AIR_AND,.type=AIR_U64,.a=0,.b=2},
                  {.op=AIR_IMM,.type=AIR_U64,.imm=0xf0},
                  {.op=AIR_AND,.type=AIR_U64,.a=1,.b=4},
                  {.op=AIR_OR,.type=AIR_U64,.a=3,.b=5}};
    AirBlock b[]={BLOCK(0,7,AIR_RET,6,0)};
    AirAllocation a=local_run(v,7,b);
    assert(v[6].op==AIR_OR && v[6].a==5 && v[6].b==3);
    release(a);
  }
  { /* Non-complementary masks are not a bit select. */
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},{.op=AIR_ARG,.type=AIR_U64},
                  {.op=AIR_IMM,.type=AIR_U64,.imm=0xf0},
                  {.op=AIR_AND,.type=AIR_U64,.a=0,.b=2},
                  {.op=AIR_IMM,.type=AIR_U64,.imm=0x30},
                  {.op=AIR_AND,.type=AIR_U64,.a=1,.b=4},
                  {.op=AIR_OR,.type=AIR_U64,.a=3,.b=5}};
    AirBlock b[]={BLOCK(0,7,AIR_RET,6,0)};
    AirAllocation a=local_run(v,7,b);
    assert(v[6].op==AIR_OR && v[6].a==3 && v[6].b==5);
    release(a);
  }
}

/* Extension amount is a byte count. The text format and the interpreter
 * accept 1/2/4; air_valid must agree instead of accepting 8 (which
 * air_fold_un would silently treat as a 32-bit truncation). */
static void extension_aux_contract(void) {
  static const int aux[] = {1, 2, 4};
  for (unsigned k = 0; k < ARRAY_SIZE(aux); k++) {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0x1ffffffff)},
      {.op=AIR_ZEXT,.type=AIR_U64,.a=1,.aux=aux[k]},
    };
    AirBlock b = {.end=3,.exit=AIR_RET,.result=2};
    AirFunction f = {.v=v,.nv=3,.block=&b,.nb=1,.argc=1};
    assert(air_valid(&f));
    v[2].op=AIR_SEXT;
    assert(air_valid(&f));
  }
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0x1ffffffff)},
    {.op=AIR_ZEXT,.type=AIR_U64,.a=1,.aux=8},
  };
  AirBlock b = {.end=3,.exit=AIR_RET,.result=2};
  AirFunction f = {.v=v,.nv=3,.block=&b,.nb=1,.argc=1};
  assert(!air_valid(&f));
  v[2].op=AIR_SEXT;
  assert(!air_valid(&f));
  v[2].aux=0;
  assert(!air_valid(&f));
}

/* For each bitwise operator, four independent choices of unknown operand
 * bits give both the exact mask and a concrete soundness oracle. Include
 * absorbing constants, two completely unknown words and partially known
 * masks on either side; 32-bit results must retain their high padding. */
static void known_bits_transfers(void) {
  const uint64_t shape[][2]={{0,0},{0,UINT64_MAX},{UINT64_MAX,0},
      {UINT64_C(0x5500000055),UINT64_C(0xa0000000a0)},
      {UINT64_C(0xffff0000ffff0000),UINT64_C(0xf0)}};
  const AirOp ops[]={AIR_AND,AIR_OR,AIR_XOR,AIR_SELECT};
  for(unsigned w=32;w<=64;w+=32) {
    AirType t=w==32?AIR_U32:AIR_U64;
    uint64_t mask=w==32?UINT32_MAX:UINT64_MAX;
    for(unsigned a=0;a<ARRAY_SIZE(shape);a++)for(unsigned b=0;b<ARRAY_SIZE(shape);b++){
      AirValue v[11]={{.op=AIR_ARG,.type=t},{.op=AIR_IMM,.type=t,.imm=shape[a][0]&mask},
        {.op=AIR_AND,.type=t,.a=0,.b=1},{.op=AIR_IMM,.type=t,.imm=shape[a][1]&mask},
        {.op=AIR_OR,.type=t,.a=2,.b=3},{.op=AIR_ARG,.type=t,.imm=1},
        {.op=AIR_IMM,.type=t,.imm=shape[b][0]&mask},{.op=AIR_AND,.type=t,.a=5,.b=6},
        {.op=AIR_IMM,.type=t,.imm=shape[b][1]&mask},{.op=AIR_OR,.type=t,.a=7,.b=8}};
      AirFunction f={.v=v,.nv=11};
      for(unsigned j=0;j<ARRAY_SIZE(ops);j++){
        const AirOp op=ops[j];
        uint64_t any=0,all=mask;
        v[10]=(AirValue){.op=op,.type=t,.a=op==AIR_SELECT?0:4,.b=op==AIR_SELECT?4:9,.c=9};
        for(unsigned state=0;state<8;state++){
          uint64_t x=(shape[a][1]|((state&1)?shape[a][0]:0))&mask;
          uint64_t y=(shape[b][1]|((state&2)?shape[b][0]:0))&mask;
          uint64_t r=op==AIR_SELECT?((state&4)?x:y):op==AIR_AND?x&y:op==AIR_OR?x|y:x^y;
          any|=r;all&=r;
        }
        AirLocalBits facts=air_local_bits(&f,&v[10]);
        assert(facts.zero==~any && facts.one==all);
      }
    }
  }
  /* Invalid SSA must still be rejected. The bounded fact query itself
   * terminates without deriving facts from an in-range cyclic copy. */
  AirValue loop={.op=AIR_COPY,.type=AIR_U64,.a=0};
  AirBlock bb={.end=1,.exit=AIR_RET,.result=0};
  AirFunction f={.v=&loop,.nv=1,.block=&bb,.nb=1};
  assert(!air_valid(&f));
  AirLocalBits k=air_local_bits_depth(&f,&loop,4);
  assert(!k.zero&&!k.one);
}

/* Known bits bound the value; a signed compare inside that bound decides. */
static void known_bits_signed_compare(void) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0x7f},
    {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0x80},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_SLT,.a=2,.b=3},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0x40},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_SLT,.a=2,.b=5},
  };
  AirBlock b={.end=7,.exit=AIR_RET,.result=4};
  uint8_t pf[]={0};
  AirFunction f={.v=v,.nv=7,.block=&b,.nb=1,.argc=1,.param_f64=pf};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  assert(v[4].op==AIR_IMM && v[4].imm==1);   /* [0,127] < 128 */
  assert(v[6].op==AIR_ICMP);                 /* [0,127] vs 64 undecided */
  free(a.last); free(a.reg); free(a.spill);
}

/* A sign extension copies its sign bit into every upper bit, so known
 * bits of the source decide known bits of the extension. */
static void known_bits_sext(void) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=1},
    {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},   /* x & 1: bit 0 one, rest zero */
    {.op=AIR_SEXT,.type=AIR_U64,.a=2,.aux=1},
    {.op=AIR_SEXT,.type=AIR_U64,.a=0,.aux=1}, /* sign bit unknown */
  };
  AirFunction f = {.v=v,.nv=ARRAY_SIZE(v)};
  AirLocalBits s = air_local_bits(&f, &v[3]);
  assert(s.one == 0 && s.zero == ~UINT64_C(1));
  AirLocalBits u = air_local_bits(&f, &v[4]);
  assert(u.zero == 0 && u.one == 0);
}

/* AND with every bit of the value's width is the value itself; the
 * local pass must agree with the e-graph at 8/16/32-bit widths. */
static void and_all_bits_width(void) {
  const AirType types[] = {AIR_U8, AIR_U16, AIR_U32, AIR_I32, AIR_U64};
  for (unsigned t = 0; t < ARRAY_SIZE(types); t++) {
    AirType ty = types[t];
    unsigned w = air_int_width(ty);
    uint64_t mask = w == 64 ? UINT64_MAX : (UINT64_C(1) << w) - 1;
    assert(air_is_identity_rhs(AIR_AND, ty, mask));
    AirValue v[] = {
      {.op=AIR_ARG,.type=ty,.imm=0}, {.op=AIR_IMM,.type=ty,.imm=mask},
      {.op=AIR_AND,.type=ty,.a=0,.b=1}, {.op=AIR_ADD,.type=ty,.a=2,.b=0},
    };
    AirBlock b[] = {BLOCK(0,4,AIR_RET,3,0)};
    uint8_t pf[] = {0};
    AirVar vars[] = {{.type=ty}};
    AirFunction f = {.v=v,.nv=ARRAY_SIZE(v),.block=b,.nb=ARRAY_SIZE(b),
                     .vars=vars,.nvars=1,.argc=1,.param_f64=pf};
    AirAllocation a = {0};
    assert(air_valid(&f));
    assert(air_optimize(&f, &a));
    assert(air_valid(&f));
    assert(!a.last[2]);
    assert(b[0].result == 3 && a.last[3]);
    release(a);
  }
}

int main(void) {
  folded_switch_returns();
  fallthrough_slot_returns();
  conditional_returns();
  and_all_bits_width();
  known_bits_transfers();
  known_bits_sext();
  known_bits_signed_compare();
  extension_aux_contract();
  extend_load_shape(0); extend_load_shape(1);
  for(unsigned t=0;t<AIR_TYPE_COUNT;t++) if(air_int_width((AirType)t)) {
    AirType w=(AirType)t;
    equal_cancel_shape(w,AIR_ADD,AIR_CC_EQ,1,0,1);
    equal_cancel_shape(w,AIR_XOR,AIR_CC_NE,0,0,1);
    equal_cancel_shape(w,AIR_SUB,AIR_CC_NE,0,0,1);
    equal_cancel_shape(w,AIR_SUB,AIR_CC_EQ,1,0,0);
    equal_cancel_shape(w,AIR_ADD,AIR_CC_ULT,0,0,0);
    equal_cancel_shape(w,AIR_ADD,AIR_CC_SGT,0,0,0);
    if(air_int_width(w)<64) equal_cancel_shape(w,AIR_ADD,AIR_CC_EQ,0,1,0);
  }
  equal_cancel_unary(AIR_U64,AIR_BNOT,AIR_CC_EQ,1);
  equal_cancel_unary(AIR_U64,AIR_BNOT,AIR_CC_NE,1);
  equal_cancel_unary(AIR_U64,AIR_NEG,AIR_CC_EQ,1);
  equal_cancel_unary(AIR_U64,AIR_NEG,AIR_CC_NE,1);
  equal_cancel_unary(AIR_U64,AIR_BNOT,AIR_CC_ULT,0);
  equal_cancel_unary(AIR_U64,AIR_NEG,AIR_CC_SLT,0);
  for (int i=0;i<9;i++) edge_facts(i);
  edge_outcome_oracle();
  interval_fold(1,0,0);
  interval_fold(1,0,1);
  interval_fold(0,0,0);
  interval_fold(1,1,1);

  for (unsigned m=0;m<10;m++) saved_slot_diamond(m);
  literal_diamond(0,0);
  literal_diamond(0,1);
  literal_diamond(1,0);
  nested_bounds(0,0,20,10,4); /* Contradictory clamp. */
  nested_bounds(0,0,10,20,6); /* Ordered clamp remains. */
  nested_bounds(1,0,20,10,3); /* Outer lower bound redundant. */
  nested_bounds(1,0,10,20,6); /* Outer lower bound stricter. */
  nested_bounds(0,1,UINT64_MAX,1,4);
  nested_bounds(0,0,UINT64_MAX,1,6); /* -1, not UINT64_MAX. */
  static const AirOp pair_ops[]={AIR_ADD,AIR_AND,AIR_OR,AIR_XOR,AIR_MUL,AIR_ICMP};
  for (unsigned p=0;p<AIR_ARRAY_COUNT(pair_ops);p++) {
    minmax_pair(pair_ops[p],0);
    minmax_pair(pair_ops[p],1);
    minmax_pair(pair_ops[p],2);
  }
  minmax_pair_noncommutative();
  select_neg_zero(0);
  select_neg_zero(1);
  select_neg_zero(2);
  minmax_absorb(0,1,0,4);
  minmax_absorb(0,1,1,0);
  minmax_absorb(1,1,0,0);
  minmax_absorb(1,1,1,4);
  minmax_absorb(0,0,0,6);
  minmax_absorb(1,0,1,6);
  minmax_bound(0,1,1,3,7,0);
  minmax_bound(1,1,1,3,7,1);
  minmax_bound(0,1,1,7,3,1);
  minmax_bound(0,0,1,3,7,-1);
  minmax_bound(0,1,0,3,7,-1);
  minmax_ordered(AIR_CC_SLT,AIR_CC_SLT,1,0);
  minmax_ordered(AIR_CC_SLT,AIR_CC_SLE,1,1);
  minmax_ordered(AIR_CC_SLT,AIR_CC_SGT,1,2);
  minmax_ordered(AIR_CC_SLT,AIR_CC_SGE,1,3);
  minmax_ordered(AIR_CC_SGT,AIR_CC_SLT,1,2);
  minmax_ordered(AIR_CC_EQ,AIR_CC_SLT,1,-1);
  minmax_ordered(AIR_CC_SLT,AIR_CC_ULT,1,-1);
  minmax_ordered(AIR_CC_SLT,AIR_CC_SLT,0,-1);
  minmax_neg_sum(0);
  minmax_neg_sum(1);

  for (int swap = 0; swap < 2; swap++) {
    bitwise_fold(AIR_OR, AIR_AND, swap, 0, 0);
    bitwise_fold(AIR_AND, AIR_OR, swap, 0, 0);
    bitwise_fold(AIR_XOR, AIR_XOR, swap, 0, 1);
    bitwise_fold(AIR_AND, AIR_BNOT, swap, 0, 0);
    bitwise_fold(AIR_OR, AIR_BNOT, swap, 0, UINT64_MAX);
    bitwise_fold(AIR_XOR, AIR_XOR, swap, 1, UINT64_MAX);
  }
  for (unsigned i=0;i<13;i++) {
    frame_reload(i,1,0);
    frame_reload(i,1,1);
  }
  for (unsigned i=0;i<7;i++) frame_forward_with_escape(i);
  frame_reload(0,0,0);
  for (int i=0;i<6;i++) local_combine_chain(i);
  static const AirType narrow_unsigned[]={AIR_U8,AIR_U16,AIR_U32};
  static const AirType narrow_signed[]={AIR_I8,AIR_I16,AIR_I32};
  for (unsigned i=0;i<3;i++) for (int in_range=0;in_range<=1;in_range++) {
    local_combine_narrow_shift(narrow_unsigned[i],AIR_SHL,in_range);
    local_combine_narrow_shift(narrow_unsigned[i],AIR_SHR,in_range);
    local_combine_narrow_shift(narrow_signed[i],AIR_SAR,in_range);
  }
  for (unsigned i=0;i<AIR_TYPE_COUNT;i++)
    if (air_int_width((AirType)i)) local_combine_width((AirType)i);
  for (unsigned i=0;i<10;i++) local_combine_predicates(i);
  local_generated_folds();
  posit_nar_compare(AIR_CC_SGE,0,1);
  posit_nar_compare(AIR_CC_SLT,0,0);
  posit_nar_compare(AIR_CC_SLE,1,1); /* swapped to x >= NaR */
  posit_nar_compare(AIR_CC_SGT,1,0); /* swapped to x < NaR */
  posit_nar_compare(AIR_CC_SGT,0,-1);
  posit_nar_compare(AIR_CC_SLE,0,-1);
  posit_nar_compare(AIR_CC_UGE,0,-1);
  posit_nar_compare(AIR_CC_EQ,0,-1);
  posit_nar_extended(AIR_SEXT,1);
  /* Known range [0,0xffffffff] also decides SGE against -2^31. */
  posit_nar_extended(AIR_ZEXT,1);
  local_combine_random();
  for (unsigned i=0;i<AIR_TYPE_COUNT;i++)
    if (air_int_width((AirType)i)) local_product_permutations((AirType)i);
  local_product_extensions();
  local_product_declines();
  reusable_optimizer_scratch();
#if defined(__linux__) && defined(__x86_64__)
  reusable_x64_arguments();
  x64_loop_weights();
  x64_unrolled_frame_weights();
  for (unsigned mode=0;mode<7;mode++) x64_private_frame_loop(mode);
  for (unsigned mode=0;mode<4;mode++) x64_sparse_deep_frame_promotion(mode);
  x64_call_clobber_boundaries(31);
  x64_call_clobber_boundaries(32);
  x64_call_clobber_boundaries(64);
  indexed_literal_base();
  adjacent_literal_bases(0);
  adjacent_literal_bases(1);
  masked_frame_branch(0);
  masked_frame_branch(1);
  displaced_address(4,0,0,0);
  associated_displaced_address(0);
  associated_displaced_address(1);
  sub_displaced_address(0);
  sub_displaced_address(1);
  displaced_address(-4,1,1,0);
  displaced_address(INT32_MIN,1,0,0);
  displaced_address(INT32_MAX,0,1,0);
  displaced_address((int64_t)INT32_MAX+1,0,0,0);
  displaced_address(4,1,0,1);
  indexed_address_plan(0,0);
  indexed_address_plan(1,0);
  indexed_address_plan(0,1);
  disp_scaled_address(-32, 2, 0);
  disp_scaled_address(40, 0, 1);
  imul_imm_coalesce_and_zero_test();
#endif
  store_unwrap_extension();
  for (unsigned sw=1; sw<=4; sw*=2)
    for (int flipped=0; flipped<2; ++flipped)
      for (int partial=0; partial<2; ++partial)
        for (int shared=0; shared<2; ++shared)
          for (int vol=0; vol<2; ++vol) {
            store_unwrap_mask(sw, AIR_AND, flipped, partial, shared, vol);
            store_unwrap_mask(sw, AIR_OR, flipped, partial, shared, vol);
            store_unwrap_mask(sw, AIR_XOR, flipped, partial, shared, vol);
          }
  redundant_ext_bits_and_var();
  frame_reload_distance_and_block(0);
  frame_reload_distance_and_block(1);
  for (int variant=0;variant<10;variant++) frame_reload_proof_controls(variant);
  for (int variant=0;variant<8;variant++) frame_store_forward_controls(variant);
  wide_copy_coalescing(0);
  wide_copy_coalescing(1);
  local_and_successor();
  false_and_fallthrough();
  barrier(AIR_CALL); barrier(AIR_RAW_ASM);
  lower_indirect_target();
  empty_block_forwarding();
  empty_cycle_bounded();
  jnz_same_target_collapses();
  thread_pure_vget_branch();
  no_thread_side_effect_branch();
#if defined(__linux__) && defined(__x86_64__)
  native_execution(0); native_execution(1);
  x64_f64_var_promotion();
#endif
  fp_constant_folding_and_pow2_recip();
#if defined(__linux__) && defined(__x86_64__)
  fp_f2i_sat_native_exec(AIR_TARGET_X64_SYSV, AIR_F64, 0);
  fp_f2i_sat_native_exec(AIR_TARGET_X64_SYSV, AIR_F32, 0);
  fp_f2i_sat_native_exec(AIR_TARGET_X64_WIN64, AIR_F64, 0);
  fp_f2i_sat_native_exec(AIR_TARGET_X64_WIN64, AIR_F32, 0);
  if (__builtin_cpu_supports("avx")) {
    fp_f2i_sat_native_exec(AIR_TARGET_X64_SYSV, AIR_F64, 1);
    fp_f2i_sat_native_exec(AIR_TARGET_X64_SYSV, AIR_F32, 1);
    fp_f2i_sat_native_exec(AIR_TARGET_X64_WIN64, AIR_F64, 1);
    fp_f2i_sat_native_exec(AIR_TARGET_X64_WIN64, AIR_F32, 1);
  }
#endif
  puts("AIR_LOCAL_PASS");
}
