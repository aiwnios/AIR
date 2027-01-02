#define _GNU_SOURCE
#undef NDEBUG
#include "air/memory_ops.h"
#include "air/air.h"
#include "air/text.h"
#include "air/x64_abi_profile.h"
#include "air/llvm_emit.h"
#include "air/bytecode.h"
#include "air/interpret.h"
#include <stdlib.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif

static void all_opcodes(void) {
  for (int op=0;op<AIR_OP_COUNT;op++) {
    int aux=0, imm=0;
    switch (op) {
    case AIR_SEXT: case AIR_ZEXT: case AIR_LOAD: case AIR_STORE: case AIR_ATOMIC_RMW:
    case AIR_BOUNDS_CHECK: case AIR_X64_SEG_LOAD: case AIR_X64_SEG_STORE:
    case AIR_X64_ATOMIC_EXCHANGE: case AIR_X64_ATOMIC_LOAD: case AIR_X64_CRC32: aux=4; break;
    case AIR_PIN_GET: case AIR_PIN_SET: aux=12; break;
    case AIR_MEMORY: aux=air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0); imm=8; break;
    case AIR_CUSE: imm=1; break;
    default: break;
    }
    const char *name=air_opcode_name((AirOp)op);
    assert(name && *name);
    char text[512];
    int n = snprintf(text,sizeof text,
      "air 3\nfn f i64 i64\nslot i64\npin 12\ncallarg 0 0\n"
      "call 0 1 0 0 0 0 0 -1 0 0\nraw 90 0 0\nblock 0\n"
      "0 = arg i64 0 0 0 0 0\n1 = imm i64 0 0 0 0 7\n"
      "2 = %s i64 0 1 1 %d %d\nret 0\n",name,aux,imm);
    if (op == AIR_MEMORY)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
        "2 = memory u64 0 1 0 %d 8\nret 0\n",aux);
    if (op == AIR_STACK_ALLOC)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 16\n"
        "2 = stack_alloc u64 0 0 0 16 0\nret 1\n");
    if (op == AIR_SYSV_VA_START)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nflags 1 0 0 0\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 0\n"
        "2 = sysv_va_start u64 0 0 0 0 0\nret 1\n");
    if (op==AIR_X64_BMI)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = %s u64 0 %d 0 %d 0\nret 2\n",name,1,36);
    if (op == AIR_X64_CRC32)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = x64_crc32 u64 0 1 0 4 0\nret 2\n");
    if (op == AIR_WORD_BUILTIN)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = %s u64 0 0 0 %d 0\nret 2\n",name,air_word_builtin_mode(AIR_WORD_OP_ROR,4,5));
    if (op == AIR_FCONVERT)
      n = snprintf(text,sizeof text,"air 3\nfn f f64 f32\nblock 0\n"
        "0 = arg f32 0 0 0 0 0\n1 = imm i64 0 0 0 0 7\n"
        "2 = fconvert f64 0 0 0 0 0\nret 2\n");
    if (op == AIR_FMA)
      n = snprintf(text,sizeof text,"air 3\nfn f f64 f64 f64\nblock 0\n"
        "0 = arg f64 0 0 0 0 0\n1 = arg f64 0 0 0 0 1\n"
        "2 = fma f64 0 1 1 0 0\nret 2\n");
    if (op == AIR_V128_FMA_ACCUM_MEM)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
        "2 = v128_fma_accum_mem u64 0 1 1 4 0\nret 0\n");
    if (op == AIR_MEMCHR)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = memchr u64 0 1 1 0 0\nret 2\n");
    if (op == AIR_STRLEN)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = strlen u64 0 0 0 0 0\nret 2\n");
    if (op == AIR_V128_LOAD)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = imm u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 0\n"
        "2 = v128_load v128 0 0 0 0 0\nret 0\n");
    if (op == AIR_V128_STORE)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 v128\nblock 0\n"
        "0 = imm u64 0 0 0 0 0\n1 = arg v128 0 0 0 0 0\n"
        "2 = v128_store v128 0 1 0 0 0\nret 0\n");
    if (op == AIR_V128_BIN_RR)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 v128\nblock 0\n"
        "0 = imm u64 0 0 0 0 0\n1 = arg v128 0 0 0 0 0\n"
        "2 = v128_bin_rr u64 0 1 1 0 0\nret 0\n");
    if (op == AIR_V128_LANE_RR)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 v128 v128\nblock 0\n"
        "0 = arg v128 0 0 0 0 0\n1 = arg v128 0 0 0 0 1\n"
        "2 = v128_lane_rr v128 0 1 0 %d 8\nret 0\n",AIR_LANE_FADD);
    if (op == AIR_V128_SPLAT_RR)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 f64\nblock 0\n"
        "0 = arg f64 0 0 0 0 0\n1 = imm u64 0 0 0 0 0\n"
        "2 = v128_splat_rr v128 0 0 0 0 8\nret 1\n");
    if (op == AIR_V256_FMADD_RR)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 v256 v256\nblock 0\n"
        "0 = arg v256 0 0 0 0 0\n1 = arg v256 0 0 0 0 1\n"
        "2 = v256_fmadd_rr v256 0 1 1 0 8\nret 0\n");
    if (op == AIR_VEC_CMP_MASK)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 v128 v128\nblock 0\n"
        "0 = arg v128 0 0 0 0 0\n1 = arg v128 0 0 0 0 1\n"
        "2 = vec_cmp_mask u64 0 1 0 %d 8\nret 2\n",
        (int)(AIR_CC_SGT | AIR_CMP_MASK_FP));
    if (op == AIR_SVEC_VL)
      n = snprintf(text,sizeof text,"air 3\nfn f u64\nblock 0\n"
        "0 = imm u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 0\n"
        "2 = svec_vl u64 0 0 0 0 %d\nret 2\n", (int)AIR_F64);
    if (op == AIR_SVEC_SETVL)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 0\n"
        "2 = svec_setvl u64 0 0 0 0 %d\nret 2\n", (int)AIR_F64);
    if (op == AIR_SVEC_LOAD)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 0\n"
        "2 = svec_load svec 0 0 0 0 %d\nret 0\n", (int)AIR_F64);
    if (op == AIR_SVEC_STORE)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64 svec\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = arg svec 0 0 0 0 1\n"
        "2 = svec_store u64 0 1 0 0 %d\nret 0\n", (int)AIR_F64);
    if (op == AIR_SVEC_SPLAT)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 f64\nblock 0\n"
        "0 = arg f64 0 0 0 0 0\n1 = imm u64 0 0 0 0 0\n"
        "2 = svec_splat svec 0 0 0 0 %d\nret 1\n", (int)AIR_F64);
    if (op == AIR_SVEC_LANE)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 svec svec\nblock 0\n"
        "0 = arg svec 0 0 0 0 0\n1 = arg svec 0 0 0 0 1\n"
        "2 = svec_lane svec 0 1 0 %d %d\nret 0\n", (int)AIR_LANE_FADD, (int)AIR_F64);
    if (op == AIR_SVEC_FMADD)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 svec svec\nblock 0\n"
        "0 = arg svec 0 0 0 0 0\n1 = arg svec 0 0 0 0 1\n"
        "2 = svec_fmadd svec 0 1 1 0 %d\nret 0\n", (int)AIR_F64);
    if (op == AIR_SVEC_REDUCE)
      n = snprintf(text,sizeof text,"air 3\nfn f f64 svec\nblock 0\n"
        "0 = arg svec 0 0 0 0 0\n1 = imm u64 0 0 0 0 0\n"
        "2 = svec_reduce f64 0 0 0 %d %d\nret 2\n", (int)AIR_LANE_FADD, (int)AIR_F64);
    if (op == AIR_SVEC_CMP_MASK)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 svec svec\nblock 0\n"
        "0 = arg svec 0 0 0 0 0\n1 = arg svec 0 0 0 0 1\n"
        "2 = svec_cmp_mask u64 0 1 0 %d %d\nret 2\n", (int)AIR_CC_SGT, (int)AIR_F64);
    if (op == AIR_SVEC_EXTRACT)
      n = snprintf(text,sizeof text,"air 3\nfn f f64 svec\nblock 0\n"
        "0 = arg svec 0 0 0 0 0\n1 = imm u64 0 0 0 0 0\n"
        "2 = svec_extract f64 0 1 0 0 %d\nret 2\n", (int)AIR_F64);
    if (op == AIR_PREFETCH)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = prefetch u64 0 0 0 7 0\nret 1\n");
    if (op == AIR_X64_PAUSE)
      n = snprintf(text,sizeof text,"air 3\nfn f u64\nblock 0\n"
        "0 = imm u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = x64_pause u64 0 0 0 0 0\nret 1\n");
    if (op == AIR_X64_V128_MOVNTDQ)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
        "2 = x64_v128_movntdq u64 0 1 0 0 0\nret 0\n");
    if (op == AIR_V128_BIN_MEM || op == AIR_V128_LANE_MEM ||
        op == AIR_V256_LANE_MEM || op==AIR_X64_V128_MOVEMASK || op==AIR_X64_V128_SHR_BYTES ||
        op==AIR_X64_V256_MOVEMASK)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = %s u64 0 1 1 %d %d\nret 0\n",name,
        op==AIR_X64_V128_MOVEMASK||op==AIR_X64_V256_MOVEMASK?0:
        (op==AIR_V128_LANE_MEM||op==AIR_V256_LANE_MEM)?AIR_LANE_ADD:2,
        (op==AIR_V128_LANE_MEM||op==AIR_V256_LANE_MEM)?4:0);
