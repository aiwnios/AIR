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

/* A two-branch clamp, with entry argument homing and a dead epilogue.
 * Repeated arguments and literals still fit the old eight-value budget. */
static void clamp_body(AirFunction *f, AirValue *v, AirBlock *b, uint8_t *abi) {
  const AirValue values[] = {
    {.op=AIR_ARG,.type=AIR_I64},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},
    {.op=AIR_STORE,.aux=8,.a=1,.b=0},
    {.op=AIR_IMM,.type=AIR_I64,.imm=3},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_SLT,.a=0,.b=3},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},
    {.op=AIR_LOAD,.type=AIR_I64,.aux=8,.a=5},
    {.op=AIR_IMM,.type=AIR_I64,.imm=19},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_SGT,.a=6,.b=7},
    {.op=AIR_ARG,.type=AIR_I64},
    {.op=AIR_IMM,.type=AIR_I64,.imm=19},
    {.op=AIR_IMM,.type=AIR_I64,.imm=3},
  };
  const AirBlock blocks[] = {
    {.end=5,.exit=AIR_JNZ,.result=4,.target=4},
    {.start=5,.end=9,.exit=AIR_JNZ,.result=8,.target=3},
    {.start=9,.end=10,.exit=AIR_RET,.result=9},
    {.start=10,.end=11,.exit=AIR_RET,.result=10},
    {.start=11,.end=12,.exit=AIR_RET,.result=11},
    {.start=12,.end=12,.exit=AIR_TRAP},
  };
  memcpy(v, values, sizeof values);
  memcpy(b, blocks, sizeof blocks);
  *f = (AirFunction){.v=v,.nv=12,.block=b,.nb=6,.argc=1,.frame_size=8,
                     .param_f64=abi};
}

static void test_return_tree(void) {
  AirValue v[12];
  AirBlock b[6];
  AirFunction f;
  AirInlineLeaf leaf, scratch;
  uint8_t abi=0;
  clamp_body(&f,v,b,&abi);
  assert(air_valid(&f) && air_inline_extract(&f,&leaf));
  assert(leaf.n == 7);
  assert(leaf.value[leaf.result].op == AIR_SELECT);
  assert(leaf.value[leaf.value[leaf.result].c].op == AIR_SELECT);

  b[0].target=0; /* Backedge. */
  assert(air_valid(&f) && !air_inline_extract(&f,&scratch));
  b[0].target=4;
  b[2].exit=AIR_JMP; b[2].target=3; /* Two paths share an exit. */
  assert(air_valid(&f) && !air_inline_extract(&f,&scratch));
  b[2].exit=AIR_RET;
  b[3].exit=AIR_TRAP; /* A taken trap cannot become a select. */
  assert(!air_inline_extract(&f,&scratch));
  b[3].exit=AIR_RET;
  v[11].type=AIR_U64; /* Select arms must have the same type. */
  assert(!air_inline_extract(&f,&scratch));
  v[11].type=AIR_I64;
  v[8]=(AirValue){.op=AIR_SDIV,.a=6,.b=7};
  assert(air_valid(&f) && !air_inline_extract(&f,&scratch));
  v[8]=(AirValue){.op=AIR_MEMCHR,.type=AIR_U64,.a=5,.b=5,.c=5};
  assert(air_valid(&f) && !air_inline_extract(&f,&scratch));
  v[8]=(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_SGT,.a=6,.b=7};
  v[5].imm=(uint64_t)-16; /* Unknown/uninitialized home in one arm. */
  assert(!air_inline_extract(&f,&scratch));
}

