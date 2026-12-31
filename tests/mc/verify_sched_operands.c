/* Standalone component test: build this TU, not libair or another sched.c.
 * Calls are real valid IR, but are production scheduling barriers. Calling
 * the collector in isolation exercises its wide-operand contract without
 * running a scheduler window across a call. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

/* Use real allocation except at an explicitly selected growth attempt. */
static unsigned alloc_to_fail;
static int reject_alloc(void) {
  return alloc_to_fail && --alloc_to_fail == 0;
}
static void *mc_malloc(size_t n) {
  return reject_alloc() ? NULL : malloc(n);
}
static void *mc_realloc(void *old, size_t n) {
  return reject_alloc() ? NULL : realloc(old, n);
}
#define malloc mc_malloc
#define realloc mc_realloc
#include "../../src/sched.c"
#undef realloc
#undef malloc

enum { SMALL_VALS = 170, VALS = 270, ARGS = 513 };

static void make_call(AirFunction *f, AirValue *v, AirBlock *b,
                      AirCall *call, AirCallArg *args, uint8_t *abi,
                      unsigned distinct, unsigned rotation) {
  v[0] = (AirValue){.op=AIR_ARG,.type=AIR_U64};
  v[1] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=0}; /* SysV AL */
  v[2] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=2u*distinct};
  for (unsigned i = 3; i < VALS-1; ++i)
    v[i] = (AirValue){.op=AIR_ADD,.type=AIR_U64,.a=i-1,.b=2};
  v[VALS-1] = (AirValue){.op=AIR_CALL,.type=AIR_U64,.a=0};
  args[0] = (AirCallArg){.val=2};
  for (unsigned j = 0; j < 2u*distinct; ++j)
    args[j+1] = (AirCallArg){.val=3u+(j+rotation)%distinct};
  *b = (AirBlock){.end=VALS,.exit=AIR_RET,.result=VALS-1};
  *call = (AirCall){.nargs=1u+2u*distinct,.is_vararg=1,.has_vargc_val=1,
                    .vargc_val=1,.vararg_fixed=1};
  *abi = 0;
  *f = (AirFunction){.v=v,.nv=VALS,.vcap=VALS,.block=b,.nb=1,.bcap=1,
    .calls=call,.ncalls=1,.callcap=1,.call_args=args,.ncall_args=call->nargs,.call_argcap=ARGS,
    .argc=1,.param_f64=abi,.is_aot=1};
  assert(air_valid(f));
  assert(classify_mem(f, &v[VALS-1]) == AIR_OP_MEM_BARRIER);
}

static unsigned expect_operand(unsigned *out, unsigned n, unsigned id,
                               unsigned lo, unsigned hi) {
  if (id >= lo && id < hi) out[n++] = id - lo;
  return n;
}

/* Each forced failure uses valid call IR. Retry the same input without
 * fault injection, checking first-occurrence order independently. */
static void check_growth_failures(void) {
  enum { W = 256, LO = 3, HI = LO + W, ROWS = 5 };
  AirFunction f;
  AirValue v[VALS];
  AirBlock b;
  AirCall call;
  AirCallArg args[ARGS];
  uint8_t abi;
  SchedOpBuf buf;
  SchedWinOps cache;
  make_call(&f,v,&b,&call,args,&abi,W,0);
  for (unsigned failure = 1; failure <= 3; ++failure) {
    op_buf_init(&buf);
    alloc_to_fail = failure;
    assert(!collect_window_ops(&f,VALS-1,LO,HI,&buf));
    unsigned prefix = 32u << (failure - 1);
    assert(alloc_to_fail == 0 && buf.n == prefix && buf.cap == prefix);
    for (unsigned j = 0; j < prefix; ++j) assert(buf.data[j] == j);
    assert(collect_window_ops(&f,VALS-1,LO,HI,&buf));
    assert(buf.n == W && buf.cap >= W);
    for (unsigned j = 0; j < W; ++j) assert(buf.data[j] == j);
    op_buf_free(&buf);
  }

  op_buf_init(&buf);
  win_ops_init(&cache);
  for (unsigned row = 0; row < ROWS; ++row) {
    make_call(&f,v,&b,&call,args,&abi,W,row);
    assert(collect_window_ops(&f,VALS-1,LO,HI,&buf));
    assert(buf.n == W);
    if (row == 2 || row == 4) {
      alloc_to_fail = 1;
      assert(!win_ops_record(&cache,row,&buf));
      assert(alloc_to_fail == 0 && cache.n == row * W && cache.cap == row * W);
    }
    assert(win_ops_record(&cache,row,&buf));
    for (unsigned i = 0; i <= row; ++i) {
      assert(cache.off[i] == W * i && cache.cnt[i] == W);
      for (unsigned j = 0; j < W; ++j)
        assert(cache.data[cache.off[i] + j] == (j+i)%W);
    }
  }
  assert(cache.n == ROWS * W);
  win_ops_free(&cache);
  op_buf_free(&buf);
  puts("scheduler operand buffer: ordinal 255 and five forced growth failures/retries PASS");
}