#if AIR_EXPERIMENTAL_E2K_PACKED
    if (op == AIR_V128_ARITH_MEM)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nfeature e2k-qp\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 16\n"
        "2 = v128_arith_mem u64 0 1 1 7 16\nret 2\n");
#endif
    if (op == AIR_ATOMIC_CAS)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = atomic_cas u64 0 1 1 8 0\nret 2\n");
    if (op == AIR_RESULT)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = mulwide u64 0 0 0 0 0\n"
        "2 = result u64 1 0 0 1 0\nret 2\n");
    if (op == AIR_FIELD)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = field u64 0 0 0 8 0\nret 2\n");
    if (op == AIR_MEMLOGIC)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
        "2 = memlogic u64 0 1 0 0 8\nret 0\n");
    /* Typed semantic records have exact operand, carrier and aux contracts.
       Generic unused fields must be zero; these are not native opcodes. */
    switch (op) {
    case AIR_VA_ARG: case AIR_VA_COPY: case AIR_VA_END:
    case AIR_C_REG_GUARD:
    case AIR_F80_LITERAL: case AIR_F80_BIN: case AIR_F80_FROM:
    case AIR_F80_TO: case AIR_F80_CMP: {
      const char *carrier = op == AIR_VA_ARG || op == AIR_F80_TO ? "i64" : "u64";
      int b = op == AIR_VA_COPY || op == AIR_F80_BIN ||
              op == AIR_F80_FROM || op == AIR_F80_CMP;
      int c = op == AIR_F80_BIN;
      int kind = op == AIR_VA_ARG ? AIR_VA_I32 :
                 op == AIR_C_REG_GUARD ? 32 :
                 op == AIR_F80_LITERAL ? 0x3fff : 0;
      const char *bits = op == AIR_F80_LITERAL ? "0x8000000000000001" :
                         op == AIR_C_REG_GUARD ? "1" : "0";
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
        "2 = %s %s 0 %d %d %d %s\nret 0\n",name,carrier,b,c,kind,bits);
      break;
    }
    case AIR_I128_BIN: case AIR_I128_SHIFT: case AIR_I128_FROM:
    case AIR_I128_TO: case AIR_I128_CMP: {
      int b=op!=AIR_I128_TO, c=op==AIR_I128_BIN||op==AIR_I128_SHIFT;
      int kind=op==AIR_I128_FROM?AIR_I128_UNSIGNED:
               op==AIR_I128_TO?AIR_I128_TRUNC:
               op==AIR_I128_SHIFT?(AIR_I128_SHIFT_WORD|AIR_I128_SHL):0;
      n=snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
        "2 = %s u64 0 %d %d %d 0\nret 0\n",name,b,c,kind);
      break;
    }
    default: break;
    }
    assert(n>0 && n<(int)sizeof text);
    AirTextError error;
    AirTextProgram *p=air_text_parse(text,n,&error);
    if (!p) fprintf(stderr,"%s: %u %s\n",name,error.line,error.message);
    assert(p);
    AirFunction *f=air_text_function(p);
    assert(f->nv == 3 && f->v[2].op == (AirOp)op);
    if (op == AIR_FMA || op == AIR_V128_FMA_ACCUM_MEM) {
      assert(f->v[2].type == (op == AIR_FMA ? AIR_F64 : AIR_U64));
      assert(f->v[2].a == 0 && f->v[2].b == 1 && f->v[2].c == 1 &&
             f->v[2].aux == (op == AIR_FMA ? 0 : 4));
    }