static void test_dead_template_values(void) {
  /* Eight unused pure definitions must not hide a tiny live branch. */
  AirValue v[11]={{.op=AIR_ARG}};
  for (unsigned i=1;i<9;i++)
    v[i]=(AirValue){.op=AIR_NEG,.a=i-1};
  v[9]=(AirValue){.op=AIR_IMM,.imm=11};
  v[10]=(AirValue){.op=AIR_IMM,.imm=22};
  AirBlock b[] = {
    {.end=9,.exit=AIR_JNZ,.result=0,.target=2},
    {.start=9,.end=10,.exit=AIR_RET,.result=9},
    {.start=10,.end=11,.exit=AIR_RET,.result=10},
  };
  AirFunction f={.v=v,.nv=11,.nb=3,.block=b,.argc=1};
  AirInlineLeaf leaf;
  assert(air_inline_extract(&f,&leaf) && leaf.n==4);
  v[8]=(AirValue){.op=AIR_SDIV,.a=7,.b=0};
  assert(air_valid(&f) && !air_inline_extract(&f,&leaf));
}

/* Keep a snapshot of a virtual local across a second assignment. The
 * pre-SSA callee and the caller are independently optimized after splice. */
static void word_temp_body(AirFunction *f, AirValue *v, AirBlock *b,
                           AirVar *var, uint8_t abi[2]) {
  const AirValue values[]={
    {.op=AIR_ARG,.type=AIR_U64}, {.op=AIR_IMM,.type=AIR_U64,.imm=7},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_VSET,.type=AIR_U64,.a=2}, {.op=AIR_VGET,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1}, {.op=AIR_XOR,.type=AIR_U64,.a=4,.b=5},
    {.op=AIR_VSET,.type=AIR_U64,.a=6}, {.op=AIR_VGET,.type=AIR_U64},
    {.op=AIR_XOR,.type=AIR_U64,.a=8,.b=4}
  };
  memcpy(v,values,sizeof values);
  *b=(AirBlock){.end=10,.exit=AIR_RET,.result=9};
  *var=(AirVar){.type=AIR_U64};
  *f=(AirFunction){.v=v,.nv=10,.block=b,.nb=1,.vars=var,.nvars=1,
                   .argc=2,.param_f64=abi};
}

static void test_word_temp_proof(void) {
  AirFunction f; AirValue v[10]; AirBlock b[2]; AirVar var; AirInlineLeaf leaf;
  uint8_t abi[2]={0};
  word_temp_body(&f,v,b,&var,abi);
  assert(air_valid(&f) && air_inline_extract(&f,&leaf) && leaf.n==6);
  { AirInlineLeaf strict; assert(!air_inline_extract_call_free(&f,&strict)); }
  assert(leaf.value[5].op==AIR_XOR && leaf.value[5].a==4 && leaf.value[5].b==2);
  /* The new allowance is private scalar dataflow, not general effects,
   * arbitrary control flow or a reinterpretation of argument-passing ABI. */
  v[2]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8};
  assert(air_valid(&f) && !air_inline_extract(&f,&leaf));
  word_temp_body(&f,v,b,&var,abi); v[8].type=AIR_I64;
  assert(air_valid(&f) && !air_inline_extract(&f,&leaf));
  word_temp_body(&f,v,b,&var,abi); v[2].op=AIR_UDIV;
  assert(air_valid(&f) && !air_inline_extract(&f,&leaf));
  word_temp_body(&f,v,b,&var,abi); b[1]=(AirBlock){.start=10,.end=10,.exit=AIR_TRAP}; f.nb=2;
  assert(air_valid(&f) && !air_inline_extract(&f,&leaf));
  word_temp_body(&f,v,b,&var,abi); AirStackArg aggregates[2]={{.size=8,.align=8},{0}};
  f.param_stack=aggregates;
  assert(air_valid(&f) && !air_inline_extract(&f,&leaf));
}

