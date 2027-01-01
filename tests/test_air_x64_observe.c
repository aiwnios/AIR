/* Compile normally and with the observer. The callback sees the FINAL bytes;
 * the test compares even the resolved rel32 displacement byte-for-byte. */
#include "air/tier.h"
#include "air/block_ssa_ir.h"
#include "air/x64_observe.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                     \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
typedef struct {
  uint8_t bytes[1024];
  size_t size;
  unsigned calls;
} Result;
static void capture(void *ctx, const AirFunction *f, const AirAllocation *a,
                    int32_t vb, const unsigned *starts, const unsigned *terms,
                    const uint8_t *bytes, size_t size) {
  Result *r = ctx;
  (void)vb;
  CHECK(f->nb == 3 && f->block[0].exit == AIR_JNZ && a &&
        size <= sizeof r->bytes);
  CHECK(starts[0] <= terms[0] && terms[0] < starts[1] && starts[2] < size &&
        starts[1] >= 6);
  unsigned pc = starts[1] - 6;
  CHECK(bytes[pc] == 0x0f && (bytes[pc + 1] & 0xf0) == 0x80);
  int32_t rel;
  memcpy(&rel, bytes + pc + 2, 4);
  CHECK((int64_t)starts[1] + rel == starts[f->block[0].target]);
  memcpy(r->bytes, bytes, size);
  r->size = size;
  ++r->calls;
}
typedef struct { unsigned cfi,debug; } CloneSinks;
static void clone_cfi(void *ctx,size_t off,int reg,int delta) {
  (void)off;(void)reg;(void)delta;++((CloneSinks *)ctx)->cfi;
}
static void clone_debug(void *ctx,size_t off,unsigned id) {
  (void)off;(void)id;++((CloneSinks *)ctx)->debug;
}
/* Synchronous compile_copy retains live observers and ABI/PGO facts.
 * Provider rows belong to the input owner, not the deep-copied function. */
