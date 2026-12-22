#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_inline.h"
#include "air/bytecode.h"
#include "air/jvm.h"
#include "air/text.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
#include <sys/mman.h>
#endif

#define A(operation,ty,...) {.op=AIR_##operation,.type=AIR_##ty,__VA_ARGS__}
#define VM(width) ((width) | AIR_MEM_VOLATILE)

/* Direct frame loads could otherwise be folded after a store, deduplicated
 * with a prior load, or replaced by a promoted home. One read is unused. */
static void frame_accesses(AirTarget target, int schedule) {
  AirValue v[]={
    A(FRAME_ADDR,U64,.imm=(uint64_t)-8),
    A(IMM,U64,.imm=19),
    A(STORE,U64,.aux=VM(8),.a=0,.b=1,.line=20),
    A(LOAD,U64,.aux=VM(8),.a=0,.line=30),
    A(LOAD,U64,.aux=VM(8),.a=0,.line=40),
    A(IMM,U64,.imm=23),
    A(STORE,U64,.aux=VM(8),.a=0,.b=5,.line=50),
    A(LOAD,U64,.aux=VM(8),.a=0,.line=60),
    A(ADD,U64,.a=4,.b=7),
  };
  AirBlock b[]={{.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=8}};
  AirFunction f={AIR_LITERAL(v,b),.frame_size=8,.is_aot=schedule!=0,
    .x64_opt_flags=schedule==1?AIR_X64_OPT_NO_EGRAPH:0};
  AirMachineCode mc={0};
  assert(air_compile(target,&f,&mc));
  unsigned count=0;
  static const AirOp expected[]={AIR_STORE,AIR_LOAD,AIR_LOAD,AIR_STORE,AIR_LOAD};
  for(unsigned i=0;i<f.nv;i++){
    if(!air_mem_is_volatile(&v[i]))continue;
    assert(count<AIR_ARRAY_COUNT(expected) && v[i].op==expected[count] &&
           v[i].aux==VM(8) && v[i].line==(int)(10*count+20));
    ++count;
  }
  assert(count==5);
#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
  if(target==AIR_TARGET_X64_SYSV) {
    void *p=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(p!=MAP_FAILED);
    memcpy(p,mc.bytes,mc.size);
    assert(mprotect(p,mc.size,PROT_READ|PROT_EXEC)==0);
    assert(((uint64_t (*)(void))p)()==42);
    assert(munmap(p,mc.size)==0);
  }
#endif
  air_machine_code_dispose(&mc);
}

static void rejected_boundaries(void) {
  AirValue v[]={A(IMM,U64,.imm=1),A(LOAD,U64,.a=0,.aux=VM(1),.line=17)};
  AirBlock b[]={{.end=2,.exit=AIR_RET,.result=1}};
  AirFunction f={AIR_LITERAL(v,b)};
  AirMachineCode mc={0};
  AirBytecodeBuffer bytes={0};
  AirCompileError err={0};
  static const AirTarget targets[]={AIR_TARGET_WASM32,AIR_TARGET_WASM64,
                                    AIR_TARGET_WASM64_AUX};
  assert(air_valid(&f));
  for(unsigned i=0;i<AIR_ARRAY_COUNT(targets);i++){
    assert(!air_compile_detailed(targets[i],&f,&mc,NULL,&err) && !mc.bytes &&
           err.line==17 && strstr(err.message,"volatile"));
  }
#if !defined(AIR_NO_WASM) || !AIR_NO_WASM
  const AirWasmJitOptions poll={0};
  assert(!air_compile_wasm_jit_runtime(&f,&mc,NULL,&err,&poll) && !mc.bytes &&
         err.line==17 && strstr(err.message,"memory mode"));
#endif
  assert(!air_compile_jvm(&f,"VolatileTest","value",&mc,&err) && !mc.bytes &&
         err.line==17 && strstr(err.message,"memory mode"));
  assert(air_bytecode_encode_memory(&f,16,&bytes,NULL)==AIR_BYTECODE_UNSUPPORTED && !bytes.bytes);
  const char *text="air 3\nfn f u64\nblock 0\n"
    "0 = imm u64 0 0 0 0 1\n1 = load u64 0 0 0 65 0\nret 1\n";
  AirTextError e={0};
  assert(!air_text_parse(text,strlen(text),&e) && strstr(e.message,"requires explicit"));
  v[1].aux=VM(16); /* The metadata isn't a load width. */
  assert(!air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&mc,NULL,&err) && !mc.bytes);
  v[1].aux=1|128; /* Undefined flags are never silently interpreted. */
  assert(!air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&mc,NULL,&err) && !mc.bytes);
  f.skip_verify=1;
  for (unsigned invalid=0; invalid<5; ++invalid) {
    v[1].aux=invalid==0 ? 1|128 : invalid==1 ? VM(0) : invalid==2 ? VM(1)|32 : VM(1);
    v[1].imm=invalid==3 ? 1 : 0;
    v[1].a=invalid==4 ? 1 : 0;
    for (AirTarget t=AIR_TARGET_AARCH64; t<=AIR_TARGET_RV64; ++t) {
      assert(!air_compile_detailed(t,&f,&mc,NULL,&err) && !mc.bytes &&
             err.message);
    }
    assert(!air_compile_detailed(AIR_TARGET_S390X,&f,&mc,NULL,&err) && !mc.bytes &&
           err.line==17 && err.message);
  }
}

static void inline_unused(void) {
  uint8_t abi[]={0};
  AirValue v[]={A(ARG,U64,.imm=0),A(LOAD,U64,.a=0,.aux=VM(1)),A(IMM,U64,.imm=42)};
  AirBlock b[]={{.end=3,.exit=AIR_RET,.result=2}};
  AirFunction f={AIR_LITERAL(v,b),.argc=1,.param_f64=abi};
  AirInlineLeaf leaf;
  assert(!air_inline_extract(&f,&leaf));
}

int main(void) {
  for(int mode=0;mode<3;mode++) {
    frame_accesses(AIR_TARGET_X64_SYSV,mode);
    frame_accesses(AIR_TARGET_X64_WIN64,mode);
    if (mode!=1) { /* RISC selects linear FAST or AOT EGRAPH. */
      frame_accesses(AIR_TARGET_AARCH64,mode);
      frame_accesses(AIR_TARGET_RV64,mode);
      frame_accesses(AIR_TARGET_S390X,mode);
    }
  }
  rejected_boundaries();
  inline_unused();
  puts("volatile AIR memory: ordered width, frame, version and inline boundaries");
  return 0;
}