static void test_narrow_return_tree(void) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I8},
    {.op=AIR_IMM,.type=AIR_I8,.imm=0},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_SLT,.a=0,.b=1},
    {.op=AIR_ARG,.type=AIR_I8},
    {.op=AIR_IMM,.type=AIR_I8,.imm=0},
  };
  AirBlock b[] = {
    {.end=3,.exit=AIR_JNZ,.result=2,.target=2},
    {.start=3,.end=4,.exit=AIR_RET,.result=3},
    {.start=4,.end=5,.exit=AIR_RET,.result=4},
  };
  AirFunction f={.v=v,.nv=5,.block=b,.nb=3,.argc=1};
  AirInlineLeaf leaf;
  assert(air_inline_extract(&f,&leaf));
  assert(leaf.value[leaf.result].type==AIR_I8);
  AirValue cv[16] = {{.op=AIR_ARG,.type=AIR_U8},{.op=AIR_CALL,.type=AIR_I8}};
  AirBlock cb={.end=2,.exit=AIR_RET,.result=1};
  AirCall call={.nargs=1,.is_short=1};
  AirCallArg ca={.val=0};
  AirFunction caller={.v=cv,.nv=2,.vcap=16,.block=&cb,.nb=1,.argc=1,
                      .calls=&call,.ncalls=1,.call_args=&ca,.ncall_args=1};
  assert(!air_inline_splice(&caller,0,1,&leaf));
  assert(caller.nv==2 && cv[1].op==AIR_CALL);
  cv[0].type=AIR_I8;
  assert(air_inline_splice(&caller,0,1,&leaf) && air_valid(&caller));
  assert(cv[cb.result].type==AIR_I8 && cv[cv[cb.result].a].op==AIR_SELECT);
}

static void test_reference_leaf(void) {
  /* The argument is homed, as in HolyC; the second load reads a field. */
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},
    {.op=AIR_STORE,.aux=8,.a=1,.b=0},
    {.op=AIR_LOAD,.type=AIR_U64,.aux=8,.a=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=4},
    {.op=AIR_ADD,.type=AIR_U64,.a=3,.b=4},
    {.op=AIR_LOAD,.type=AIR_I64,.aux=4|16,.a=5},
  };
  AirBlock b[] = {
    {.end=7,.exit=AIR_RET,.result=6},
    {.start=7,.end=7,.exit=AIR_TRAP},
  };
  AirFunction f={.v=v,.nv=7,.block=b,.nb=2,.argc=1,.frame_size=8};
  AirInlineLeaf leaf, other;
  assert(air_inline_extract(&f,&leaf));
  assert(leaf.n==4 && leaf.value[3].op==AIR_LOAD && leaf.value[3].aux==(4|16));
  v[6].aux=4;
  assert(air_inline_extract(&f,&other));
  assert(!air_inline_same_template(&leaf,&other));
  v[6].aux=4|16;
  b[0].exit=AIR_JNZ; b[0].target=1;
  assert(!air_inline_extract(&f,&other));
  b[0].exit=AIR_RET;
  v[6].a=4; /* Absolute address, not tied to an argument. */
  assert(!air_inline_extract(&f,&other));
  v[6].a=5;
  v[6].op=AIR_STORE; v[6].b=3;
  assert(!air_inline_extract(&f,&other));

  /* An unused return value does not license deleting the read. */
  AirValue cv[16] = {{.op=AIR_ARG,.type=AIR_U64},{.op=AIR_CALL},
                     {.op=AIR_IMM,.imm=42}};
  AirBlock cb={.end=3,.exit=AIR_RET,.result=2};
  AirCall call={.nargs=1,.is_short=1};
  AirCallArg ca={.val=0};
  uint8_t abi=0;
  AirFunction caller={.v=cv,.nv=3,.vcap=16,.block=&cb,.nb=1,.argc=1,
                      .param_f64=&abi,.calls=&call,.ncalls=1,
                      .call_args=&ca,.ncall_args=1};
  assert(air_inline_splice(&caller,0,1,&leaf) && air_valid(&caller));
  AirAllocation a={0};
  assert(air_optimize(&caller,&a) && a.last[3] && cv[3].op==AIR_LOAD);
#if defined(__linux__) && defined(__x86_64__)
  /* Now return the loaded field and exercise signed width and mutability. */
  cb.result=3;
  X64Layout l={0};
  AirOffsets off={0};
  X64Stream code={0};
  assert(air_optimize(&caller,&a) && x64_allocate(&caller,&a,&l));
  assert(x64_generate(&caller,&a,&l,&off,&code));
  void *page=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED);
  memcpy(page,code.bytes,code.len);
  assert(!mprotect(page,code.len,PROT_READ|PROT_EXEC));
  int64_t (*read_field)(int32_t *)=page;
  int32_t data[2]={17,-42};
  assert(read_field(data)==-42);
  data[1]=123;
  assert(read_field(data)==123);
  munmap(page,code.len);
  free(l.arg_is_reg); free(l.arg_loc);
  free(a.var_reg); free(a.var_slot);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs); free(code.bytes);
