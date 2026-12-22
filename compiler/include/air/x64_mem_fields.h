#ifndef AIR_X64_MEM_FIELDS_H
#define AIR_X64_MEM_FIELDS_H
#include <stdbool.h>
#include <stdint.h>

/* Resolved base(+index*scale)+disp in a 32/64-bit address. Prefixes and
 * the extended-register fields belong to the instruction caller. On bad
 * arguments returns zero without writing; on success emits only ModR/M,
 * optional SIB and displacement (at most six bytes). */
typedef struct {
  int base,index;
  unsigned reg_field,scale;
  int64_t displacement;
  bool force_disp32;
} AirX86ResolvedAddr;
/* The instruction clients pick the prefix and relocation policy. Keeping
 * the bytes through SIB separate from displacement lets IAS mark a fixup
 * at the right position without first emitting or reparsing a statement. */
typedef struct { unsigned char bytes[2], size, disp; } AirX86AddrLayout;
static inline AirX86AddrLayout air_x86_address_layout(int base,int index,unsigned shift,
                                 unsigned reg,int64_t displacement,
                                 unsigned disp_width,bool symbolic) {
  AirX86AddrLayout l={0};
  int b=base<0?5:base&7;
  bool sib=index>=0||base<0||b==4;
  l.disp=disp_width?disp_width:
         (symbolic||base<0)?4:(!displacement&&b!=5)?0:
         displacement>=-128&&displacement<=127?1:4;
  unsigned mod=base<0?0:l.disp==4?2:l.disp;
  l.bytes[l.size++]=(unsigned char)((mod<<6)|((reg&7)<<3)|(sib?4:(unsigned)b));
  if(sib)l.bytes[l.size++]=(unsigned char)((shift<<6)|((unsigned)(index<0?4:index&7)<<3)|(unsigned)b);
  return l;
}
static inline unsigned air_x86_encode_address(const AirX86ResolvedAddr *a,unsigned char dst[6]) {
  if(!a||!dst||a->base<0||a->base>15||a->index< -1||a->index>15||a->index==4||
     a->reg_field>15||a->displacement<INT32_MIN||a->displacement>INT32_MAX||
     (a->scale!=1&&(a->index<0||(a->scale!=2&&a->scale!=4&&a->scale!=8))))return 0;
  unsigned shift=a->scale==8?3:a->scale==4?2:a->scale==2?1:0;
  AirX86AddrLayout l=air_x86_address_layout(a->base,a->index,shift,a->reg_field,a->displacement,
                              a->force_disp32?4:0,false);
  dst[0]=l.bytes[0];
  if(l.size==2)dst[1]=l.bytes[1];
  uint32_t bits=(uint32_t)a->displacement;
  for(unsigned i=0;i<l.disp;++i)dst[l.size+i]=(unsigned char)(bits>>(8*i));
  return (unsigned)l.size+l.disp;
}
#endif
