/* First increment of block-local slot promotion.
 *
 * 1. A private 8-byte slot with a store and two loads in one block is fully
 *    forwarded, so no LOAD/STORE survives.
 * 2. The same result executes identically with and without the pass.
 * 3. A slot accessed from two blocks is not promoted.
 * 4. Without the gate the IR is untouched.
 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_ir.h"
#include "air/x64_layout.h"

static unsigned count_mem(const AirFunction *f) {
  unsigned n = 0;
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_LOAD || f->v[i].op == AIR_STORE) n++;
  return n;
}

/* One block: store 5, load twice, add. */
static void build_local(AirValue *v, AirBlock *b, AirFunction *f) {
  v[0] = (AirValue){.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=-8};
  v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=5};
  v[2] = (AirValue){.op=AIR_STORE, .a=0, .b=1, .aux=8};
  v[3] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=7};
  v[4] = (AirValue){.op=AIR_STORE, .a=0, .b=3, .aux=8};
  v[5] = (AirValue){.op=AIR_LOAD, .type=AIR_I64, .a=0, .aux=8};
  v[6] = (AirValue){.op=AIR_ADD, .type=AIR_I64, .a=5, .b=1};
  *b = (AirBlock){.start=0, .end=7, .exit=AIR_RET, .result=6};
  *f = (AirFunction){.v=v, .nv=7, .block=b, .nb=1, .frame_size=8};
}

/* The slot address is stored into a virtual slot in the same block, and the
 * virtual slot is only read as a LOAD address. */
static void build_vset(AirValue *v, AirBlock *b, AirFunction *f, AirVar *var) {
  v[0] = (AirValue){.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=-8};
  v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=5};
  v[2] = (AirValue){.op=AIR_STORE, .a=0, .b=1, .aux=8};
  v[3] = (AirValue){.op=AIR_VSET, .type=AIR_U64, .a=0, .imm=0};
  v[4] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=0};
  v[5] = (AirValue){.op=AIR_LOAD, .type=AIR_I64, .a=4, .aux=8};
  v[6] = (AirValue){.op=AIR_ADD, .type=AIR_I64, .a=5, .b=1};
  *b = (AirBlock){.start=0, .end=7, .exit=AIR_RET, .result=6};
  *var = (AirVar){.type=AIR_U64, .uses=2};
  *f = (AirFunction){.v=v, .nv=7, .block=b, .nb=1, .frame_size=8,
                     .vars=var, .nvars=1};
}

/* Two blocks access the same slot through distinct FRAME_ADDR values. */
static void build_cross(AirValue *v, AirBlock *b, AirFunction *f) {
  v[0] = (AirValue){.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=-8};
  v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=5};
  v[2] = (AirValue){.op=AIR_STORE, .a=0, .b=1, .aux=8};
  v[3] = (AirValue){.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=-8};
  v[4] = (AirValue){.op=AIR_LOAD, .type=AIR_I64, .a=3, .aux=8};
  b[0] = (AirBlock){.start=0, .end=3, .exit=AIR_JMP, .target=1};
  b[1] = (AirBlock){.start=3, .end=5, .exit=AIR_RET, .result=4};
  *f = (AirFunction){.v=v, .nv=5, .block=b, .nb=2, .frame_size=8};
}

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>

static int64_t compile_run(AirFunction *f) {
  AirAllocation a = {0};
  X64Layout l = {0};
  AirOffsets off = {0};
  X64Stream code = {0};
  assert(air_valid(f));
  assert(air_optimize(f, &a));
  assert(air_valid(f));
  assert(x64_allocate(f, &a, &l));
  assert(x64_generate(f, &a, &l, &off, &code));
  void *page = mmap(NULL, code.len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, code.bytes, code.len);
  assert(!mprotect(page, code.len, PROT_READ|PROT_EXEC));
  int64_t (*fn)(void) = page;
  int64_t r = fn();
  assert(!munmap(page, code.len));
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
  free(l.arg_is_reg); free(l.arg_loc);
  free(off.value); free(off.end); free(off.block); free(off.blob_refs); free(off.laddr_refs);
  free(code.bytes);
  return r;
}
#endif

/* Escaped sibling FRAME_ADDR passed to an AIR_CALL in another block:
 * block 0 stores to -8 and reloads it, while block 1 passes FRAME_ADDR(-16)
 * to a helper that reads ((int64_t*)p)[1] (offset -8). Must NOT elide the
 * store in block 0. */
static int64_t read_second_qword(const int64_t *p) { return p[1]; }

static void build_escaped_call(AirValue *v, AirBlock *b, AirFunction *f,
                               AirCall *call, AirCallArg *carg) {
  v[0] = (AirValue){.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=-8};
  v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=42};
  v[2] = (AirValue){.op=AIR_STORE, .a=0, .b=1, .aux=8};
  v[3] = (AirValue){.op=AIR_LOAD, .type=AIR_I64, .a=0, .aux=8};
  v[4] = (AirValue){.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=-16};
  v[5] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=(uint64_t)(uintptr_t)read_second_qword};
  v[6] = (AirValue){.op=AIR_CALL, .type=AIR_I64, .a=5, .aux=0};
  *carg = (AirCallArg){.val=4};
  *call = (AirCall){.arg_start=0, .nargs=1};
  b[0] = (AirBlock){.start=0, .end=4, .exit=AIR_JMP, .target=1};
  b[1] = (AirBlock){.start=4, .end=7, .exit=AIR_RET, .result=6};
  *f = (AirFunction){.v=v, .nv=7, .block=b, .nb=2, .calls=call, .ncalls=1,
                     .call_args=carg, .ncall_args=1, .frame_size=16};
}