#endif
  free(a.last); free(a.reg); free(a.spill);
}

static void test_template_identity(const AirInlineLeaf *leaf) {
  AirInlineLeaf other=*leaf;
  assert(air_inline_same_template(leaf,&other));
  other.value[1].line++;
  other.value[1].a=25; /* Not an operand of IMM. */
  assert(air_inline_same_template(leaf,&other));
  other.value[1].imm++;
  assert(!air_inline_same_template(leaf,&other));
  other=*leaf;
  other.value[2].b=0;
  assert(!air_inline_same_template(leaf,&other));
  other=*leaf;
  other.value[0].type=AIR_U64;
  assert(!air_inline_same_template(leaf,&other));
  other=*leaf;
  other.argc++;
  assert(!air_inline_same_template(leaf,&other));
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

/* Splicing can eliminate every CALL instruction without pruning the
 * descriptor array. Only the explicitly call-free extraction admits that
 * shape, and even an unreachable actual call still vetoes it. */
static void test_spliced_leaf(const AirInlineLeaf *callee) {
  AirCall call = {.nargs=1,.is_short=1};
  AirCallArg arg = {.val=0};
  AirValue *v = calloc(8, sizeof *v);
  assert(v);
  v[0] = (AirValue){.op=AIR_ARG};
  v[1] = (AirValue){.op=AIR_SHORT_ADDR};
  v[2] = (AirValue){.op=AIR_CALL};
  AirBlock b[2] = {{.end=3,.exit=AIR_RET,.result=2}};
  AirFunction f = {.v=v,.nv=3,.vcap=8,.block=b,.nb=1,.argc=1,
                   .calls=&call,.ncalls=1,.call_args=&arg,.ncall_args=1};
  AirInlineLeaf wrapper;
  assert(!air_inline_extract_call_free(&f, &wrapper));
  assert(air_inline_splice(&f, 0, 2, callee) && f.ncalls == 1);
  assert(!air_inline_extract(&f, &wrapper));
  assert(air_inline_extract_call_free(&f, &wrapper));
  unsigned result = b[0].result;
  b[0].result = 1;   /* A visible relocation is not a portable template. */
  assert(air_valid(&f) && !air_inline_extract_call_free(&f, &wrapper));
  b[0].result = result;
  assert(f.nv+2 <= f.vcap);
  b[1] = (AirBlock){.start=f.nv,.end=f.nv+2,.exit=AIR_TRAP};
  arg.val = f.nv;
  f.v[f.nv++] = (AirValue){.op=AIR_ARG};
  f.v[f.nv++] = (AirValue){.op=AIR_CALL};
  f.nb = 2;
  assert(air_valid(&f) && !air_inline_extract_call_free(&f, &wrapper));
  free(f.v);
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

static void test_early_divisor_and_predicate(void) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=3},
    {.op=AIR_IMM,.type=AIR_U64,.imm=4},
    {.op=AIR_ADD,.type=AIR_U64,.a=1,.b=2},
    {.op=AIR_COPY,.type=AIR_U64,.a=3},
    {.op=AIR_UDIV,.type=AIR_U64,.a=0,.b=4},
    {.op=AIR_IMM,.type=AIR_U64},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_EQ,.a=5,.b=6},
    {.op=AIR_ADD,.type=AIR_U64,.a=5,.b=7},
  };
  AirBlock b={.end=6,.exit=AIR_RET,.result=5};
  AirFunction f={.v=v,.nv=6,.block=&b,.nb=1,.argc=1}, out;
  assert(air_valid(&f) && air_needs_integer_lowering(&f));
  assert(air_lower_integer_copy(AIR_TARGET_X64_SYSV,&f,&out) && air_valid(&out));
  unsigned recip=0;
  for (unsigned i=0;i<out.nv;i++) {
    assert(out.v[i].op!=AIR_UDIV);
    recip+=out.v[i].op==AIR_UMULHI;
  }
  assert(recip==1);
  air_free_integer_copy(&out);

  v[3].op=AIR_SUB; v[2].imm=3; /* x / (3 - 3) must still trap. */
  assert(!air_needs_integer_lowering(&f));
  v[3].op=AIR_ADD; v[2].imm=4;
  v[5].op=AIR_UMOD;
  for (unsigned exact=0;exact<2;exact++) {
    b.end=f.nv=8+exact; b.result=7+exact;
    assert(air_valid(&f) && air_needs_integer_lowering(&f));
    assert(air_lower_integer_copy(AIR_TARGET_X64_SYSV,&f,&out) && air_valid(&out));
    recip=0;
    for (unsigned i=0;i<out.nv;i++) recip+=out.v[i].op==AIR_UMULHI;
    assert(recip==exact); /* No full remainder if only the predicate reads it. */
    air_free_integer_copy(&out);
  }
  b.end=f.nv=8; b.result=5;
  assert(air_lower_integer_copy(AIR_TARGET_X64_SYSV,&f,&out) && air_valid(&out));
  recip=0;
  for (unsigned i=0;i<out.nv;i++) recip+=out.v[i].op==AIR_UMULHI;
  assert(recip==1); /* Terminator uses count, even with a predicate present. */
  air_free_integer_copy(&out);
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

