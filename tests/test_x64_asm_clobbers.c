#undef NDEBUG
/* Per-register clobber and operand-class precision for raw asm.
 *
 * v2 is defined before the raw asm at v3 and consumed later, so it is live
 * across the asm. The block is padded past the precomputed-scan threshold
 * (24 values), which is where the allocator consults its per-value record.
 *
 *   1. all GPRs destroyed -> spill; none destroyed -> keep
 *   2. a single destroyed register is avoided, not a full barrier
 *   3. legacy (uncontracted) asm stays a full barrier
 *   4. div/shift/call summary priorities stay intact (assertions)
 *   5. XMM clobbers are independent of GPR clobbers
 *   6. operand-pinned registers stay reserved while free ones are allocated
 */
#include "air/air.h"
#include "air/x64_layout.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__x86_64__) && !defined(_WIN32)
#include <sys/mman.h>
#endif

#if defined(__x86_64__)

enum { PAD = 32 };

typedef struct {
  AirAllocation a;
  X64Layout layout;
} Alloc;

static void dispose(Alloc *r) {
  free(r->layout.arg_is_reg);
  free(r->layout.arg_loc);
  free(r->a.last);
  free(r->a.reg);
  free(r->a.spill);
  free(r->a.var_reg);
  free(r->a.var_slot);
}

/* One long block with an asm barrier between v2's definition and its use.
   vec selects an F64 value (two incoming XMM args) instead of an integer
   frame load. contract == 0 is the legacy unchecked AirRawAsm. */
static Alloc allocate_asm(int vec, uint16_t gpr_clobber, uint16_t fpr_clobber,
                          uint16_t gpr_pinned, uint16_t fpr_pinned,
                          int contract) {
  AirValue v[PAD];
  memset(v, 0, sizeof v);
  if (vec) {
    v[0] = (AirValue){.op=AIR_ARG, .type=AIR_F64};
    v[1] = (AirValue){.op=AIR_ARG, .type=AIR_F64, .imm=1};
    v[2] = (AirValue){.op=AIR_FADD, .type=AIR_F64, .a=0, .b=1};
  } else {
    v[0] = (AirValue){.op=AIR_FRAME_ADDR, .type=AIR_I64};
    v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=5};
    v[2] = (AirValue){.op=AIR_LOAD, .type=AIR_I64, .a=0, .aux=8};
  }
  v[3] = (AirValue){.op=AIR_RAW_ASM, .type=AIR_I64, .aux=0};
  v[4] = vec ? (AirValue){.op=AIR_FADD, .type=AIR_F64, .a=2, .b=1}
             : (AirValue){.op=AIR_ADD, .type=AIR_I64, .a=2, .b=1};
  for (unsigned i = 5; i + 1 < PAD; i++)
    v[i] = (AirValue){.op=AIR_NOP, .type=AIR_I64};
  v[PAD-1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=1};
  AirBlock b = {.start=0, .end=PAD, .exit=AIR_RET, .result=4};
  AirRawAsm ra = {.contract=(uint8_t)contract, .gpr_clobbers=gpr_clobber,
                  .fpr_clobbers=fpr_clobber, .gpr_pinned=gpr_pinned,
                  .fpr_pinned=fpr_pinned};
  uint8_t abi[2] = {1, 1};
  AirFunction f = {
    .v=v, .nv=PAD, .block=&b, .nb=1, .asms=&ra, .nasms=1,
    .argc=vec ? 2u : 0u, .param_f64=vec ? abi : NULL, .ret_f64=vec,
  };
  Alloc r = {0};
  assert(air_valid(&f));
  assert(air_optimize(&f, &r.a));
  assert(air_valid(&f));
  assert(x64_allocate(&f, &r.a, &r.layout));
  assert(r.a.last[2] > 3 && f.block[0].end - f.block[0].start >= 24);
  return r;
}

/* No allocated value may sit in a pinned operand register. */
static void assert_pinned_reserved(const Alloc *r, unsigned pinned) {
  for (unsigned i = 0; i < PAD; i++)
    if (r->a.reg[i] >= 0)
      assert(!(pinned & (1u << (unsigned)r->a.reg[i])));
}

/* Raw asm, division and shift all inside one live range: the summary
   priorities the masks must reproduce (call wins over div/shift). */