static void test_sync_clone_context(void) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_I64,.debug_location=1},
    {.op=AIR_IMM,.type=AIR_I64,.imm=10},
    {.op=AIR_VSET,.type=AIR_I64,.a=1,.imm=0},
    {.op=AIR_IMM,.type=AIR_I64,.imm=20},
    {.op=AIR_VSET,.type=AIR_I64,.a=3,.imm=1},
    {.op=AIR_IMM,.type=AIR_I64,.imm=30},
    {.op=AIR_VSET,.type=AIR_I64,.a=5,.imm=0},
    {.op=AIR_IMM,.type=AIR_I64,.imm=40},
    {.op=AIR_VSET,.type=AIR_I64,.a=7,.imm=1},
    {.op=AIR_VGET,.type=AIR_I64,.imm=0},
    {.op=AIR_VGET,.type=AIR_I64,.imm=1},
    {.op=AIR_ADD,.type=AIR_I64,.a=9,.b=10,.debug_location=2},
  };
  AirBlock b[]={
    {.end=1,.exit=AIR_JNZ,.result=0,.target=2},
    {.start=1,.end=5,.exit=AIR_JMP,.target=3},
    {.start=5,.end=9,.exit=AIR_NEXT},
    {.start=9,.end=12,.exit=AIR_RET,.result=11},
  };
  AirVar slots[2]={{.type=AIR_I64},{.type=AIR_I64}};
  uint8_t pf=0;uint32_t counts[]={100,40,60,100};uint16_t prob[]={39321,0,0,0};
  AirAbiProfile abi;air_abi_profile_init_preset(AIR_ABI_SYSV,&abi);
  AirX64OptStats stats={0};CloneSinks sinks={0};
  AirFunction f={.v=v,.nv=12,.block=b,.nb=4,.vars=slots,.nvars=2,
    .param_f64=&pf,.argc=1,.is_aot=1,.abi_profile=&abi,
    .block_counts=counts,.branch_prob=prob,.x64_opt_stats=&stats,
    .x64_cfi=clone_cfi,.x64_cfi_context=&sinks,.x64_debug=clone_debug,.x64_debug_context=&sinks};
  AirMachineCode ref={0},with_lease={0};
  CHECK(air_compile_copy(AIR_TARGET_X64_SYSV,&f,&ref));
  CHECK(sinks.cfi && sinks.debug);
  CloneSinks expected=sinks;sinks=(CloneSinks){0};
  /* Same-shape live rows, but without an ownership transfer. */
  uint64_t rows[5][4]={{0}},interf[2][4]={{0}};
  rows[4][0]=3;interf[0][0]=2;interf[1][0]=1;
  f.precomputed_ssa=rows;f.precomputed_ssa_nb=4;f.precomputed_ssa_nv=2;
  f.precomputed_interf=interf;f.precomputed_interf_nv=2;
  AirSsa ssa={0};AirSsaBuildPending pending={0};
  AirFunction provider=f;
  provider.x64_cfi=NULL;provider.x64_cfi_context=NULL;
  provider.x64_debug=NULL;provider.x64_debug_context=NULL;
  provider.block_counts=NULL;provider.branch_prob=NULL;
  CHECK(air_ssa_build_prepare(&provider,NULL,&ssa,&pending));
  CHECK(pending.placed_by_provider && ssa.nphis==2);
  air_ssa_build_abort(&pending);
  /* Canonical SSA is actually admitted in this provider view. Expired
   * rows must not be dereferenced by a new synchronous clone owner. */
  provider.precomputed_ssa=NULL;provider.precomputed_interf=NULL;
  AirMachineCode clean={0},expired={0};
  CHECK(air_compile_copy(AIR_TARGET_X64_SYSV,&provider,&clean));
  provider.precomputed_ssa=(const void *)(uintptr_t)1;
  provider.precomputed_interf=(const void *)(uintptr_t)1;
  CHECK(air_compile_copy(AIR_TARGET_X64_SYSV,&provider,&expired));
  CHECK(clean.size==expired.size && !memcmp(clean.bytes,expired.bytes,clean.size));
  air_machine_code_dispose(&clean);air_machine_code_dispose(&expired);
  CHECK(air_compile_copy(AIR_TARGET_X64_SYSV,&f,&with_lease));
  CHECK(sinks.cfi==expected.cfi && sinks.debug==expected.debug);
  CHECK(ref.size==with_lease.size && !memcmp(ref.bytes,with_lease.bytes,ref.size));
  CHECK(f.precomputed_ssa==rows && f.precomputed_interf==interf && rows[4][0]==3);
  CHECK(f.block_counts==counts && f.abi_profile==&abi);
  air_machine_code_dispose(&ref);air_machine_code_dispose(&with_lease);
}
int main(void) {
  AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_I64},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 19},
      {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 1, .aux = AIR_CC_EQ},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 7},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 11}};
  AirBlock b[] = {
      {.start = 0, .end = 3, .exit = AIR_JNZ, .result = 2, .target = 2},
      {.start = 3, .end = 4, .exit = AIR_RET, .result = 3},
      {.start = 4, .end = 5, .exit = AIR_RET, .result = 4}};
  uint8_t param = 0;
  AirFunction f = {.v = v,
                   .nv = 5,
                   .vcap = 5,
                   .block = b,
                   .nb = 3,
                   .bcap = 3,
                   .param_f64 = &param,
                   .argc = 1,
                   .param_cap = 1};
  AirMachineCode ref = {0}, seen = {0};
  AirFunction owned = {0};
  Result result = {0};
  CHECK(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &ref));
  CHECK(air_function_clone(&f, &owned));
  CHECK(air_compile_x64_observed(AIR_TARGET_X64_SYSV, &owned, &seen, NULL, NULL,
                                 capture, &result));
  CHECK(!owned.x64_opt_stats && result.calls == 1 && seen.size == result.size &&
        seen.size == ref.size);
  CHECK(!memcmp(seen.bytes, ref.bytes, ref.size) &&
        !memcmp(ref.bytes, result.bytes, ref.size));
  air_machine_code_dispose(&seen);
  air_machine_code_dispose(&ref);
  air_function_free(&owned);
  test_sync_clone_context();
  puts("observed allocation, fused Jcc, target and bytes match baseline");
  return 0;
}