#if AIR_EXPERIMENTAL_E2K_PACKED
    if (op == AIR_V128_ARITH_MEM)
      assert((f->target_features & AIR_FEATURE_E2K_QP) &&
             f->v[2].imm==16 && f->v[2].aux==AIR_VEC_SUB64);
#endif
    air_text_free(p);
  }
  {
    /* Legacy text may still spell the carrier as f64. */
    const char *legacy = "air 3\nfn f u64 f64\nblock 0\n"
      "0 = imm u64 0 0 0 0 0\n1 = arg f64 0 0 0 0 0\n"
      "2 = v128_store f64 0 1 0 0 0\nret 0\n";
    AirTextError error;
    AirTextProgram *p = air_text_parse(legacy, strlen(legacy), &error);
    assert(p && air_text_function(p)->v[2].op == AIR_V128_STORE);
    air_text_free(p);
  }
  const struct { const char *name; int aux; } retired[]={
    {"x64_bsr32",0},{"x64_bsr64",0},{"x64_ctz",4},{"x64_tzcnt",2},
    {"x64_ror_imm",(32<<8)|5},{"popcnt",0},
    {"x64_v128_cmp",3},{"x64_v256_cmp",9}};
  for(unsigned j=0;j<AIR_ARRAY_COUNT(retired);j++){
    char text[256];
    int n=snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n"
      "1 = %s u64 0 0 0 %d 0\nret 1\n",retired[j].name,retired[j].aux);
    assert(n>0&&n<(int)sizeof text&&!air_text_parse(text,n,NULL));
  }
  for (unsigned bytes=16;bytes<=32;bytes*=2) {
    const struct { int aux; unsigned width; int valid; } modes[]={
      {AIR_LANE_CMPEQ|AIR_LANE_MEM_LE,8,1},
      {AIR_LANE_CMPSGE|AIR_LANE_MEM_LE,4,1},
      {AIR_LANE_CMPSGT|AIR_LANE_MEM_LE,2,1},
      {AIR_LANE_CMPSGE|AIR_LANE_MEM_LE,8,0},
      {AIR_LANE_CMPEQ|AIR_LANE_MEM_LE|AIR_LANE_ACCUMULATE,1,0},
      {AIR_LANE_ADD|AIR_LANE_MEM_LE,1,0},
      {AIR_LANE_CMPEQ|AIR_LANE_MEM_LE|256,1,0},
      {AIR_LANE_CMPEQ|AIR_LANE_MEM_LE,3,0}};
    for (unsigned j=0;j<AIR_ARRAY_COUNT(modes);j++) {
      char text[256];
      int n=snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n"
        "1 = %s u64 0 0 0 %d %u\nret 1\n",
        bytes==16?"v128_lane_mem":"v256_lane_mem",modes[j].aux,modes[j].width);
      assert(n>0&&n<(int)sizeof text);
      AirTextProgram *p=air_text_parse(text,n,NULL);
      assert(!!p==modes[j].valid);
      if (p) air_text_free(p);
    }
  }
  for (int k=0;k<AIR_EXIT_COUNT;k++) {
    const char *name=air_exit_name((AirExit)k);
    assert(name && *name);
    char text[256];
    if (k==AIR_SWITCH) continue; /* Covered by switch runtime fixtures. */
    const char *arg=k==AIR_RET || k==AIR_JMPI ? " 0" :
                    k==AIR_JNZ ? " 0 1" : k==AIR_JMP ? " 1" : "";
    int n=snprintf(text,sizeof text,
      "air 3\nfn f i64\nblock 0\n0 = imm i64 0 0 0 0 1\n%s%s\n"
      "block 1\n1 = imm i64 0 0 0 0 0\nret 1\n",name,arg);
    AirTextProgram *p=air_text_parse(text,n,NULL);
    assert(p && air_text_function(p)->block[0].exit == (AirExit)k);
    air_text_free(p);
  }
}

/* AIR text transports the exact typed value records, not the C ABI sidecar.
   Supply the typed signature explicitly and prove that only that consumer
   accepts these semantic operations. In particular, textual acceptance must
   not silently imply native or AIRBC support. */