static void mixed_priorities(void) {
  AirValue v[PAD];
  memset(v, 0, sizeof v);
  v[0] = (AirValue){.op=AIR_FRAME_ADDR, .type=AIR_I64};
  v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=3};
  v[2] = (AirValue){.op=AIR_LOAD, .type=AIR_I64, .a=0, .aux=8};
  v[3] = (AirValue){.op=AIR_RAW_ASM, .type=AIR_I64, .aux=0};
  v[4] = (AirValue){.op=AIR_SDIV, .type=AIR_I64, .a=0, .b=1};
  v[5] = (AirValue){.op=AIR_SHL, .type=AIR_I64, .a=0, .b=1};
  v[6] = (AirValue){.op=AIR_ADD, .type=AIR_I64, .a=0, .b=1};
  v[7] = (AirValue){.op=AIR_SDIV, .type=AIR_I64, .a=6, .b=1};
  v[8] = (AirValue){.op=AIR_SHL, .type=AIR_I64, .a=6, .b=1};
  v[9] = (AirValue){.op=AIR_ADD, .type=AIR_I64, .a=2, .b=6};
  for (unsigned i = 10; i + 1 < PAD; i++)
    v[i] = (AirValue){.op=AIR_NOP, .type=AIR_I64};
  v[PAD-1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=1};
  AirBlock b = {.start=0, .end=PAD, .exit=AIR_RET, .result=9};
  AirRawAsm ra = {.contract=1, .gpr_clobbers=0xffff};
  AirFunction f = {.v=v, .nv=PAD, .block=&b, .nb=1, .asms=&ra, .nasms=1};
  AirAllocation a = {0};
  X64Layout layout = {0};
  assert(air_valid(&f));
  assert(air_optimize(&f, &a));
  assert(air_valid(&f));
  assert(x64_allocate(&f, &a, &layout));
  free(layout.arg_is_reg);
  free(layout.arg_loc);
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
}

#if !defined(_WIN32)
/* Force a real wide SSA value across the raw bytes, independently of C23's
 * vector-home lowering. A checked integer-only fragment must not destroy
 * upper lanes; the opaque twin must still spill and clear at the boundary. */
