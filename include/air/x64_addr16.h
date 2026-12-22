#ifndef AIR_X64_ADDR16_H
#define AIR_X64_ADDR16_H
#include <stdint.h>

/* Resolved USE16 ModR/M payload, shared with the native HolyC assembler.
 * Returns 1..3 bytes or -1 without touching either output. A NULL output
 * supports sizing. The caller owns prefixes, opcodes and fixups. Keep
 * the legacy low-16-bit truncation (mode is selected from the full s64). */
typedef struct { int64_t base,index,displacement; unsigned reg_field; } AirX86Addr16;

static inline int air_x86_addr16(const AirX86Addr16 *a, unsigned char *dst, int64_t *disp_size) {
  if (!a) return -1;
  int rm;
  if ((a->base==3 || a->base==5) && (a->index==6 || a->index==7))
    rm=(a->base==5 ? 2 : 0)+(int)(a->index-6);
  else if (a->index==-1) {
    switch (a->base) {
      case 6: rm=4; break; case 7: rm=5; break;
      case -1: rm=6; break; case 3: rm=7; break;
      default: return -1;
    }
  } else return -1;
  unsigned mod=!a->displacement || rm==6 ? 0 :
               a->displacement>=-128 && a->displacement<=127 ? 1 : 2;
  unsigned n=rm==6 ? 2 : mod;
  if (dst) {
    dst[0]=(unsigned char)((mod<<6)|((a->reg_field&7)<<3)|(unsigned)rm);
    uint64_t bits=(uint64_t)a->displacement;
    for (unsigned j=0;j<n;++j) dst[1+j]=(unsigned char)(bits>>(8*j));
  }
  if (disp_size) *disp_size=n;
  return (int)(1+n);
}
#endif
