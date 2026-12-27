#undef NDEBUG
#include "../src/private.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* The public driver, direct backend, and alternate runtime APIs must all
 * reject the same marked input before producing or mutating output. */
typedef enum {
#if !defined(AIR_NO_WASM) || !AIR_NO_WASM
  WASM32_PUBLIC, WASM64_PUBLIC, WASM_AUX_PUBLIC, WASM_BACKEND,
  WASM_JIT, WASM_CUSTOM_JIT, WASM_BODY, WASM_CUSTOM_BODY,
#endif
  NENTRIES
} Entry;

static const char *names[] = {
#if !defined(AIR_NO_WASM) || !AIR_NO_WASM
  "wasm32", "wasm64", "wasm64-aux", "wasm-backend",
  "wasm-jit", "wasm-custom-jit", "wasm-body", "wasm-custom-body",
#endif

};

static int compile(Entry e, AirFunction *f, AirFunction *plain /*unused*/,
                   AirMachineCode *out, AirRelocs *rs, AirCompileError *err) {
#if !defined(AIR_NO_WASM) || !AIR_NO_WASM
  const AirWasmRuntimeProfile profile={.import_module="custom",.memory_sym="heap"};
  const AirWasmJitOptions jit={.profile=&profile};
#endif
  switch(e){
#if !defined(AIR_NO_WASM) || !AIR_NO_WASM
  case WASM32_PUBLIC: return air_compile_detailed(AIR_TARGET_WASM32,f,out,rs,err);
  case WASM64_PUBLIC: return air_compile_detailed(AIR_TARGET_WASM64,f,out,rs,err);
  case WASM_AUX_PUBLIC: return air_compile_detailed(AIR_TARGET_WASM64_AUX,f,out,rs,err);
  case WASM_BACKEND: return air_compile_wasm(1,0,f,out,rs,err);
  case WASM_JIT: return air_compile_wasm_jit(f,out,rs,err,0,0,0);
  case WASM_CUSTOM_JIT: return air_compile_wasm_jit_runtime(f,out,rs,err,&jit);
  case WASM_BODY: return air_compile_wasm_bundle_body(f,out,rs,err);
  case WASM_CUSTOM_BODY: return air_compile_wasm_bundle_body_ex(f,out,rs,err,&profile,0);
#endif
  case NENTRIES: break;
  }
  return 0;
}

static void run(Entry e, AirOp op, int aux, int skip_verify) {
  /* The load has no result use, but it is still an observable access when
   * marked. */
  uint8_t abi[]={0};
  AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},
                {.op=AIR_IMM,.type=AIR_U64,.imm=42},
                {.op=op,.type=AIR_U64,.a=0,.b=op==AIR_STORE?1u:0u,.aux=aux,.line=37}};
  AirBlock b[]={{.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=1}};
  AirFunction f={AIR_LITERAL(v,b),.argc=1,.param_f64=abi,.is_aot=1,.skip_verify=skip_verify};
  AirValue qv[]={{.op=AIR_IMM,.type=AIR_U64,.imm=42}};
  AirBlock qb[]={{.end=1,.exit=AIR_RET}};
  AirFunction quiet={AIR_LITERAL(qv,qb)};
  unsigned char saved_v[sizeof(v)], saved_b[sizeof(b)];
  memcpy(saved_v,v,sizeof(v)); memcpy(saved_b,b,sizeof(b));
  AirMachineCode out={0}; AirRelocs rs={0}; AirCompileError err={0};
  int ordinary=aux==8;
  assert(aux!=8+AIR_MEM_VOLATILE || air_valid(&f));
  int ok=compile(e,&f,&quiet,&out,&rs,&err);
  if(ordinary){
    if(!ok) fprintf(stderr,"%s rejected ordinary control: %s\n",names[e],err.message);
    assert(ok && out.bytes && out.size);
    air_machine_code_dispose(&out); air_relocs_dispose(&rs);
  }else{
    const char *why=e<=WASM_AUX_PUBLIC ?
       (aux&AIR_MEM_VOLATILE ? "volatile AIR memory is unsupported on this target" :
                              "unknown AIR memory mode") : "unsupported AIR memory mode on this target";
    if(ok || !err.message || strcmp(err.message,why) || err.line!=37)
      fprintf(stderr,"%s: expected line37 %s; got success=%d line=%u msg=%s\n",
              names[e],why,ok,err.line,err.message?err.message:"(none)");
    assert(!ok && err.message && !strcmp(err.message,why) && err.line==37);
    assert(!out.bytes && !out.size && !rs.items && !rs.count);
    assert(!memcmp(saved_v,v,sizeof(v)) && !memcmp(saved_b,b,sizeof(b)));
  }
}

int main(void) {
  for(Entry e=0;e<NENTRIES;++e){
    run(e,AIR_LOAD,8,0);
    run(e,AIR_STORE,8,0);
    for(int skip=0;skip<=1;++skip){
      run(e,AIR_LOAD,8|AIR_MEM_VOLATILE,skip);
      run(e,AIR_STORE,8|AIR_MEM_VOLATILE,skip);
    }
    run(e,AIR_LOAD,8|(2*AIR_MEM_VOLATILE),1);
    run(e,AIR_STORE,8|(2*AIR_MEM_VOLATILE),1);
  }
  printf("virtual volatile boundaries: %u entries, %u positive/negative controls\n",
         (unsigned)NENTRIES,(unsigned)NENTRIES*8u);
  return 0;
}
