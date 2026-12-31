#undef NDEBUG
/* Relocation-array capacity: a pre-reserved data-address relocation set plus
 * interleaved function relocations must never shrink the array (heap overflow
 * regression; run under ASan to catch an overrun). */
#include "air/air.h"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#define V(o,x,i,m) {.op=AIR_##o,.type=AIR_U64,.a=x,.imm=i,.aux=m}

/* A linker's table-index relocation, including an index whose transient
 * placeholder is zero, must remain live in both conditional terminators. */
static void check_symbolic_branch(unsigned is_switch, unsigned tagged, uint64_t bits) {
  AirValue v[]={
      {.op=AIR_IMM,.type=AIR_U64,.imm=bits,
       .symbol_kind=tagged?AIR_SYMBOL_WASM_TABLE:AIR_SYMBOL_NONE,.symbol_id=tagged?17u:0u},
      {.op=AIR_IMM,.type=AIR_U64,.imm=11},{.op=AIR_IMM,.type=AIR_U64,.imm=23}};
  AirBlock b[]={{.end=1,.exit=is_switch?AIR_SWITCH:AIR_JNZ,.result=0,.target=is_switch?0u:2u},
                {.start=1,.end=2,.exit=AIR_RET,.result=1},
                {.start=2,.end=3,.exit=AIR_RET,.result=2}};
  AirSwitch sw={.count=1,.default_block=1};
  AirSwitchCase sc={.key=7,.block=2};
  AirFunction f={AIR_LITERAL(v,b)};
  if(is_switch){f.switches=&sw;f.nswitches=1;f.switchcap=1;f.switch_cases=&sc;
                f.nswitch_cases=1;f.switch_casecap=1;}
  AirWasmRuntimeProfile prof={0};
  prof.memory32=prof.plain_calls=prof.object_relocs=1;
  AirMachineCode body={0}; AirRelocs relocs={0}; AirCompileError err={0};
  assert(air_compile_wasm_bundle_body_ex(&f,&body,&relocs,&err,&prof,UINT64_C(1048576)));
  assert(relocs.count==tagged);
  if(tagged){
    assert(relocs.items[0].kind==AIR_RELOC_WASM_TABLE && relocs.items[0].id==17u);
    assert(relocs.items[0].site && relocs.items[0].site+10u<=body.size);
    assert(body.bytes[relocs.items[0].site-1u]==0x42);
  }
  air_machine_code_dispose(&body);free(relocs.items);
}

int main(void) {
  /* v0 callee, v1/v2 data addresses (pre-reserved, and call arguments so
   * both stay live), v3 call (records a function reloc after them), v4
   * combines the two addresses. */
  AirValue v[] = {
    V(IMM, 0, UINT64_C(1048576) + 5, 0),
    V(DATA_ADDR, 0, 0, 0),
    V(DATA_ADDR, 0, 8, 0),
    V(CALL, 0, 0, 0),
    V(ADD, 1, 2, 0),
  };
  AirBlock b = {.start = 0, .end = 5, .exit = AIR_RET, .result = 4};
  AirCall calls[] = {{.arg_start = 0, .nargs = 2, .is_short = 0}};
  AirCallArg call_args[] = {{.val = 1}, {.val = 2}};
  AirFunction f = {.v = v, .nv = 5, .block = &b, .nb = 1, .argc = 0,
                   .calls = calls, .ncalls = 1,
                   .call_args = call_args, .ncall_args = 2};
  AirWasmRuntimeProfile prof = {0};
  prof.plain_calls = 1;
  prof.object_relocs = 1;
  AirMachineCode body = {0};
  AirRelocs relocs = {0};
  AirCompileError err = {0};
  if (!air_compile_wasm_bundle_body_ex(&f, &body, &relocs, &err, &prof,
                                      UINT64_C(1048576))) {
    fprintf(stderr, "compile failed: %s\n", err.message ? err.message : "?");
    return 1;
  }
  assert(relocs.count == 3);
  assert(relocs.cap >= relocs.count);
  unsigned func = 0, data = 0;
  for (size_t i = 0; i < relocs.count; ++i) {
    const AirReloc *r = &relocs.items[i];
    assert(r->site < body.size);
    if (r->kind == AIR_RELOC_WASM_FUNC) {
      /* Padded 5-byte LEB placeholder after the call opcode. */
      assert(r->site >= 1 && body.bytes[r->site - 1] == 0x10);
      for (unsigned j = 0; j < 4; ++j) assert(body.bytes[r->site + j] & 0x80);
      assert(body.bytes[r->site + 4] == 0x00);
      func++;
    } else {
      assert(r->kind == AIR_RELOC_WASM_I64);
      /* Untouched 10-byte i64.const placeholder. */
      assert(body.bytes[r->site - 1] == 0x42);
      for (unsigned j = 0; j < 9; ++j) assert(body.bytes[r->site + j] == 0x80);
      assert(body.bytes[r->site + 9] == 0x00);
      data++;
    }
  }
  assert(func == 1 && data == 2);
  air_machine_code_dispose(&body);
  free(relocs.items);
  for(unsigned sw=0;sw<=1;sw++)
    for(unsigned tag=0;tag<=1;tag++)
      for(unsigned bits=0;bits<=7;bits+=7) check_symbolic_branch(sw,tag,bits);
  puts("AIR_WASM_RELOCS_PASS");
  return 0;
}
