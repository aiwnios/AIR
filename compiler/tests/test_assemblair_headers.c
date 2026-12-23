/* Assemblair-facing public headers compile and behave as standalone AIR
 * headers, without the Aiwnios source tree. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "air/risc64_bits.h"
#include "air/x64_addr16.h"
#include "air/x64_mem_fields.h"

int main(void) {
  /* risc64_bits packs fields in architectural order. */
  assert(rv_r(0x33u, 1, 2, 3) ==
         (0x33u | (1u << 7) | (2u << 15) | (3u << 20)));
  assert(rv_i(0x03u, 4, 5, -1) ==
         (0x03u | (4u << 7) | (5u << 15) | (0xfffu << 20)));

  /* x64 USE16 ModR/M: [bx+si] is rm 0 with no displacement. */
  AirX86Addr16 a = {.base = 3, .index = 6, .displacement = 0, .reg_field = 0};
  unsigned char modrm[4] = {0};
  int64_t disp = -1;
  assert(air_x86_addr16(&a, modrm, &disp) == 1);
  assert(modrm[0] == 0x00 && disp == 0);
  assert(air_x86_addr16(NULL, modrm, &disp) == -1);

  /* 32/64-bit address: base+index*scale+disp emits ModR/M and SIB. */
  AirX86ResolvedAddr r = {.base = 7, .index = 6, .scale = 8,
                          .reg_field = 0, .displacement = 0};
  unsigned char out[6] = {0};
  unsigned n = air_x86_encode_address(&r, out);
  assert(n == 2 && out[0] == 0x04 && out[1] == 0xf7);

  puts("assemblair headers: ok");
  return 0;
}