static void semantic_text(void) {
  static const AirLlvmCType word_param[]={AIR_LLVM_C_U64};
  static const struct {
    const char *source, *expected;
    AirLlvmCSignature sig;
  } cases[] = {
    {"air 3\nfn f i64\nframe 48 0 0\nflags 1 0 0 0\nblock 0\n"
     "0 = frame_addr u64 0 0 0 0 -24\n"
     "1 = frame_addr u64 0 0 0 0 -48\n"
     "2 = sysv_va_start u64 0 0 0 0 0\n"
     "3 = va_copy u64 1 0 0 0 0\n"
     "4 = va_arg i64 1 0 0 1 0\n"
     "5 = va_end u64 1 0 0 0 0\n"
     "6 = va_end u64 0 0 0 0 0\nret 4\n",
     " = va_arg ptr ", {.result=AIR_LLVM_C_I32,.variadic=1}},
    {"air 3\nfn f u64 u64\nblock 0\n0 = arg u64 0 0 0 0 0\n"
     "1 = c_reg_guard u64 0 0 0 32 1\nret 1\n",
     "call i32 asm sideeffect", {.result=AIR_LLVM_C_U64,.argc=1,
       .params=word_param}},
    {"air 3\nfn f u64\nframe 48 0 0\nblock 0\n"
     "0 = frame_addr u64 0 0 0 0 -16\n"
     "1 = frame_addr u64 0 0 0 0 -32\n"
     "2 = frame_addr u64 0 0 0 0 -48\n"
     "3 = f80_literal u64 0 0 0 16383 0x8000000000000001\n"
     "4 = imm i64 0 0 0 0 2\n"
     "5 = f80_from u64 1 4 0 0 0\n"
     "6 = f80_bin u64 2 3 5 0 0\n"
     "7 = f80_cmp u64 6 3 0 4 0\n"
     "8 = f80_to u64 6 0 0 1 0\nret 8\n",
     "0xK3FFF8000000000000001", {.result=AIR_LLVM_C_U64}},
    {"air 3\nfn f u64\nframe 48 0 0\nblock 0\n"
     "0 = frame_addr u64 0 0 0 0 -16\n"
     "1 = frame_addr u64 0 0 0 0 -32\n"
     "2 = frame_addr u64 0 0 0 0 -48\n"
     "3 = imm u64 0 0 0 0 7\n"
     "4 = imm u64 0 0 0 0 2\n"
     "5 = i128_from u64 0 3 0 1 0\n"
     "6 = i128_from u64 1 4 0 1 0\n"
     "7 = i128_bin u64 2 5 6 2 0\n"
     "8 = i128_shift u64 2 7 4 4 0\n"
     "9 = i128_cmp u64 8 6 0 8 0\n"
     "10 = i128_to u64 8 0 0 5 0\nret 10\n",
     "mul i128", {.result=AIR_LLVM_C_U64}}
  };
  AirLlvmOptions opt={.fn_name="f"};
  for (unsigned i=0;i<sizeof cases/sizeof cases[0];++i) {
    AirTextError e;
    AirTextProgram *p=air_text_parse(cases[i].source,strlen(cases[i].source),&e);
    if (!p) fprintf(stderr,"semantic text: %u %s\n",e.line,e.message);
    assert(p);
    AirFunction *f=air_text_function(p);
    char *ir=NULL; size_t len=0;
    assert(!air_emit_llvm_c_fn_str(&ir,&len,f,&opt,NULL,&cases[i].sig,NULL,NULL));
    assert(ir && strstr(ir,cases[i].expected));
    if (i==0) assert(strstr(ir,"@llvm.va_copy.p0(") && strstr(ir,"@llvm.va_end.p0("));
    if (i==2) assert(strstr(ir,"fadd x86_fp80") && strstr(ir,"sitofp i64") &&
                     strstr(ir,"fcmp ogt x86_fp80") && strstr(ir,"fptoui x86_fp80"));
    if (i==3) assert(strstr(ir,"zext i64") && strstr(ir,"shl i128") &&
                     strstr(ir,"icmp ugt i128") && strstr(ir,"trunc i128"));
    free(ir); ir=NULL;
    assert(air_emit_llvm_fn_str(&ir,&len,f,&opt,NULL) && !ir);
    AirMachineCode mc={0}; AirCompileError ce={0};
    assert(!air_compile_detailed(AIR_TARGET_X64_SYSV,f,&mc,NULL,&ce) && !mc.bytes);
    AirBytecodeBuffer bc={0}; AirBytecodeError be={0};
    assert(air_bytecode_encode(f,&bc,&be)!=AIR_BYTECODE_OK);
    air_bytecode_buffer_dispose(&bc);
    air_text_free(p);
  }
  /* Bad metadata for every newly appended semantic opcode stays rejected. */
  const char *invalid[]={
    "va_arg i64 0 0 0 0 0", "va_copy u64 0 1 1 0 0",
    "va_end u64 0 1 0 0 0", "c_reg_guard u64 0 0 0 16 1",
    "f80_literal u64 0 0 0 65536 0", "f80_bin u64 0 1 1 5 0",
    "f80_from u64 0 1 0 2 0", "f80_to u64 0 0 0 0 0",
    "f80_cmp u64 0 1 0 6 0",
    "i128_bin u64 0 1 1 12 0", "i128_shift u64 0 1 1 7 0",
    "i128_from u64 0 1 0 4 0", "i128_to u64 0 0 0 1 0",
    "i128_cmp u64 0 1 0 10 0"
  };
  for (unsigned i=0;i<sizeof invalid/sizeof invalid[0];++i) {
    char text[256];
    int n=snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n2 = %s\nret 0\n",invalid[i]);
    assert(n>0 && n<(int)sizeof text);
    AirTextError e;
    assert(!air_text_parse(text,n,&e) && e.message);
  }
}

static void relocs(void) {
  const char *text="air 3\nfn f u64\nraw 00000000 9 2\nblock 0\n"
    "0 = raw_asm i64 0 0 0 0 0\n1 = data_addr u64 0 0 0 7 -4\nret 1\n";
  const AirRelocKind expected[]={AIR_RELOC_X64_DATA,AIR_RELOC_X64_DATA,
                                AIR_RELOC_AARCH64_REL,AIR_RELOC_RV64_REL};
  for (int t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_RV64;t++) {
    AirTextProgram *p=air_text_parse(text,strlen(text),NULL);
    assert(p);
    AirMachineCode code={0};
    AirRelocs r={0};
    assert(air_compile_relocatable((AirTarget)t,air_text_function(p),&code,&r));
    assert(code.size && r.count==2 && r.items[0].kind==AIR_RELOC_RAW);
    assert(r.items[0].id==9 && r.items[0].count==2 && r.items[0].site<code.size);
    assert(r.items[1].kind==expected[t] && r.items[1].id==7 && r.items[1].addend==-4);
    assert(r.items[1].site+4<=code.size);
    air_relocs_dispose(&r);
    air_machine_code_dispose(&code);
    air_text_free(p);
  }
}

static void diagnostics(void) {
  const char *short_call="air 3\nfn f u64\ncall 0 0 0 0 1 0 0 1 0 0\nblock 0\n"
    "0 = call u64 0 0 0 0 0\nret 0\n";
  AirTextProgram *p=air_text_parse(short_call,strlen(short_call),NULL);
  assert(p);
  AirMachineCode code={0};
  AirRelocs r={0};
  AirCompileError error={0};
  assert(!air_compile_detailed(AIR_TARGET_X64_WIN64,air_text_function(p),&code,&r,&error));
  assert(error.line==5 && strstr(error.message,"not implemented on Win64"));
  assert(!code.bytes && !r.items);
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,air_text_function(p),&code,&r,&error));
  assert(!error.message && !error.line);
  air_machine_code_dispose(&code);
  air_relocs_dispose(&r);
  air_text_free(p);

  const char *stream="air 3\nfn f u64 u64 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
    "2 = x64_v128_movntdq u64 0 1 0 0 0\nret 0\n";
  p=air_text_parse(stream,strlen(stream),NULL);
  assert(p);
  AirFunction *stream_fn=air_text_function(p);
  assert(!air_compile_detailed(AIR_TARGET_AARCH64,stream_fn,&code,&r,&error));
  assert(!code.bytes && !r.items && strstr(error.message,"x64 SSE2 vector operation"));
  stream_fn->x64_no_sse=1;
  assert(!air_compile_detailed(AIR_TARGET_X64_SYSV,stream_fn,&code,&r,&error));
  assert(!code.bytes && !r.items && strstr(error.message,"SSE instruction required but disabled"));
  air_text_free(p);

  const char *odd_raw="air 3\nfn f u64\nraw 90 0 0\nblock 0\n"
    "0 = raw_asm u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 42\nret 1\n";
  p=air_text_parse(odd_raw,strlen(odd_raw),NULL);
  assert(p);
  assert(!air_compile_detailed(AIR_TARGET_RV64,air_text_function(p),&code,&r,&error));
  assert(error.line==5 && strstr(error.message,"unaligned inline assembly"));
  assert(!code.bytes && !r.items);
  air_text_free(p);
}