/* Direct C oracle. All arithmetic is unsigned, including at UINT64_MAX. */
static uint64_t word_temp_reference(uint64_t x,uint64_t m,int multiply) {
  uint64_t t=x+7, old=t;
  t=multiply?old*m:old^m;
  return t^old;
}

static void test_native_word_temps(int multiply) {
  AirFunction callee; AirValue v[10]; AirBlock block; AirVar var;
  uint8_t abi[2]={0}; AirInlineLeaf leaf;
  word_temp_body(&callee,v,&block,&var,abi);
  if (multiply) v[6].op=AIR_MUL;
  assert(air_inline_extract(&callee,&leaf));
  InlineCode target=build_native(&callee);
  AirValue cv[16]={{.op=AIR_ARG,.type=AIR_U64},{.op=AIR_ARG,.type=AIR_U64,.imm=1},
                    {.op=AIR_IMM,.type=AIR_U64,.imm=(uintptr_t)target.p},
                    {.op=AIR_CALL,.type=AIR_U64,.a=2},
                    {.op=AIR_XOR,.type=AIR_U64,.a=3,.b=1}};
  AirBlock cb={.end=5,.exit=AIR_RET,.result=4}; AirCall call={.nargs=2};
  AirCallArg args[2]={{.val=0},{.val=1}};
  AirFunction caller={.v=cv,.nv=5,.vcap=16,.block=&cb,.nb=1,.argc=2,.param_f64=abi,
                      .calls=&call,.ncalls=1,.call_args=args,.ncall_args=2};
  /* Special ABI edges are not justified by this scalar template. */
  call.x64_ms_abi=1;
  assert(!air_inline_splice(&caller,0,3,&leaf));
  call.x64_ms_abi=0; args[0].on_stack=(AirStackArg){.size=8,.align=8};
  assert(!air_inline_splice(&caller,0,3,&leaf));
  args[0].on_stack=(AirStackArg){0};
  assert(caller.nv==5 && cv[3].op==AIR_CALL);
  /* Emit the unspliced control from an identical, independent input. */
  AirValue dv[16]; memcpy(dv,cv,sizeof cv); AirBlock db=cb;
  AirFunction control=caller; control.v=dv; control.block=&db;
  InlineCode direct=build_native(&control);
  assert(!air_inline_splice_guarded(&caller,0,3,&leaf,512,&caller,&caller,0,4));
  assert(air_inline_splice_guarded(&caller,0,3,&leaf,512,&caller,&callee,0,4));
  for(unsigned i=0;i<caller.nv;i++)
    assert(cv[i].op!=AIR_CALL && cv[i].op!=AIR_VSET && cv[i].op!=AIR_VGET);
  InlineCode inlined=build_native(&caller);
  if (!multiply) assert(cv[cb.result].op==AIR_IMM && !cv[cb.result].imm);
  assert(inlined.len<direct.len);
  uint64_t (*helper)(uint64_t,uint64_t)=target.p;
  uint64_t (*before)(uint64_t,uint64_t)=direct.p, (*after)(uint64_t,uint64_t)=inlined.p;
  const uint64_t x[]={0,1,7,UINT64_MAX,UINT64_MAX-6,UINT64_C(0x8000000000000000),
                      UINT64_C(0x55aa55aa55aa55aa)};
  for(unsigned i=0;i<sizeof x/sizeof *x;i++) for(unsigned j=0;j<sizeof x/sizeof *x;j++){
    uint64_t want=word_temp_reference(x[i],x[j],multiply);
    assert(helper(x[i],x[j])==want);
    assert(before(x[i],x[j])==(want^x[j]) && after(x[i],x[j])==(want^x[j]));
  }
  assert(!munmap(direct.p,direct.len)); assert(!munmap(inlined.p,inlined.len));
  assert(!munmap(target.p,target.len));
}

