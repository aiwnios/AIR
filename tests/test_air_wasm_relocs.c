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
  puts("AIR_WASM_RELOCS_PASS");
  return 0;
}