static void explicit_segments(void) {
  const char *text="air 3\nfn f u64 u64 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
    "2 = x64_seg_load u64 0 0 0 8 1\n3 = x64_seg_store u64 1 2 0 8 0\nret 2\n";
  AirTextProgram *p=air_text_parse(text,strlen(text),NULL);
  assert(p);
  AirMachineCode mc={0}; AirCompileError error={0};
  for(int target=AIR_TARGET_X64_SYSV;target<=AIR_TARGET_X64_WIN64;target++){
    assert(air_compile_detailed((AirTarget)target,air_text_function(p),&mc,NULL,&error));
    assert(mc.size && memchr(mc.bytes,0x64,mc.size) && memchr(mc.bytes,0x65,mc.size));
    air_machine_code_dispose(&mc);
  }
  assert(!air_compile_detailed(AIR_TARGET_AARCH64,air_text_function(p),&mc,NULL,&error));
  assert(!mc.bytes && error.line==6 && strstr(error.message,"explicit segment access requires x86-64"));
  assert(!air_compile_copy(AIR_TARGET_RV64,air_text_function(p),&mc));
  assert(!mc.bytes);
  air_text_function(p)->v[2].imm=2;
  assert(!air_compile(AIR_TARGET_X64_SYSV,air_text_function(p),&mc));
  assert(!mc.bytes);
  air_text_free(p);
}

static void explicit_atomic_exchange(void) {
  const char *text="air 3\nfn f u64 u64 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
    "2 = x64_atomic_exchange u64 0 1 0 2 0\nret 2\n";
  AirTextProgram *p=air_text_parse(text,strlen(text),NULL);
  assert(p);
  AirFunction *f=air_text_function(p);
  AirMachineCode mc={0}; AirCompileError error={0};
  for(int target=AIR_TARGET_X64_SYSV;target<=AIR_TARGET_X64_WIN64;target++){
    assert(air_compile_detailed((AirTarget)target,f,&mc,NULL,&error));
    assert(mc.size && memchr(mc.bytes,0x87,mc.size));
    air_machine_code_dispose(&mc);
  }
  assert(!air_compile_detailed(AIR_TARGET_AARCH64,f,&mc,NULL,&error));
  assert(!mc.bytes && error.line==6 && strstr(error.message,"x64 atomic exchange requires x86-64"));
  assert(!air_compile_copy(AIR_TARGET_RV64,f,&mc) && !mc.bytes);
  f->v[2].aux=3;
  assert(!air_compile_detailed(AIR_TARGET_X64_SYSV,f,&mc,NULL,&error) && !mc.bytes);
  f->v[2].op=AIR_X64_ATOMIC_LOAD;
  f->v[2].aux=2;
  assert(!air_compile_detailed(AIR_TARGET_AARCH64,f,&mc,NULL,&error));
  assert(!mc.bytes && error.line==6 && strstr(error.message,"x64 atomic load requires x86-64"));
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,f,&mc,NULL,&error));
  assert(mc.bytes && memchr(mc.bytes,0xb7,mc.size)); /* movzx of a word */
  air_machine_code_dispose(&mc);
  f->v[2].aux=3;
  assert(!air_compile_detailed(AIR_TARGET_X64_SYSV,f,&mc,NULL,&error) && !mc.bytes);
  air_text_free(p);

  const char *tls="air 3\nfn f u64\ncall 0 0 0 0 1 0 0 0 0 0\nblock 0\n"
    "0 = call u64 0 0 0 0 0\nret 0\n";
  p=air_text_parse(tls,strlen(tls),NULL);
  assert(p); f=air_text_function(p);
  f->calls[0].x64_tls_gd=1;
  f->calls[0].tls_gd_data_idx=1;
  AirRelocs rel={0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,f,&mc,&rel,&error));
  assert(mc.bytes && rel.count==2);
  air_machine_code_dispose(&mc);
  air_relocs_dispose(&rel);
  /* The new op avoids pins; explicit unsafe TLS+pins remains rejected. */
  f->npins=1; f->pin_regs[0]=10;
  assert(!air_compile_detailed(AIR_TARGET_X64_SYSV,f,&mc,&rel,&error));
  assert(!mc.bytes && !rel.items && strstr(error.message,"invalid AIR function"));
  air_text_free(p);
}

static uint32_t instruction(const unsigned char *p) {
  return (uint32_t)p[0] | (uint32_t)p[1]<<8 |
         (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}

static void risc_leaf_frames(void) {
  static const AirLlvmCType word_param[]={AIR_LLVM_C_U64};
  static const struct {
    const char *ir;
    int framed;
  } cases[]={
    {"fn f i64 i64\nblock 0\n0 = arg i64 0 0 0 0 0\n"
     "1 = imm i64 0 0 0 0 1\n2 = add i64 0 1 0 0 0\nret 2\n",0},
    {"fn f i64 i64 i64 i64 i64 i64 i64 i64 i64 i64\nblock 0\n"
     "0 = arg i64 0 0 0 0 8\nret 0\n",1},
    {"fn f u64\nblock 0\n0 = frame_addr u64 0 0 0 0 0\nret 0\n",1},
    {"fn f i64\ncall 0 0 0 0 0 0 0 -1 0 0\nblock 0\n"
     "0 = imm u64 0 0 0 0 1024\n1 = call i64 0 0 0 0 0\nret 1\n",1},
  };
  for (int target=AIR_TARGET_AARCH64;target<=AIR_TARGET_RV64;target++) {
    int rv=target==AIR_TARGET_RV64;
    for (unsigned i=0;i<sizeof cases/sizeof *cases;i++) {
      char text[256];
      int len=snprintf(text,sizeof text,"air 3\n%s",cases[i].ir);
      assert(len>0 && len<(int)sizeof text);
      AirTextProgram *p=air_text_parse(text,(size_t)len,NULL);
      assert(p);
      AirMachineCode code={0};
      AirCompileError error={0};
      int ok=air_compile_detailed((AirTarget)target,air_text_function(p),&code,NULL,&error);
      if (!ok) fprintf(stderr,"RISC leaf frame case %u: %s\n",i,error.message);
      assert(ok);
      assert(code.size>=4 && code.size%4==0);
      uint32_t insn=instruction(code.bytes);
      int adjusts_sp=rv ? (insn&0x000fffff)==0x00010113 && (insn>>31)!=0
                        : (insn&0xffc003ff)==0xd10003ff;
      assert(adjusts_sp==cases[i].framed);
      assert(instruction(code.bytes+code.size-4)==(rv ? 0x00008067 : 0xd65f03c0));
      air_machine_code_dispose(&code);
      air_text_free(p);
    }
  }
}

#if defined(__linux__) && defined(__x86_64__)
static void run_pause(AirTarget target,const AirMachineCode *code) {
  void *page=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED && code->size<=4096);
  memcpy(page,code->bytes,code->size);
  assert(mprotect(page,4096,PROT_READ|PROT_EXEC)==0);
  uint64_t value=0;
  if(target==AIR_TARGET_X64_WIN64){
    uint64_t (__attribute__((ms_abi)) *fn)(uint64_t *)=page;
    assert(fn(&value)==17 && value==17);
  }else{
    uint64_t (*fn)(uint64_t *)=page;
    assert(fn(&value)==17 && value==17);
  }
  assert(munmap(page,4096)==0);
}
#endif

