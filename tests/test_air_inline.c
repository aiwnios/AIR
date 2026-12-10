#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>

#include "air/block_inline.h"
#include "air/integer_lowering.h"
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#include <stdio.h>
#include <time.h>
#include "air/x64_layout.h"
#endif

static void test_leaf_proof(AirInlineLeaf *leaf) {
  AirValue values[] = {
    {.op=AIR_ARG},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},
    {.op=AIR_STORE,.aux=8,.a=1,.b=0},
    {.op=AIR_LOAD,.aux=8,.a=1},
    {.op=AIR_IMM,.imm=7},
    {.op=AIR_MUL,.a=3,.b=4},
  };
  AirBlock block = {.end=6,.exit=AIR_RET,.result=5};
  AirFunction f = {.v=values,.nv=6,.block=&block,.nb=1,.argc=1,.frame_size=8};
  assert(air_inline_extract(&f,leaf));
  assert(leaf->n == 3 && leaf->result == 2);
  assert(leaf->value[2].a == 0 && leaf->value[2].b == 1);
  AirInlineLeaf scratch;
  values[3].aux = 4;
  assert(!air_inline_extract(&f,&scratch));
  values[3].aux = 8;
  values[5].a = 1;
  assert(!air_inline_extract(&f,&scratch));
  values[5].a = 3;
  values[5].op = AIR_SDIV;
  assert(!air_inline_extract(&f,&scratch));
  values[5].op = AIR_MUL;
  f.frame_size = 0;
  assert(!air_inline_extract(&f,&scratch));
}

static void test_splice(const AirInlineLeaf *leaf) {
  AirValue values[] = {
    {.op=AIR_IMM,.imm=5},
    {.op=AIR_IMM,.imm=123},
    {.op=AIR_CALL,.a=1},
    {.op=AIR_IMM,.imm=456},
    {.op=AIR_CALL,.aux=1,.a=3},
    {.op=AIR_IMM,.imm=99},
  };
  AirBlock blocks[] = {
    {.end=5,.result=4,.target=1,.exit=AIR_JNZ},
    {.start=5,.end=6,.result=5,.exit=AIR_RET},
  };
  AirCall calls[] = {{.nargs=1},{.arg_start=1,.nargs=1,.has_vargc_val=1,.vargc_val=2}};
  AirCallArg args[] = {{.val=0},{.val=2}};
  AirFunction f = {.v=malloc(sizeof values),.nv=6,.vcap=6,.block=blocks,.nb=2,
                   .calls=calls,.ncalls=2,.call_args=args,.ncall_args=2};
  assert(f.v);
  memcpy(f.v, values, sizeof values);
  assert(air_valid(&f));
  assert(air_inline_splice(&f,0,2,leaf));
  assert(air_valid(&f));
  assert(f.nv == 8 && blocks[1].start == 7 && blocks[1].result == 7);
  assert(f.v[2].op == AIR_IMM && f.v[2].imm == 7);
  assert(f.v[3].op == AIR_MUL && f.v[3].a == 0 && f.v[3].b == 2);
  assert(f.v[4].op == AIR_COPY && f.v[4].a == 3);
  assert(f.v[6].op == AIR_CALL && f.v[6].a == 5 && blocks[0].result == 6);
  assert(calls[1].vargc_val == 4 && args[1].val == 4);
  AirAllocation a = {0};
  assert(air_optimize(&f,&a) && air_valid(&f));
  assert(f.v[3].op == AIR_IMM && f.v[3].imm == 35 && args[1].val == 3);
  free(a.last); free(a.reg); free(a.spill); free(f.v);
}

/* A constant argument to a tiny leaf becomes a literal only after inlining
 * and local folding. The bounded late revisit must see that new divisor. */
static void test_late_divisor(void) {
  AirValue values[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=2},
    {.op=AIR_CALL,.type=AIR_U64},
    {.op=AIR_UDIV,.type=AIR_U64,.a=0,.b=2},
  };
  const AirInlineLeaf leaf = {.n=3,.argc=1,.result=2,.value={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=9},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
  }};
  AirFunction f = {.v=malloc(sizeof values),.nv=4,.vcap=4,
    .block=malloc(sizeof(AirBlock)),.nb=1,.bcap=1,.argc=1,
    .calls=malloc(sizeof(AirCall)),.ncalls=1,.callcap=1,
    .call_args=malloc(sizeof(AirCallArg)),.ncall_args=1,.call_argcap=1};
  assert(f.v && f.block && f.calls && f.call_args);
  memcpy(f.v,values,sizeof values);
  f.block[0]=(AirBlock){.end=4,.exit=AIR_RET,.result=3};
  f.calls[0]=(AirCall){.nargs=1,.is_short=1};
  f.call_args[0]=(AirCallArg){.val=1};
  AirAllocation a={0};
  int changed;
  assert(air_lower_integers_owned_report(AIR_TARGET_X64_SYSV,&f,&changed) && !changed);
  assert(air_inline_splice(&f,0,2,&leaf));
  assert(air_optimize(&f,&a) && air_valid(&f));
  assert(f.v[f.v[f.block[0].result].b].imm==11);
  assert(air_lower_integers_owned_report(AIR_TARGET_X64_SYSV,&f,&changed) && changed);
  assert(air_optimize(&f,&a) && air_valid(&f));
  unsigned high_mul=0;
  for (unsigned i=0;i<f.nv;i++) if (a.last[i]) {
    assert(f.v[i].op!=AIR_UDIV && f.v[i].op!=AIR_CALL);
    high_mul+=f.v[i].op==AIR_UMULHI;
  }
  assert(high_mul==1);
  free(a.last); free(a.reg); free(a.spill);
  air_free_integer_copy(&f);
}

