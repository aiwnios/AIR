#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/tier.h"
#include "air/block_aa.h"
#include <stdlib.h>
static int fail_at = -1;
static void *trial_malloc(size_t n) { return fail_at-- == 0 ? NULL : malloc(n); }
static void *trial_realloc(void *old, size_t n) { return fail_at-- == 0 ? NULL : realloc(old, n); }
#define malloc trial_malloc
#define realloc trial_realloc
#include "air/block_loop_forward.h"
#undef malloc
#undef realloc
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#include <unistd.h>
#endif

#define N(x) (sizeof(x) / sizeof(*(x)))
#define V(o, ty, x, y, l, m) {.op = AIR_##o, .type = AIR_##ty, .a = x, .b = y, .imm = l, .aux = m}
#define B(s, e, t, r, j) {.start = s, .end = e, .exit = AIR_##t, .result = r, .target = j}

/* Canonical forward unit-stride recurrence:
 *   void fn(int8_t *a, uint64_t n, int64_t k) {
 *     for (uint64_t i = 0; i < n; i++) a[i + 1] = (int8_t)(a[i] + k);
 *   }
 * Block 0 (pre): store args a(0), n(1), k(2), i(3)=0 -> NEXT to blk 1
 * Block 1 (head): i < n -> JNZ blk 3 (body), fallthrough blk 2 (exit)
 * Block 2 (exit): ret 0
 * Block 3 (body): ld a[i] (signed 1B), add k, st a[i+1] (1B), i=i+1 -> JMP blk 1 */
static AirFunction build_i8_prefix(AirValue **pv, AirBlock **pb) {
  static AirValue v[] = {
      /* blk 0 (0..8) */
      V(ARG, U64, 0, 0, 0, 0), V(VSET, U64, 0, 0, 0, 0),
      V(ARG, U64, 0, 0, 1, 0), V(VSET, U64, 2, 0, 1, 0),
      V(ARG, I64, 0, 0, 2, 0), V(VSET, I64, 4, 0, 2, 0),
      V(IMM, U64, 0, 0, 0, 0), V(VSET, U64, 6, 0, 3, 0),
      /* blk 1 (8..11): head */
      V(VGET, U64, 0, 0, 3, 0), V(VGET, U64, 0, 0, 1, 0),
      V(ICMP, I64, 8, 9, 0, AIR_CC_ULT),
      /* blk 2 (11..12): exit */
      V(IMM, I64, 0, 0, 0, 0),
      /* blk 3 (12..25): body */
      V(VGET, U64, 0, 0, 0, 0), /* 12: a */
      V(VGET, U64, 0, 0, 3, 0), /* 13: i */
      V(ADD,  U64, 12, 13, 0, 0), /* 14: &a[i] */
      V(LOAD, I64, 14, 0, 0, 17), /* 15: (int8_t)a[i] */
      V(VGET, I64, 0, 0, 2, 0),   /* 16: k */
      V(ADD,  I64, 15, 16, 0, 0), /* 17: val */
      V(IMM,  U64, 0, 0, 1, 0),   /* 18: 1 */
      V(ADD,  U64, 14, 18, 0, 0), /* 19: &a[i+1] */
      V(STORE, U64, 19, 17, 0, 1), /* 20: a[i+1] = val */
      V(VGET, U64, 0, 0, 3, 0),   /* 21: i */
      V(IMM,  U64, 0, 0, 1, 0),   /* 22: 1 */
      V(ADD,  U64, 21, 22, 0, 0), /* 23: i+1 */
      V(VSET, U64, 23, 0, 3, 0),  /* 24: i = i+1 */
  };
  static AirVar vars[] = {{AIR_U64, 3}, {AIR_U64, 2}, {AIR_I64, 2}, {AIR_U64, 5}};
  static AirBlock b[] = {
      B(0, 8, NEXT, 0, 0),
      B(8, 11, JNZ, 10, 3),
      B(11, 12, RET, 11, 0),
      B(12, 25, JMP, 0, 1),
  };
  static uint8_t abi[3] = {0, 0, 0};
  *pv = v; *pb = b;
  return (AirFunction){
      .v = v, .nv = N(v), .block = b, .nb = N(b),
      .vars = vars, .nvars = N(vars), .param_f64 = abi, .argc = 3,
      .use_cfg_analysis = 1};
}