static void explicit_prefetch(void) {
  const char *prefix = "air 3\nfn pf u64 u64\nblock 0\n"
                       "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n";
  const char *bad[] = {
    "2 = prefetch u64 0 0 0 8 0\nret 1\n",
    "2 = prefetch i64 0 0 0 7 0\nret 1\n",
    "2 = prefetch u64 0 0 0 7 1\nret 1\n",
    "2 = prefetch u64 0 1 0 7 0\nret 1\n",
    "2 = prefetch u64 0 0 0 7 0\nret 2\n",
    "2 = prefetch u64 0 0 0 7 0\n3 = add u64 1 2 0 0 0\nret 3\n",
  };
  char buf[512];
  for (size_t i=0;i<sizeof bad/sizeof *bad;i++) {
    snprintf(buf,sizeof buf,"%s%s",prefix,bad[i]);
    assert(!air_text_parse(buf,strlen(buf),NULL));
  }
  snprintf(buf,sizeof buf,"%s2 = prefetch u64 0 0 0 7 0\nret 1\n",prefix);
  AirTextProgram *p=air_text_parse(buf,strlen(buf),NULL);
  assert(p);
  const AirFunction *f=air_text_function(p);
  assert(f->v[2].op==AIR_PREFETCH && f->v[2].aux==7);
  uint64_t arg=0, result=89;
  assert(air_interpret_scalar(f,&arg,1,100,&result)==AIR_INTERPRET_UNSUPPORTED);
  assert(result==89);
  AirBytecodeBuffer bc={0}; AirBytecodeError error={0};
  assert(air_bytecode_encode(f,&bc,&error)==AIR_BYTECODE_UNSUPPORTED);
  assert(!bc.bytes && !bc.size);
  char *out=NULL; size_t len=0;
  AirLlvmOptions opts={.fn_name="pf"};
  const char *why=air_emit_llvm_fn_str(&out,&len,f,&opts,NULL);
  /* Existing LLVM emitter supports the native prefetch as a nonfaulting hint. */
  assert(!why && out && len && strstr(out,"call void @llvm.prefetch.p0") &&
         strstr(out,"i32 1, i32 3, i32 1"));
  free(out);
  air_text_free(p);
}

static void explicit_x64_pause(void) {
  const char *text="air 3\nfn spin u64 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n"
    "1 = imm u64 0 0 0 0 17\n"
    "2 = store u64 0 1 0 8 0\n"
    "3 = x64_pause u64 0 0 0 0 0\n"
    "4 = load u64 0 0 0 8 0\n"
    "ret 4\n";
  const char *bad="air 3\nfn spin u64\nblock 0\n"
    "0 = imm u64 0 0 0 0 0\n"
    "1 = x64_pause u64 0 0 0 1 0\nret 0\n";
  const AirTarget targets[]={AIR_TARGET_X64_SYSV,AIR_TARGET_X64_WIN64,
                            AIR_TARGET_AARCH64,AIR_TARGET_RV64};
  assert(!air_text_parse(bad,strlen(bad),NULL));
  for (size_t t=0;t<sizeof targets/sizeof *targets;t++) {
    AirTextProgram *p=air_text_parse(text,strlen(text),NULL);
    assert(p && !air_text_function(p)->nasms);
    AirMachineCode code={0};
    AirCompileError error={0};
    AirRelocs relocs={0};
    int ok=air_compile_detailed(targets[t],air_text_function(p),&code,&relocs,&error);
    if(t>=2)assert(!ok && error.message);
    else {
      assert(ok && !relocs.count);
      unsigned pauses=0;
      for(size_t n=1;n<code.size;n++)
        if(code.bytes[n-1]==0xf3 && code.bytes[n]==0x90)pauses++;
      assert(pauses==1);
#if defined(__linux__) && defined(__x86_64__)
      run_pause(targets[t],&code);
#endif
    }
    air_relocs_dispose(&relocs);
    air_machine_code_dispose(&code);
    air_text_free(p);
  }
}