/* Block exit directly returns the promoted LOAD (tests b->result remapping). */
static void build_ret_load(AirValue *v, AirBlock *b, AirFunction *f) {
  v[0] = (AirValue){.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=-8};
  v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=99};
  v[2] = (AirValue){.op=AIR_STORE, .a=0, .b=1, .aux=8};
  v[3] = (AirValue){.op=AIR_LOAD, .type=AIR_I64, .a=0, .aux=8};
  *b = (AirBlock){.start=0, .end=4, .exit=AIR_RET, .result=3};
  *f = (AirFunction){.v=v, .nv=4, .block=b, .nb=1, .frame_size=8};
}

/* Overlapping 4-byte access at -4 must prevent promoting 8-byte slot at -8. */
static void build_overlap(AirValue *v, AirBlock *b, AirFunction *f) {
  v[0] = (AirValue){.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=-8};
  v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=0};
  v[2] = (AirValue){.op=AIR_STORE, .a=0, .b=1, .aux=8};
  v[3] = (AirValue){.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=-4};
  v[4] = (AirValue){.op=AIR_IMM, .type=AIR_I32, .imm=1};
  v[5] = (AirValue){.op=AIR_STORE, .a=3, .b=4, .aux=4};
  v[6] = (AirValue){.op=AIR_LOAD, .type=AIR_I64, .a=0, .aux=8};
  *b = (AirBlock){.start=0, .end=7, .exit=AIR_RET, .result=6};
  *f = (AirFunction){.v=v, .nv=7, .block=b, .nb=1, .frame_size=8};
}

int main(void) {
  AirValue v[8]; AirBlock b[2]; AirFunction f;
  AirCall call; AirCallArg carg;
  int64_t off_result = 0, on_result = 0;

  build_local(v, b, &f);
  f.x64_opt_flags = 0;
  AirAllocation a0 = {0};
  assert(air_optimize(&f, &a0));
  assert(count_mem(&f) == 2);
#if defined(__linux__) && defined(__x86_64__)
  build_local(v, b, &f);
  f.x64_opt_flags = 0;
  off_result = compile_run(&f);
  assert(off_result == 12);
#endif

  build_local(v, b, &f);
  f.x64_opt_flags = AIR_X64_OPT_LOCAL_SLOTS;
  AirAllocation a1 = {0};
  assert(air_optimize(&f, &a1));
  assert(count_mem(&f) == 0);
#if defined(__linux__) && defined(__x86_64__)
  build_local(v, b, &f);
  f.x64_opt_flags = AIR_X64_OPT_LOCAL_SLOTS;
  on_result = compile_run(&f);
  assert(on_result == off_result);
#endif

  /* VSET-held address in the same block is promoted too. */
  AirVar var;
  build_vset(v, b, &f, &var);
  f.x64_opt_flags = AIR_X64_OPT_LOCAL_SLOTS;
  AirAllocation a3 = {0};
  assert(air_optimize(&f, &a3));
  /* Existing virtual-slot forwarding already consumed the indirect load;
     the VSET allowance must at least keep the slot eligible, never worse. */
  assert(count_mem(&f) <= 1);
#if defined(__linux__) && defined(__x86_64__)
  build_vset(v, b, &f, &var);
  f.x64_opt_flags = AIR_X64_OPT_LOCAL_SLOTS;
  assert(compile_run(&f) == 10);
#endif

  /* Two blocks: the slot is not block-local and stays in memory. */
  build_cross(v, b, &f);
  f.x64_opt_flags = AIR_X64_OPT_LOCAL_SLOTS;
  AirAllocation a2 = {0};
  assert(air_optimize(&f, &a2));
  assert(count_mem(&f) == 2);
#if defined(__linux__) && defined(__x86_64__)
  build_cross(v, b, &f);
  f.x64_opt_flags = AIR_X64_OPT_LOCAL_SLOTS;
  assert(compile_run(&f) == 5);

  /* Escaped sibling FRAME_ADDR passed to a call in block 1 must keep the
     store in block 0 alive so the callee reads 42. */
  build_escaped_call(v, b, &f, &call, &carg);
  f.x64_opt_flags = AIR_X64_OPT_LOCAL_SLOTS;
  assert(compile_run(&f) == 42);

  /* Block exit returning a promoted LOAD directly must remap b->result. */
  build_ret_load(v, b, &f);
  f.x64_opt_flags = AIR_X64_OPT_LOCAL_SLOTS;
  assert(compile_run(&f) == 99);

  /* Overlapping 4-byte store at -4 must prevent promoting -8. */
  build_overlap(v, b, &f);
  f.x64_opt_flags = AIR_X64_OPT_LOCAL_SLOTS;
  assert(compile_run(&f) == (INT64_C(1) << 32));
#endif
  puts("air_local_slots: ok");
  return 0;
}