int main(void) {
  static const unsigned distincts[] = {29,30,31,32,33,64,96,129,160};
  static const unsigned windows[][2] = {{0,SMALL_VALS},{1,96},{2,49},{3,SMALL_VALS},{65,131}};
  enum { CASES=sizeof distincts / sizeof distincts[0] *
               sizeof windows / sizeof windows[0] * 2u };
  AirFunction f;
  AirValue v[VALS];
  AirBlock b;
  AirCall call;
  AirCallArg args[ARGS];
  uint8_t abi;
  SchedOpBuf buf;
  SchedWinOps cache;
  unsigned recorded[CASES][VALS];
  unsigned counts[CASES];
  unsigned row = 0, bytes = 0, total = 0;
  op_buf_init(&buf);
  win_ops_init(&cache);
  for (unsigned d = 0; d < AIR_ARRAY_COUNT(distincts); ++d) {
    unsigned distinct = distincts[d];
    for (unsigned k = 0; k < AIR_ARRAY_COUNT(windows); ++k) {
      unsigned lo = windows[k][0], hi = windows[k][1];
      for (unsigned pass = 0; pass < 2; ++pass) {
        unsigned rotation = pass ? distinct - 1u : 0u;
        make_call(&f,v,&b,&call,args,&abi,distinct,rotation);
        /* Independent unique-order oracle: the repeated second cycle is
           identical to the first, so include once only. */
        unsigned *expect = recorded[row], n = 0;
        n = expect_operand(expect,n,0,lo,hi); /* indirect target */
        n = expect_operand(expect,n,2,lo,hi); /* fixed argument */
        for (unsigned j = 0; j < distinct; ++j)
          n = expect_operand(expect,n,3u+(j+rotation)%distinct,lo,hi);
        n = expect_operand(expect,n,1,lo,hi); /* dynamic AL argument */
        counts[row] = n;
        assert(collect_window_ops(&f,VALS-1,lo,hi,&buf));
        assert(buf.n == n);
        for (unsigned j = 0; j < n; ++j) assert(buf.data[j] == expect[j]);
        total += n;
        assert(win_ops_record(&cache,row,&buf));
        row++;
      }
    }
  }
  /* Re-browse earlier rows only after several capacity changes. */
  assert(row == CASES && total > 2048u && cache.data != cache.stack);
  assert(cache.n == total && cache.cap >= total && buf.data != buf.stack);
  for (unsigned i = 0; i < row; ++i) {
    assert(cache.off[i] == bytes && cache.cnt[i] == counts[i]);
    for (unsigned j = 0; j < counts[i]; ++j)
      assert(cache.data[bytes+j] == recorded[i][j]);
    bytes += counts[i];
  }
  assert(bytes == total);
  win_ops_free(&cache);
  op_buf_free(&buf);
  assert(cache.data == cache.stack && cache.n == 0 && buf.data == buf.stack && buf.n == 0);
  printf("wide scheduler operand-cache component: %u legal call/window cases, %u packed entries\n",
         row,total);
  check_growth_failures();
  return 0;
}