static void x64_abi_register_roles(void) {
  const AirX64AbiProfile *s=&air_x64_sysv_profile,*w=&air_x64_win64_profile;
  static const uint8_t s_args[]={7,6,2,1,8,9},w_args[]={1,2,8,9};
  static const uint8_t s_saved[]={3,12,13,14,15},w_saved[]={3,6,7,12,13,14,15};
  assert(air_x64_abi_profile_valid(s) && air_x64_abi_profile_valid(w));
  assert(s->n_arg_gprs==sizeof s_args && w->n_arg_gprs==sizeof w_args);
  assert(!memcmp(s->arg_gprs,s_args,sizeof s_args) && !memcmp(w->arg_gprs,w_args,sizeof w_args));
  assert(s->n_arg_xmms==8 && w->n_arg_xmms==4);
  assert(s->n_saved_gprs==sizeof s_saved && w->n_saved_gprs==sizeof w_saved);
  assert(!memcmp(s->saved_gprs,s_saved,sizeof s_saved) && !memcmp(w->saved_gprs,w_saved,sizeof w_saved));
  assert(s->n_saved_xmms==0 && w->n_saved_xmms==10);
  for(unsigned i=0;i<w->n_saved_xmms;i++)assert(w->saved_xmms[i]==i+6);
  assert(s->scratch_xmms[0]==14 && s->scratch_xmms[1]==15 &&
         w->scratch_xmms[0]==4 && w->scratch_xmms[1]==5);
  assert(air_x64_abi_saved_gpr(w,6) && !air_x64_abi_saved_gpr(s,6));
  assert(air_x64_abi_saved_gpr(s,15) && air_x64_abi_saved_gpr(w,15));
  assert(air_x64_abi_reserved_gpr(s,4) && air_x64_abi_reserved_gpr(w,5));
  assert(!air_x64_abi_reserved_gpr(s,16) && !air_x64_abi_reserved_gpr(w,3));

  /* SysV deliberately reuses RDX and XMM0 across the argument/result
     boundary. Win64 scalar results also use RAX/XMM0. */
  assert(s->n_result_gprs==2 && s->result_gprs[0]==0 && s->result_gprs[1]==2);
  assert(s->n_result_xmms==2 && s->result_xmms[0]==0 && s->result_xmms[1]==1);
  assert(w->n_result_gprs==1 && w->result_gprs[0]==0);
  assert(w->n_result_xmms==1 && w->result_xmms[0]==0);

  AirX64AbiProfile bad=*w;
  assert(!air_x64_abi_profile_valid(NULL));
  bad.n_arg_gprs=AIR_X64_MAX_GPR_ARGS+1;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.n_saved_xmms=AIR_X64_MAX_SAVED_XMMS+1;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.n_arg_xmms=16;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.arg_gprs[1]=bad.arg_gprs[0];assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.arg_gprs[0]=16;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.arg_gprs[0]=4;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.saved_gprs[0]=bad.arg_gprs[0];assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.saved_xmms[1]=bad.saved_xmms[0];assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.scratch_xmms[0]=bad.scratch_xmms[1];assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.scratch_xmms[0]=bad.saved_xmms[0];assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.scratch_xmms[0]=0;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.reserved_gprs=0;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.saved_gprs[bad.n_saved_gprs++]=0;assert(!air_x64_abi_profile_valid(&bad));
  bad=*s;bad.result_gprs[1]=bad.saved_gprs[0];assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.result_xmms[0]=6;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.result_gprs[0]=4;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.result_gprs[0]=5;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.result_gprs[0]=16;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.result_xmms[0]=16;assert(!air_x64_abi_profile_valid(&bad));
  bad=*s;bad.result_gprs[1]=bad.result_gprs[0];assert(!air_x64_abi_profile_valid(&bad));
  bad=*s;bad.result_xmms[1]=bad.result_xmms[0];assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.n_result_gprs=0;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.n_result_gprs=3;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.n_result_xmms=3;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.stack.entry_residue=0;assert(!air_x64_abi_profile_valid(&bad));
  bad=*w;bad.stack.home_bytes=24;assert(!air_x64_abi_profile_valid(&bad));
}

static void x64_abi_stack_contract(void) {
  const AirX64StackPolicy *s=&air_x64_sysv_profile.stack,*w=&air_x64_win64_profile.stack;
  /* A model-only example of the original fixed arity 32760-byte bound.
     The existing TempleOS signature planner owns its fallback to callers. */
  static const AirX64StackPolicy fixed={
    .slot_bytes=8,.call_alignment=8,.entry_residue=0,
    .max_callee_pop=32760,.cleanup=AIR_X64_STACK_CALLEE_FIXED,
  };
  assert(s->slot_bytes==8 && w->slot_bytes==8);
  assert(s->call_alignment==16 && w->call_alignment==16);
  assert(s->entry_residue==8 && w->entry_residue==8);
  assert(s->home_bytes==0 && w->home_bytes==32);
  assert(s->cleanup==AIR_X64_STACK_CALLER && w->cleanup==AIR_X64_STACK_CALLER);
  assert(air_x64_stack_policy_valid(&fixed));
  AirX64StackPolicy bad=*w;
  assert(!air_x64_stack_policy_valid(NULL));
  bad.slot_bytes=4;assert(!air_x64_stack_policy_valid(&bad));
  bad=*w;bad.call_alignment=0;assert(!air_x64_stack_policy_valid(&bad));
  bad=*w;bad.call_alignment=12;assert(!air_x64_stack_policy_valid(&bad));
  bad=*w;bad.call_alignment=32;bad.entry_residue=24;assert(!air_x64_stack_policy_valid(&bad));
  bad=*w;bad.home_bytes=31;assert(!air_x64_stack_policy_valid(&bad));
  bad=*w;bad.home_bytes=UINT32_MAX-7;assert(!air_x64_stack_policy_valid(&bad));
  bad=*w;bad.max_callee_pop=32;assert(!air_x64_stack_policy_valid(&bad));
  bad=*w;bad.cleanup=(AirX64StackCleanup)2;assert(!air_x64_stack_policy_valid(&bad));
  bad=fixed;bad.home_bytes=32;assert(!air_x64_stack_policy_valid(&bad));
  bad=fixed;bad.max_callee_pop=0;assert(!air_x64_stack_policy_valid(&bad));
  bad=fixed;bad.max_callee_pop=65535;assert(!air_x64_stack_policy_valid(&bad));
  bad=fixed;bad.max_callee_pop=65536;assert(!air_x64_stack_policy_valid(&bad));

  AirX64StackPop out={7,7};
  assert(!air_x64_stack_pop(s,8,false,NULL));
  assert(!air_x64_stack_pop(NULL,8,false,&out));
  assert(!air_x64_stack_pop(&bad,8,false,&out));
  assert(!air_x64_stack_pop(w,UINT64_MAX,false,&out));
  assert(!air_x64_stack_pop(w,UINT64_C(1)<<63,false,&out));
  assert(out.caller_bytes==7 && out.callee_bytes==7);
  assert(air_x64_stack_pop(w,UINT64_C(2147483584),true,&out));
  assert(out.caller_bytes==UINT32_C(2147483616) && out.callee_bytes==0);
  assert(!air_x64_stack_pop(w,UINT64_C(2147483592),true,&out));
  assert(out.caller_bytes==UINT32_C(2147483616) && out.callee_bytes==0);
  bad=fixed;bad.max_callee_pop=65528;
  assert(air_x64_stack_pop(&bad,65528,false,&out) && out.callee_bytes==65528);
  assert(!air_x64_stack_pop(&bad,65536,false,&out) && out.callee_bytes==65528);

  /* Check all byte counts around the policy and encoding boundaries.
     Calls that fail must not leave a partial cleanup plan in the output. */
  const AirX64StackPolicy *policies[]={s,w,&fixed};
  for(unsigned p=0;p<sizeof policies/sizeof *policies;p++)
    for(unsigned va=0;va<2;va++)
      for(unsigned bytes=0;bytes<=65536;bytes++){
        out=(AirX64StackPop){13,23};
        bool valid=bytes%8==0 && (p<2 || (!va && bytes<=32760));
        assert(air_x64_stack_pop(policies[p],bytes,va!=0,&out)==valid);
        if(!valid)assert(out.caller_bytes==13 && out.callee_bytes==23);
        else if(p==2)assert(out.caller_bytes==0 && out.callee_bytes==bytes);
        else assert(out.caller_bytes==bytes+(p==1?32:0) && out.callee_bytes==0);
      }
}

