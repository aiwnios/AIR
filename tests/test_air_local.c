#undef NDEBUG
/* Standalone: cc -std=c11 -O2 -Iinclude tests/test_air_local.c -o /tmp/test-air */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#include "air/x64_layout.h"
#else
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
  };
  assert(air_valid(&f));
  assert(air_optimize(&f, &a));
  assert(air_valid(&f));
  return a;
}
static void release(AirAllocation a) {
  free(a.last); free(a.reg); free(a.spill);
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
static void keep_indirect_target(void) {
  AirValue v[] = {{.op=AIR_LADDR,.type=AIR_I64,.aux=2}, IMM(7), IMM(12)};
  AirBlock b[] = {BLOCK(0,1,AIR_JMPI,0,0),
                  BLOCK(1,2,AIR_RET,1,0), BLOCK(2,3,AIR_RET,2,0)};
  AirAllocation a = run(v, ARRAY_SIZE(v), b, ARRAY_SIZE(b), NULL, NULL);
  assert(b[0].exit == AIR_JMPI && a.last[0] && v[0].aux == 2);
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
  assert(a.last[5] && !a.last[7]);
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

static void frame_reload(unsigned variant, int enabled) {
  AirValue v[]={
    {.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)-32},
    {.op=AIR_LOAD,.type=AIR_I64,.a=0,.aux=8},
    {.op=AIR_IMM,.type=AIR_I64,.imm=17},
    {.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)-16},
    {.op=AIR_STORE,.a=3,.b=2,.aux=4},
    {.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)-32},
    {.op=AIR_LOAD,.type=AIR_I64,.a=5,.aux=8},
    {.op=AIR_ADD,.type=AIR_I64,.a=1,.b=6},
    {.op=AIR_NOP}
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
  AirBlock b[]={BLOCK(0,9,AIR_RET,7,0)};
  AirFunction f={.v=v,.nv=9,.block=b,.nb=1,.frame_size=32,
                 .calls=&call,.ncalls=variant==2};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize_target(&f,&a,enabled) && air_valid(&f));
  int reuse=enabled && (variant==0 || variant==8);
  assert(v[6].op==(reuse?AIR_COPY:AIR_LOAD));
  if (reuse) assert(v[7].b==1 && a.last[1] && !a.last[6]);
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

int main(void) {
  for (int swap = 0; swap < 2; swap++) {
    bitwise_fold(AIR_OR, AIR_AND, swap, 0, 0);
    bitwise_fold(AIR_AND, AIR_OR, swap, 0, 0);
    bitwise_fold(AIR_XOR, AIR_XOR, swap, 0, 1);
    bitwise_fold(AIR_AND, AIR_BNOT, swap, 0, 0);
    bitwise_fold(AIR_OR, AIR_BNOT, swap, 0, UINT64_MAX);
    bitwise_fold(AIR_XOR, AIR_XOR, swap, 1, UINT64_MAX);
  }
  for (unsigned i=0;i<9;i++) frame_reload(i,1);
  frame_reload(0,0);
  frame_reload_distance_and_block(0);
  frame_reload_distance_and_block(1);
  local_and_successor();
  false_and_fallthrough();
  barrier(AIR_CALL); barrier(AIR_RAW_ASM);
  keep_indirect_target();
  empty_block_forwarding();
  empty_cycle_bounded();
  jnz_same_target_collapses();
  thread_pure_vget_branch();
  no_thread_side_effect_branch();
#if defined(__linux__) && defined(__x86_64__)
  native_execution(0); native_execution(1);
#endif
  puts("AIR_LOCAL_PASS");
}