#if defined(__linux__) && defined(__x86_64__)
static void run_and_verify_i8(const AirFunction *f) {
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, f, &mc));
  void *rx = mmap(NULL, mc.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(rx != MAP_FAILED);
  memcpy(rx, mc.bytes, mc.size);
  assert(!mprotect(rx, mc.size, PROT_READ | PROT_EXEC));
  int64_t (*fn)(int8_t *, uint64_t, int64_t) = rx;

  /* Zero-trip against PROT_NONE guard page must never touch memory. */
  long pg = sysconf(_SC_PAGESIZE);
  uint8_t *buf = mmap(NULL, (size_t)(pg * 2), PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(buf != MAP_FAILED);
  assert(!mprotect(buf + pg, (size_t)pg, PROT_NONE));
  assert(fn((int8_t *)(buf + pg), 0, 7) == 0);
  assert(fn(NULL, 0, 7) == 0);

  /* Non-zero trips right up to the guard page boundary (tests exact range & i8 wrap). */
  for (uint64_t n = 1; n <= 40; n++) {
    int8_t *base = (int8_t *)(buf + pg - (n + 1));
    base[0] = 120;
    assert(fn(base, n, 17) == 0);
    int8_t expect = 120;
    for (uint64_t i = 0; i <= n; i++) {
      assert(base[i] == expect);
      expect = (int8_t)(expect + 17);
    }
  }
  assert(!munmap(buf, (size_t)(pg * 2)));
  assert(!munmap(rx, mc.size));
  air_machine_code_dispose(&mc);
}
#endif

static void test_basic_and_negatives(void) {
  AirValue *v; AirBlock *b;
  AirFunction f = build_i8_prefix(&v, &b);
  AirLoopForward pl;
  assert(air_valid(&f));
  assert(air_loop_forward_plan(&f, &pl));
  assert(pl.head == 1 && pl.body_entry == 3 && pl.exit_blk == 2);
  assert(pl.width == 1 && pl.iv_step == 1 && pl.nreads == 1);

  /* OOM rollback must leave the trial function intact. */
  AirFunction w;
  for (int fail = 0; fail < 3; fail++) {
    assert(air_function_clone(&f, &w));
    fail_at = fail;
    assert(!air_loop_forward_apply(&w, &pl));
    fail_at = -1;
    assert(w.nv == f.nv && w.nb == f.nb && w.nvars == f.nvars);
    assert(!memcmp(w.v, f.v, f.nv * sizeof *f.v));
    assert(!memcmp(w.block, f.block, f.nb * sizeof *f.block));
    air_function_free(&w);
  }

  /* Positive transform: verify body has ZERO loads and preserves the store! */
  assert(air_function_clone(&f, &w));
  assert(air_loop_forward_apply(&w, &pl));
  unsigned body_loads = 0, body_stores = 0;
  for (unsigned i = w.block[3].start; i < w.block[3].end; i++) {
    if (w.v[i].op == AIR_LOAD) body_loads++;
    if (w.v[i].op == AIR_STORE) body_stores++;
  }
  assert(body_loads == 0 && body_stores == 1);
#if defined(__linux__) && defined(__x86_64__)
  run_and_verify_i8(&f);
  run_and_verify_i8(&w);
#endif
  air_function_free(&w);

  /* Negative 1: volatile load/store must be declined. */
  v[15].aux |= 64;
  assert(!air_loop_forward_plan(&f, &pl));
  v[15].aux = 17;
  v[20].aux |= 64;
  assert(!air_loop_forward_plan(&f, &pl));
  v[20].aux = 1;

  /* Negative 2: mismatched store width must be declined. */
  v[20].aux = 2;
  assert(!air_loop_forward_plan(&f, &pl));
  v[20].aux = 1;

  /* Negative 3: non-unit stride (step = 2 with width = 1) must be declined. */
  v[22].imm = 2;
  assert(!air_loop_forward_plan(&f, &pl));
  v[22].imm = 1;

  /* Negative 4: wrong store offset (a[i+2] instead of a[i+1]) must be declined. */
  v[18].imm = 2;
  assert(!air_loop_forward_plan(&f, &pl));
  v[18].imm = 1;

  /* Negative 5: intervening call must be declined. */
  AirValue saved16 = v[16];
  v[16] = (AirValue){.op = AIR_CALL, .type = AIR_I64, .a = 12, .aux = 0};
  AirCall call = {0};
  f.calls = &call; f.ncalls = 1;
  assert(air_valid(&f) && !air_loop_forward_plan(&f, &pl));
  v[16] = saved16; f.calls = NULL; f.ncalls = 0;

  /* Negative 6: mutable base pointer inside body must be declined. */
  AirValue saved24 = v[24];
  v[24].imm = 0; /* clobbers base var 0 */
  assert(!air_loop_forward_plan(&f, &pl));
  v[24] = saved24;

  f.has_setjmp = 1;
  assert(!air_loop_forward_plan(&f, &pl));
  f.has_setjmp = 0;
  AirValue saved20 = v[20];
  v[20].op = AIR_ATOMIC_RMW;
  assert(air_valid(&f) && !air_loop_forward_plan(&f, &pl));
  v[20] = saved20;
  AirBlock latch = f.block[3];
  f.block[3].exit = AIR_JMPI;
  f.block[3].result = 12;
  assert(!air_loop_forward_plan(&f, &pl));
  f.block[3] = latch;
}

/* Independent expression evaluator exercises constants on either side of
 * scales without relying on one frontend's chosen tree or config. */
static void test_affine_expression(void) {
  const uint64_t inputs[] = {0, 1, 23, UINT64_MAX - 2};
  AirValue v[16]; AirVar var = {.type = AIR_U64};
  AirFunction f = {.v = v, .vars = &var, .nvars = 1};
  uint32_t rng = 7169;
  for (unsigned t = 0; t < 1024; ++t) {
    uint64_t value[N(inputs)]; memcpy(value, inputs, sizeof value);
    unsigned n = 1, id = 0, scale = 1;
    v[0] = (AirValue)V(VGET,U64,0,0,0,0);
    for (unsigned k = 0; k < 6; ++k) {
      rng = rng * 1664525u + 1013904223u;
      unsigned op = (rng >> 12) & 3;
      if (scale == 8) op &= 1;
      int c = op == 3 ? 1 : op == 2 ? 2 : (int)((rng >> 20) % 97u) - 48;
      unsigned im = n++; v[im] = (AirValue)V(IMM,U64,0,0,(uint64_t)c,0);
      int swap = (op == 0 || op == 2) && (rng & 32);
      v[n] = (AirValue){.op = (AirOp[]){AIR_ADD,AIR_SUB,AIR_MUL,AIR_SHL}[op],
                        .type = AIR_U64, .a = swap ? im : id, .b = swap ? id : im};
      id = n++;
      if (op >= 2) scale *= 2;
      for (unsigned j = 0; j < N(inputs); ++j) {
        if (op == 0) value[j] += (uint64_t)c;
        else if (op == 1) value[j] -= (uint64_t)c;
        else value[j] *= 2;
      }
    }
    unsigned slot, get; int sx; int64_t sc, off;
    f.nv = n;
    assert(air_lf_parse_scaled_iv(&f,id,&slot,&sc,&off,&sx,&get));
    assert(!slot && !get && !sx && sc == (int64_t)scale);
    for (unsigned j = 0; j < N(inputs); ++j)
      assert(value[j] == inputs[j] * (uint64_t)sc + (uint64_t)off);
  }
  /* Never move truncation across a multiply; signed-bias proof is only
   * for i or i+/-1 and representable signed byte offsets. */
  v[0] = (AirValue)V(VGET,U64,0,0,0,0); v[1] = (AirValue)V(IMM,U64,0,0,2,0);
  v[2] = (AirValue)V(MUL,U64,0,1,0,0); v[3] = (AirValue)V(SEXT,I64,2,0,0,4);
  unsigned slot, get; int sx; int64_t sc, off;
  assert(!air_lf_parse_scaled_iv(&f,3,&slot,&sc,&off,&sx,&get));
  v[2].op = AIR_ADD;
  assert(!air_lf_parse_scaled_iv(&f,3,&slot,&sc,&off,&sx,&get));
  off = INT64_MAX; assert(!air_lf_add_offset(&off,1,0));
  off = INT64_MIN; assert(!air_lf_add_offset(&off,1,1));
  off = 0; assert(!air_lf_add_offset(&off,INT64_MIN,1));
}

/* Aligned 64-bit addresses. OUTER is a real recurrence with a constant added
 * after scaling. SPLIT looks similar but writes eight elements ahead. STALE
 * stores through an address saved before the increment; FRESH uses the new IV. */
enum { LF_OUTER, LF_SPLIT, LF_STALE, LF_FRESH };
static void test_affine_order(unsigned which) {
  AirValue *orig; AirBlock *orig_b;
  AirFunction f=build_i8_prefix(&orig,&orig_b);
  AirValue v[64]; AirBlock b[4];
  memcpy(v,orig,12*sizeof *v); memcpy(b,orig_b,sizeof b);
  f.v=v; f.block=b; unsigned n=12;
#define PUT(op,ty,x,y,i,m) (v[n]=(AirValue)V(op,ty,x,y,i,m),n++)
  unsigned base=PUT(VGET,U64,0,0,0,0), iv=PUT(VGET,U64,0,0,3,0);
  unsigned sh=PUT(IMM,U64,0,0,3,0), eight=PUT(IMM,U64,0,0,8,0);
  unsigned scaled=PUT(SHL,U64,iv,sh,0,0), offset=PUT(ADD,U64,scaled,eight,0,0);
  unsigned addr=PUT(ADD,U64,base,offset,0,0), ld=PUT(LOAD,U64,addr,0,0,8);
  unsigned k=PUT(IMM,U64,0,0,5,0), val=PUT(ADD,U64,ld,k,0,0);
  unsigned one=PUT(IMM,U64,0,0,1,0), next=PUT(ADD,U64,iv,one,0,0);
  unsigned dest=addr;
  if(which==LF_OUTER) dest=PUT(ADD,U64,addr,eight,0,0);
  if(which==LF_SPLIT){
    unsigned nine=PUT(IMM,U64,0,0,9,0), j=PUT(ADD,U64,iv,nine,0,0);
    unsigned off=PUT(SHL,U64,j,sh,0,0); dest=PUT(ADD,U64,base,off,0,0);
  }
  if(which==LF_FRESH||which==LF_STALE){
    PUT(VSET,U64,next,0,3,0);
    if(which==LF_FRESH){
      unsigned j=PUT(VGET,U64,0,0,3,0), s=PUT(SHL,U64,j,sh,0,0);
      unsigned off=PUT(ADD,U64,s,eight,0,0); dest=PUT(ADD,U64,base,off,0,0);
    }
  }
  PUT(STORE,U64,dest,val,0,8);
  if(which==LF_OUTER||which==LF_SPLIT) PUT(VSET,U64,next,0,3,0);
#undef PUT
  b[3].end=f.nv=n; assert(air_valid(&f));
  AirLoopForward p; int planned=air_loop_forward_plan(&f,&p);
  int should_forward=which==LF_OUTER||which==LF_FRESH;
  assert(planned==should_forward);
  AirFunction transformed={0};
  if(planned){
    assert(p.ld_addr.off==8);
    assert(air_function_clone(&f,&transformed));
    assert(air_loop_forward_apply(&transformed,&p));
  }
#if defined(__linux__) && defined(__x86_64__)
  for(int mode=0;mode<=planned;mode++) {
    AirMachineCode mc={0}; assert(air_compile_copy(AIR_TARGET_X64_SYSV,mode?&transformed:&f,&mc));
    void *rx=mmap(0,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(rx!=MAP_FAILED);memcpy(rx,mc.bytes,mc.size);assert(!mprotect(rx,mc.size,PROT_READ|PROT_EXEC));
    int64_t (*fn)(uint64_t *,uint64_t,int64_t)=rx;
    for(unsigned trips=0;trips<=40;trips++){
      uint64_t a[64], ref[64]; for(unsigned j=0;j<64;j++) a[j]=ref[j]=67*j+13;
      for(unsigned j=0;j<trips;j++)ref[j+(which==LF_SPLIT?9:which==LF_STALE?1:2)]=ref[j+1]+5;
      assert(fn(a,trips,5)==0);assert(!memcmp(a,ref,sizeof a));
    }
    assert(!munmap(rx,mc.size));air_machine_code_dispose(&mc);
  }
#endif
  if(planned) air_function_free(&transformed);
}

/* A signed increment needs a nonnegative reaching initializer. Accept a
 * single definition before the preheader and reject a conflicting path. */
static void test_entry_versions(void) {
  AirValue *orig;
  AirBlock *blocks;
  AirFunction f = build_i8_prefix(&orig, &blocks);
  AirValue v[28];
  memcpy(v, orig, f.nv * sizeof *v);
  f.v = v;
  v[9] = (AirValue)V(IMM, U64, 0, 0, 8, 0);
  v[10].aux = AIR_CC_SLT;
  v[24] = (AirValue)V(SEXT, U64, 23, 0, 0, 4);
  v[25] = (AirValue)V(VSET, U64, 24, 0, 3, 0);
  v[26] = (AirValue)V(IMM, U64, 0, 0, UINT64_MAX, 0);
  v[27] = (AirValue)V(NOP, U64, 0, 0, 0, 0);
  /* Both arms of the entry diamond join at block 6 before the loop. */
  AirBlock b[] = {
    B(0, 8, JNZ, 2, 5), B(8, 8, JMP, 0, 6), B(8, 11, JNZ, 10, 4),
    blocks[2], B(12, 26, JMP, 0, 2), B(26, 28, JMP, 0, 6), B(28, 28, JMP, 0, 2)
  };
  f.block = b;
  f.nb = N(b);
  f.nv = N(v);
  AirLoopForward p;
  assert(air_valid(&f) && air_loop_forward_plan(&f, &p) && p.iv_sext4);
  v[27] = (AirValue)V(VSET, U64, 26, 0, 3, 0);
  assert(air_valid(&f) && !air_loop_forward_plan(&f, &p));
}

/* Verify loop forwarding succeeds on functions with >64 blocks (AirLoopInfo). */
static void test_large_cfg(void) {
  AirValue *orig;
  AirBlock *blocks;
  AirFunction f = build_i8_prefix(&orig, &blocks);
  enum { PAD = 66 };
  AirBlock b[4 + PAD];
  /* Keep entry block 0 (with AIR_ARG) at index 0, chain 66 forwarding blocks
   * before the loop header so the header itself sits at block index > 64! */
  b[0] = blocks[0];
  b[0].exit = AIR_JMP;
  b[0].target = 1;
  for (unsigned k = 0; k < PAD; k++)
    b[1 + k] = (AirBlock){.start = blocks[0].end, .end = blocks[0].end,
                          .exit = AIR_JMP, .target = 1 + k + 1};
  for (unsigned k = 1; k < 4; k++) {
    b[PAD + k] = blocks[k];
    if (b[PAD + k].exit == AIR_JMP || b[PAD + k].exit == AIR_JNZ)
      b[PAD + k].target += PAD;
  }
  f.block = b;
  f.nb = 4 + PAD;
  f.bcap = 4 + PAD;
  assert(air_valid(&f));
  AirLoopForward p;
  assert(air_loop_forward_plan(&f, &p));
  assert(p.head == PAD + 1 && p.pre == PAD);
  AirFunction w;
  assert(air_function_clone(&f, &w));
  assert(air_loop_forward_apply(&w, &p));
  assert(air_valid(&w) && w.nb == f.nb + 2);
  air_function_free(&w);
}

int main(void) {
  test_entry_versions();
  test_affine_expression();
  for(unsigned i=0;i<4;i++)test_affine_order(i);
  test_basic_and_negatives();
  test_large_cfg();
  puts("AIR loop forward: OK");
  return 0;
}