static void x64_abi_register_homes(void) {
  /* Keep one GP and one XMM virtual home live across a callback, using
     the public AIR producer API to supply visible use counts. */
  static const char text[]="air 3\nfn preserve f64 u64 f64 i64\n"
    "slot f64\nslot i64\ncall 0 0 0 0 0 0 0 -1 0 0\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg f64 0 0 0 0 1\n2 = arg i64 0 0 0 0 2\n"
    "3 = vset f64 1 0 0 0 0\n4 = vset i64 2 0 0 0 1\n5 = call u64 0 0 0 0 0\n"
    "6 = vget f64 0 0 0 0 0\n7 = vget i64 0 0 0 0 1\n"
    "8 = i2f f64 7 0 0 0 0\n9 = fadd f64 6 8 0 0 0\nret 9\n";
  const AirTarget targets[]={AIR_TARGET_X64_SYSV,AIR_TARGET_X64_WIN64};
  for(unsigned t=0;t<sizeof targets/sizeof *targets;t++){
    AirTextProgram *p=air_text_parse(text,sizeof text-1,NULL);
    assert(p);
    AirFunction *f=air_text_function(p);
    assert(f->nvars==2);
    f->vars[0].uses=f->vars[1].uses=4;
    AirMachineCode code={0};
    assert(air_compile_detailed(targets[t],f,&code,NULL,NULL));
    unsigned push=0,pop=0,save=0,restore=0;
    for(size_t n=0;n<code.size;n++){
      push+=code.bytes[n]==0x53; /* push rbx */
      pop+=code.bytes[n]==0x5b; /* pop rbx */
      if(n+3>=code.size||code.bytes[n]!=0xf3||code.bytes[n+1]!=0x0f||
         ((code.bytes[n+3]>>3)&7)!=6)continue;
      save+=code.bytes[n+2]==0x7f; /* movdqu xmm6 -> save slot */
      restore+=code.bytes[n+2]==0x6f;
    }
    assert(push&&pop&&save==t&&restore==t);
    air_machine_code_dispose(&code);
    air_text_free(p);
  }
}

static void x64_native_fragments(void) {
  /* No caller-provided bytes. Exercise the low-level AIR contract without
     the C23 frontend or either assembler. */
  AirRawAsm fragments[]={
    {.x64_fragment=AIR_X64_FRAGMENT_THREAD_FENCE},
    {.x64_fragment=AIR_X64_FRAGMENT_SIGNAL_FENCE}
  };
  AirValue values[]={
    {.op=AIR_IMM,.type=AIR_U64,.imm=42},
    {.op=AIR_RAW_ASM,.type=AIR_U64,.aux=0},
    {.op=AIR_RAW_ASM,.type=AIR_U64,.aux=1}
  };
  AirBlock blocks[]={{.start=0,.end=3,.exit=AIR_RET,.result=0}};
  AirFunction f={AIR_LITERAL(values,blocks),.asms=fragments,.nasms=2};
  AirMachineCode code={0};
  AirRelocs rel={0};
  AirCompileError error={0};
  static const uint8_t expected[]={0x0f,0xae,0xf0,0x90};
  for(unsigned pass=0;pass<2;pass++){
    assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&code,&rel,&error));
    assert(!rel.count);
    unsigned found=0;
    for(size_t i=0;i+sizeof expected<=code.size;i++)
      found+=!memcmp(code.bytes+i,expected,sizeof expected);
    assert(found==1);
    assert(!fragments[0].bytes&&!fragments[0].len&&!fragments[1].bytes&&!fragments[1].len);
    air_machine_code_dispose(&code);
    air_relocs_dispose(&rel);
  }
  assert(!air_compile_detailed(AIR_TARGET_X64_WIN64,&f,&code,&rel,&error));
  assert(error.message&&strstr(error.message,"x86-64 SysV"));
  assert(!code.bytes&&!rel.count);
  fragments[0].bytes=expected;
  fragments[0].len=sizeof expected;
  assert(!air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&code,&rel,&error));
  assert(error.message&&strstr(error.message,"cannot carry raw bytes"));
  assert(!code.bytes&&!rel.count);
  fragments[0].bytes=NULL;
  fragments[0].len=0;
  fragments[0].x64_fragment=255;
  assert(!air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&code,&rel,&error));
  assert(!code.bytes&&!rel.count);
}

static void fixed_memory_text_modes(void) {
  static const struct {int aux; uint64_t n; unsigned b,c; int ok;} cases[]={
    {256,1,1,0,1},{256,128,1,0,1},{512,7,0,0,1},{767,128,0,0,1},
    {768,32,1,0,1},{0,8,1,0,0},{257,8,1,0,0},{769,8,1,0,0},
    {1024,8,1,0,0},{-1,8,1,0,0},{65792,8,1,0,0},
    {256,0,1,0,0},{256,129,1,0,0},{768,UINT64_MAX,1,0,0},
    {512,8,1,0,0},{256,8,1,1,0}
  };
  for (unsigned i=0;i<sizeof cases/sizeof *cases;i++) {
    char text[256];
    int n=snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
      "2 = memory u64 0 %u %u %d %llu\nret 0\n",cases[i].b,cases[i].c,
      cases[i].aux,(unsigned long long)cases[i].n);
    AirTextProgram *p=air_text_parse(text,n,NULL);
    assert(!!p==cases[i].ok);
    if(p){const AirValue *v=&air_text_function(p)->v[2];
      assert(v->op==AIR_MEMORY && v->aux==cases[i].aux && v->imm==cases[i].n);
      air_text_free(p);}
  }
  static const char *old_names[]={"memcpy_small","memset_small","memcmp_small"};
  for(unsigned i=0;i<3;i++){
    char text[256];int n=snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
      "2 = %s u64 0 1 0 0 8\nret 0\n",old_names[i]);
    assert(!air_text_parse(text,n,NULL));
  }
}

int main(void) {
  x64_native_fragments();
  x64_abi_register_roles();
  x64_abi_stack_contract();
  x64_abi_register_homes();
  all_opcodes();
  fixed_memory_text_modes();
  semantic_text();
  explicit_segments();
  explicit_atomic_exchange();
  explicit_x64_pause();
  explicit_prefetch();
  relocs();
  diagnostics();
  risc_leaf_frames();
  return 0;
}