static void test_native_literal_choice(void) {
  /* No call/inlining: a regular if/else writes a local on either edge. */
  AirValue v[] = {
    {.op=AIR_ARG}, {.op=AIR_ARG,.imm=1},
    {.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_ULT,.a=0,.b=1},
    {.op=AIR_IMM,.imm=7}, {.op=AIR_VSET,.a=3},
    {.op=AIR_IMM,.imm=0}, {.op=AIR_VSET,.a=5},
    {.op=AIR_VGET},
  };
  AirBlock b[] = {
    {.end=3,.exit=AIR_JNZ,.result=2,.target=2},
    {.start=3,.end=5,.exit=AIR_JMP,.target=3},
    {.start=5,.end=7,.exit=AIR_NEXT},
    {.start=7,.end=8,.exit=AIR_RET,.result=7},
  };
  AirVar vars[]={{.type=AIR_I64}};
  uint8_t abi[2]={0};
  AirFunction f={.v=v,.nv=8,.block=b,.nb=4,.vars=vars,.nvars=1,
                 .argc=2,.param_f64=abi};
  InlineCode code=build_native(&f);
  uint64_t (*fn)(uint64_t,uint64_t)=(uint64_t (*)(uint64_t,uint64_t))code.p;
  for (uint64_t i=0;i<10000;i++) {
    uint64_t a=i*UINT64_C(0x9e3779b97f4a7c15), b=~a;
    assert(fn(a,b)==(a<b?0u:7u));
  }
  assert(fn(0,0)==7 && fn(0,1)==0 && fn(UINT64_MAX,0)==7);
  assert(!munmap(code.p,code.len));
}