#if defined(__linux__) && defined(__x86_64__)
typedef struct { void *p; size_t len; } InlineCode;
static InlineCode build_native(AirFunction *f) {
  AirAllocation a = {0};
  X64Layout layout = {0};
  X64Stream code = {0};
  AirOffsets off = {0};
  assert(air_valid(f) && air_optimize(f,&a));
  assert(x64_allocate(f,&a,&layout) && x64_generate(f,&a,&layout,&off,&code));
  void *p = mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p != MAP_FAILED);
  memcpy(p,code.bytes,code.len);
  assert(!mprotect(p,code.len,PROT_READ|PROT_EXEC));
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
  free(layout.arg_is_reg); free(layout.arg_loc);
  free(off.value); free(off.end); free(off.block); free(off.blob_refs);
  free(off.laddr_refs); free(code.bytes);
  return (InlineCode){p,code.len};
}

static uint64_t inline_time_ns(void) {
  struct timespec t;
  assert(!clock_gettime(CLOCK_MONOTONIC, &t));
  return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (unsigned)t.tv_nsec;
}

typedef uint64_t (*InlineFn)(uint64_t);
static double inline_trial(InlineFn fn, uint64_t *checksum) {
  uint64_t sum = 0, start = inline_time_ns();
  for (uint64_t i=0; i<20000000; i++) sum += fn(i);
  uint64_t elapsed = inline_time_ns() - start;
  *checksum = sum;
  return elapsed / 1000000.0;
}

static void test_native(void) {
  AirValue callee_values[] = {{.op=AIR_ARG},{.op=AIR_IMM,.imm=7},
                              {.op=AIR_MUL,.a=0,.b=1}};
  AirBlock callee_block = {.end=3,.exit=AIR_RET,.result=2};
  uint8_t abi_arg = 0;
  AirFunction callee = {.v=callee_values,.nv=3,.nb=1,.block=&callee_block,
                        .argc=1,.param_f64=&abi_arg};
  AirInlineLeaf leaf;
  assert(air_inline_extract(&callee,&leaf));
  InlineCode target = build_native(&callee);
  AirValue values[] = {{.op=AIR_ARG},
                       {.op=AIR_IMM,.imm=(uint64_t)(uintptr_t)target.p},
                       {.op=AIR_CALL,.a=1},
                       {.op=AIR_IMM,.imm=5},
                       {.op=AIR_ADD,.a=2,.b=3}};
  AirBlock block = {.end=5,.exit=AIR_RET,.result=4};
  AirCall call = {.nargs=1};
  AirCallArg arg = {.val=0};
  AirFunction caller = {.v=malloc(sizeof values),.nv=5,.vcap=5,.nb=1,.block=&block,
                        .argc=1,.param_f64=&abi_arg,.calls=&call,.ncalls=1,
                        .call_args=&arg,.ncall_args=1};
  assert(caller.v);
  memcpy(caller.v,values,sizeof values);
  InlineCode direct = build_native(&caller);
  assert(air_inline_splice(&caller,0,2,&leaf));
  InlineCode inlined = build_native(&caller);
  typedef uint64_t (*Fn)(uint64_t);
  Fn before = (Fn)direct.p, after = (Fn)inlined.p;
  for (uint64_t i=0; i<10000; i++) {
    uint64_t x = i * UINT64_C(0x9e3779b97f4a7c15);
    assert(before(x) == x*7+5);
    assert(after(x) == x*7+5);
  }
  assert(inlined.len < direct.len);
  if (getenv("AIWN_TEST_INLINE_TIMINGS")) {
    printf("x64 caller bytes: direct=%zu inline=%zu\n",direct.len,inlined.len);
    for (unsigned j=0; j<7; j++) {
      uint64_t a,b; double x,y;
      if (j % 2) { y=inline_trial(after,&b); x=inline_trial(before,&a); }
      else { x=inline_trial(before,&a); y=inline_trial(after,&b); }
      assert(a == b);
      printf("pair %u direct %.3f ms inline %.3f ms\n",j+1,x,y);
    }
  }

  assert(!munmap(direct.p,direct.len));
  assert(!munmap(inlined.p,inlined.len));
  assert(!munmap(target.p,target.len));
  free(caller.v);
}
#endif

int main(void) {
  AirInlineLeaf leaf;
  test_leaf_proof(&leaf);
  test_splice(&leaf);
  test_late_divisor();
#if defined(__linux__) && defined(__x86_64__)
  test_native();
#endif
  return 0;
}
