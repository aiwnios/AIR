#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void all_opcodes(void) {
  for (int op=0;op<AIR_OP_COUNT;op++) {
    int aux=0, imm=0;
    switch (op) {
    case AIR_SEXT: case AIR_ZEXT: case AIR_LOAD: case AIR_STORE: case AIR_ATOMIC_RMW:
    case AIR_BOUNDS_CHECK: aux=4; break;
    case AIR_PIN_GET: case AIR_PIN_SET: aux=12; break;
    case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL: case AIR_MEMCMP_SMALL: imm=8; break;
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
    if (op == AIR_STACK_ALLOC)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 16\n"
        "2 = stack_alloc u64 0 0 0 16 0\nret 1\n");
    if (op == AIR_SYSV_VA_START)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nflags 1 0 0 0\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 0\n"
        "2 = sysv_va_start u64 0 0 0 0 0\nret 1\n");
    if (op == AIR_X64_CTZ)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = x64_ctz u64 0 0 0 8 0\nret 2\n");
    if (op == AIR_FCONVERT)
      n = snprintf(text,sizeof text,"air 3\nfn f f64 f32\nblock 0\n"
        "0 = arg f32 0 0 0 0 0\n1 = imm i64 0 0 0 0 7\n"
        "2 = fconvert f64 0 0 0 0 0\nret 2\n");
    if (op == AIR_V128_BIN_MEM)
      n = snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
        "2 = v128_bin_mem u64 0 1 1 2 0\nret 0\n");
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
    assert(n>0 && n<(int)sizeof text);
    AirTextError error;
    AirTextProgram *p=air_text_parse(text,n,&error);
    if (!p) fprintf(stderr,"%s: %u %s\n",name,error.line,error.message);
    assert(p);
    AirFunction *f=air_text_function(p);
    assert(f->nv == 3 && f->v[2].op == (AirOp)op);
#if AIR_EXPERIMENTAL_E2K_PACKED
    if (op == AIR_V128_ARITH_MEM)
      assert((f->target_features & AIR_FEATURE_E2K_QP) &&
             f->v[2].imm==16 && f->v[2].aux==AIR_VEC_SUB64);
#endif
    air_text_free(p);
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

  const char *odd_raw="air 3\nfn f u64\nraw 90 0 0\nblock 0\n"
    "0 = raw_asm u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 42\nret 1\n";
  p=air_text_parse(odd_raw,strlen(odd_raw),NULL);
  assert(p);
  assert(!air_compile_detailed(AIR_TARGET_RV64,air_text_function(p),&code,&r,&error));
  assert(error.line==5 && strstr(error.message,"unaligned inline assembly"));
  assert(!code.bytes && !r.items);
  air_text_free(p);
}

static uint32_t instruction(const unsigned char *p) {
  return (uint32_t)p[0] | (uint32_t)p[1]<<8 |
         (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}

static void risc_leaf_frames(void) {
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

int main(void) {
  all_opcodes();
  relocs();
  diagnostics();
  risc_leaf_frames();
  return 0;
}