static void test_native_clamp(void) {
  AirValue v[12];
  AirBlock b[6];
  AirFunction callee;
  AirInlineLeaf leaf;
  uint8_t abi=0;
  clamp_body(&callee,v,b,&abi);
  assert(air_inline_extract(&callee,&leaf));
  InlineCode target = build_native(&callee);
  AirValue values[] = {{.op=AIR_ARG},
                       {.op=AIR_IMM,.imm=(uint64_t)(uintptr_t)target.p},
                       {.op=AIR_CALL,.a=1}};
  AirBlock block = {.end=3,.exit=AIR_RET,.result=2};
  AirCall call = {.nargs=1};
  AirCallArg arg = {.val=0};
  AirFunction caller = {.v=malloc(sizeof values),.nv=3,.vcap=3,.nb=1,.block=&block,
                        .argc=1,.param_f64=&abi,.calls=&call,.ncalls=1,
                        .call_args=&arg,.ncall_args=1};
  assert(caller.v);
  memcpy(caller.v,values,sizeof values);
  InlineCode direct=build_native(&caller);
  assert(air_inline_splice(&caller,0,2,&leaf));
  InlineCode inlined=build_native(&caller);
  int64_t (*before)(int64_t)=(int64_t (*)(int64_t))direct.p;
  int64_t (*after)(int64_t)=(int64_t (*)(int64_t))inlined.p;
  const int64_t boundary[]={INT64_MIN,-1,0,2,3,4,18,19,20,INT64_MAX};
  for (size_t i=0;i<sizeof boundary/sizeof boundary[0];i++) {
    int64_t x=boundary[i], want=x<3?3:x>19?19:x;
    assert(before(x)==want && after(x)==want);
  }
  for (uint64_t i=0;i<10000;i++) {
    int64_t x=(int64_t)(i*UINT64_C(0x9e3779b97f4a7c15));
    assert(before(x)==after(x));
  }
  assert(!munmap(direct.p,direct.len));
  assert(!munmap(inlined.p,inlined.len));
  assert(!munmap(target.p,target.len));
  free(caller.v);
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

/* A divisor hidden behind a value-preserving ZEXT/SEXT is still a literal:
 * the lowering walk sees through extensions before selecting the opcode. */
static void test_extended_divisor(void) {
  const AirOp ext[] = {AIR_ZEXT, AIR_SEXT};
  for (unsigned k = 0; k < AIR_ARRAY_COUNT(ext); k++) {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=2},
      {.op=ext[k],.type=AIR_U64,.a=1,.aux=1},
      {.op=AIR_UDIV,.type=AIR_U64,.a=0,.b=2},
    };
    AirBlock b = {.end=4,.exit=AIR_RET,.result=3};
    AirFunction f = {.v=malloc(sizeof v),.nv=4,.vcap=4,
                     .block=malloc(sizeof(AirBlock)),.nb=1,.bcap=1,.argc=1};
    assert(f.v && f.block);
    memcpy(f.v,v,sizeof v);
    f.block[0]=b;
    int changed;
    assert(air_valid(&f));
    assert(air_lower_integers_owned_report(AIR_TARGET_X64_SYSV,&f,&changed) && changed);
    assert(air_valid(&f));
    assert(f.v[f.block[0].result].op==AIR_SHR);
    air_free_integer_copy(&f);
  }
  /* A newly visible non-power-of-two divisor keeps the native divide: the
   * reciprocal expansion is larger and is not enabled through extensions. */
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U8},
      {.op=AIR_IMM,.type=AIR_U8,.imm=10},
      {.op=AIR_ZEXT,.type=AIR_U8,.a=1,.aux=1},
      {.op=AIR_UDIV,.type=AIR_U8,.a=0,.b=2},
    };
    AirBlock b = {.end=4,.exit=AIR_RET,.result=3};
    AirFunction f = {.v=malloc(sizeof v),.nv=4,.vcap=4,
                     .block=malloc(sizeof(AirBlock)),.nb=1,.bcap=1,.argc=1};
    assert(f.v && f.block);
    memcpy(f.v,v,sizeof v);
    f.block[0]=b;
    assert(air_valid(&f));
    assert(air_lower_integers_owned(AIR_TARGET_X64_SYSV,&f));
    assert(air_valid(&f));
    assert(f.v[f.block[0].result].op==AIR_UDIV);
    air_free_integer_copy(&f);
  }
}

int main(void) {
  AirInlineLeaf leaf;
  test_leaf_proof(&leaf);
  test_template_identity(&leaf);
  test_reference_leaf();
  test_return_tree();
  test_narrow_return_tree();
  test_dead_template_values();
  test_word_temp_proof();
  test_splice(&leaf);
  test_spliced_leaf(&leaf);
  test_late_divisor();
  test_extended_divisor();
  test_early_divisor_and_predicate();
#if defined(__linux__) && defined(__x86_64__)
  test_native();
  test_native_clamp();
  test_native_word_temps(0);
  test_native_word_temps(1);
  test_native_literal_choice();
#endif
  return 0;
}
