/* Freestanding Linux oracle. This C/Clang wrapper never assembles AIR IR. */
typedef unsigned long U64;
typedef unsigned char U8;
typedef U64 (*Access)(void *,long);
#define DECL(name) extern U64 name##_0(void *,long),name##_1(void *,long)
DECL(access_u8);
DECL(access_s16);
DECL(access_u32);
DECL(access_u64);
DECL(access_f32);
DECL(access_f64);
DECL(pure_across);
DECL(trap_order);
extern U64 frame_accesses_0(void),frame_accesses_1(void);

#define BOTH(name) {name##_0,name##_1}
static const struct {
  Access fn[2];
  unsigned width;
  unsigned base, written;
  long index;
  U64 expected, stored;
} cases[] = {
  {BOTH(access_u8),1,16,16,0,0xa9,0xa9},
  {BOTH(access_s16),2,16,16,0,(U64)-63,0xffc1},
  {BOTH(access_u32),4,5136,16,0,0xdeadbeef,0xdeadbeef},
  /* Only the low 32 bits of the supplied index are -2. */
  {BOTH(access_u64),8,32,16,0x1fffffffeL,0x8765432199abcdefUL,0x8765432199abcdefUL},
  {BOTH(access_f32),4,16,16,0,0xc03c0001,0xc03c0001},
  {BOTH(access_f64),8,16,16,0,0xc01923456789abcdUL,0xc01923456789abcdUL},
  {BOTH(pure_across),8,16,16,0,42,13},
};

int test(void) {
  U64 aligned[648];
  U8 *data=(U8 *)aligned;
  for (unsigned mode=0;mode<2;++mode) {
    for (unsigned i=0;i<sizeof cases/sizeof cases[0];++i) {
      for(unsigned j=0;j<sizeof aligned;++j) data[j]=(U8)(j*131u+33u);
      if (cases[i].fn[mode](data+cases[i].base,cases[i].index)!=cases[i].expected)
        return 2+i+16*mode;
      for(unsigned j=0;j<sizeof aligned;++j) {
        unsigned byte=j-cases[i].written;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        unsigned lane=cases[i].width-1-byte;
#else
        unsigned lane=byte;
#endif
        U8 expected=byte<cases[i].width ? (U8)(cases[i].stored>>(8*lane)) : (U8)(j*131u+33u);
        if(data[j]!=expected) return 48+i+16*mode;
      }
    }
  }
  if (frame_accesses_0()!=42 || frame_accesses_1()!=42) return 80;
  U64 v=19;
  return trap_order_0(&v,2)==80 && trap_order_1(&v,2)==80 && v==19 ? 0 : 81;
}