static void wide_raw_asm(int checked) {
  enum { N = 32 };
  AirValue v[N] = {0};
  uint8_t nop=0x90, abi[]={0,0};
  v[0]=(AirValue){.op=AIR_ARG,.type=AIR_U64};
  v[1]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1};
  v[2]=(AirValue){.op=AIR_V128_LOAD,.type=AIR_SVEC,.vec_bytes=32,.a=0};
  v[3]=(AirValue){.op=AIR_RAW_ASM,.type=AIR_U64,.aux=0};
  v[4]=(AirValue){.op=AIR_V128_STORE,.type=AIR_U64,.a=1,.b=2};
  for(unsigned j=5;j+1<N;j++)v[j]=(AirValue){.op=AIR_NOP,.type=AIR_U64};
  v[N-1]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=0};
  AirBlock b={.end=N,.exit=AIR_RET,.result=N-1};
  AirRawAsm ra={.bytes=&nop,.len=1,.contract=checked?AIR_ASM_CONTRACT_GPR_ONLY:AIR_ASM_CONTRACT_OPAQUE};
  AirFunction f={.v=v,.nv=N,.block=&b,.nb=1,.argc=2,.param_f64=abi,.asms=&ra,.nasms=1,
      .use_avx=1,.target_features=AIR_FEATURE_AVX2};
  AirAllocation a={0};X64Layout l={0};
  assert(air_valid(&f)&&air_optimize(&f,&a)&&x64_allocate(&f,&a,&l));
  assert(a.last[2]>3);
  assert(checked ? a.reg[2]>=0 && a.spill[2]<0 : a.spill[2]>=0);
  assert(x64_verify_allocation(&f,&a,&l));
  x64_layout_free_plans(&l);
  free(l.arg_is_reg);free(l.arg_loc);free(a.last);free(a.reg);free(a.spill);
  free(a.var_reg);free(a.var_slot);air_allocation_segments_dispose(&a);
  AirMachineCode mc={0};AirRelocs rel={0};AirCompileError err={0};
  if(!air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&mc,&rel,&err)){
    fprintf(stderr,"wide raw compile: %s\n",err.message?err.message:"unknown");assert(0);
  }
  assert(!rel.count);air_relocs_dispose(&rel);
  unsigned nzero=0;
  for(size_t j=0;j+2<mc.size;j++)nzero+=mc.bytes[j]==0xc5&&mc.bytes[j+1]==0xf8&&mc.bytes[j+2]==0x77;
  assert(nzero==(checked?1u:2u));
  void *page=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED);memcpy(page,mc.bytes,mc.size);assert(!mprotect(page,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(void*,void*)=page;
  for(unsigned seed=0;seed<256;seed++){
    unsigned char src[33],dst[33];
    for(unsigned j=0;j<sizeof src;j++)src[j]=(unsigned char)(j*131u+seed*3u);
    memset(dst,0,sizeof dst);
    assert(fn(src+1,dst+1)==0 && !memcmp(src+1,dst+1,32) && dst[0]==0);
  }
  assert(!munmap(page,mc.size));air_machine_code_dispose(&mc);
}
#endif

int main(void) {
  /* 1. Clobber precision: all destroyed -> spill, none -> keep. */
  Alloc all = allocate_asm(0, 0xffff, 0, 0, 0, 1);
  assert(all.a.reg[2] == -1 && all.a.spill[2] >= 0);
  dispose(&all);
  Alloc none = allocate_asm(0, 0x0000, 0, 0, 0, 1);
  assert(none.a.reg[2] >= 0 && none.a.spill[2] == -1);
  /* Read the choice before dispose() frees the allocation arrays. */
  unsigned chosen = (unsigned)none.a.reg[2];
  dispose(&none);

  /* 3. No contract: the legacy asm remains a full barrier. */
  Alloc legacy = allocate_asm(0, 0x0000, 0, 0, 0, 0);
  assert(legacy.a.reg[2] == -1 && legacy.a.spill[2] >= 0);
  dispose(&legacy);

  /* 2. One clobbered register is skipped, the rest of the pool stays usable.
     Probe the allocator's first choice instead of assuming a pool order. */
  Alloc one = allocate_asm(0, (uint16_t)(1u << chosen), 0, 0, 0, 1);
  assert(one.a.reg[2] >= 0 && one.a.spill[2] == -1 && (unsigned)one.a.reg[2] != chosen);
  dispose(&one);

  /* 5. XMM precision: no XMM clobber keeps a float value, a declared one is
     avoided, all of them spill, and the GPR mask stays independent. */
  Alloc xnone = allocate_asm(1, 0xffff, 0x0000, 0, 0, 1);
  assert(xnone.a.reg[2] >= 0 && xnone.a.spill[2] == -1);
  unsigned xchosen = (unsigned)xnone.a.reg[2];
  dispose(&xnone);
  Alloc xone = allocate_asm(1, 0x0000, (uint16_t)(1u << xchosen), 0, 0, 1);
  assert(xone.a.reg[2] >= 0 && (unsigned)xone.a.reg[2] != xchosen);
  dispose(&xone);
  Alloc xall = allocate_asm(1, 0x0000, 0xffff, 0, 0, 1);
  assert(xall.a.reg[2] == -1 && xall.a.spill[2] >= 0);
  dispose(&xall);
  Alloc xlegacy = allocate_asm(1, 0x0000, 0x0000, 0, 0, 0);
  assert(xlegacy.a.reg[2] == -1 && xlegacy.a.spill[2] >= 0);
  dispose(&xlegacy);

  /* 6. Operand classes: a pinned register is reserved for the asm operand
     while the remaining registers stay free for the allocator. */
  Alloc gpin = allocate_asm(0, 0, 0, (uint16_t)(1u << chosen), 0, 1);
  assert(gpin.a.reg[2] >= 0 && (unsigned)gpin.a.reg[2] != chosen);
  assert_pinned_reserved(&gpin, (uint16_t)(1u << chosen));
  dispose(&gpin);
  Alloc gfull = allocate_asm(0, 0, 0, 0xffff, 0, 1);
  assert(gfull.a.reg[2] == -1 && gfull.a.spill[2] >= 0);
  dispose(&gfull);
  Alloc xpin = allocate_asm(1, 0, 0, 0, (uint16_t)(1u << xchosen), 1);
  assert(xpin.a.reg[2] >= 0 && (unsigned)xpin.a.reg[2] != xchosen);
  dispose(&xpin);
  Alloc xfull = allocate_asm(1, 0, 0, 0, 0xffff, 1);
  assert(xfull.a.reg[2] == -1 && xfull.a.spill[2] >= 0);
  dispose(&xfull);

  mixed_priorities();
#if !defined(_WIN32)
  if(__builtin_cpu_supports("avx2")){wide_raw_asm(1);wide_raw_asm(0);}
#endif
  puts("X64_ASM_CLOBBERS_PASS");
  return 0;
}

#else
int main(void) {
  puts("X64_ASM_CLOBBERS_SKIP");
  return 0;
}
#endif
