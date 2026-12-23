#ifndef AIR_C23_BIT_INTRINSICS_H
#define AIR_C23_BIT_INTRINSICS_H

#include <string.h>

/* The input's converted unsigned type carries the width into CIR. */
typedef enum { FE_BIT_NONE, FE_BIT_CTZ, FE_BIT_CLZ, FE_BIT_POPCOUNT, FE_BIT_BSWAP, FE_BIT_FFS, FE_BIT_PARITY, FE_BIT_CLRSB, FE_BIT_BSR32, FE_BIT_BSR64, FE_BIT_FIRST_LEADING_ONE } FeBitOp;

static inline FeBitOp fe_bit_intrinsic(const char *name,unsigned *bits,unsigned *rank) {
  static const struct { const char *name; FeBitOp op; unsigned bits,rank; } names[]={
    {"__builtin_stdc_first_leading_one",FE_BIT_FIRST_LEADING_ONE,0,0},
    {"__builtin_ia32_bsrsi",FE_BIT_BSR32,32,3},{"__builtin_ia32_bsrdi",FE_BIT_BSR64,64,5},
    {"__builtin_ctz",FE_BIT_CTZ,32,3},{"__builtin_ctzl",FE_BIT_CTZ,64,4},{"__builtin_ctzll",FE_BIT_CTZ,64,5},
    {"__builtin_clz",FE_BIT_CLZ,32,3},{"__builtin_clzl",FE_BIT_CLZ,64,4},{"__builtin_clzll",FE_BIT_CLZ,64,5},
    {"__builtin_popcount",FE_BIT_POPCOUNT,32,3},{"__builtin_popcountl",FE_BIT_POPCOUNT,64,4},{"__builtin_popcountll",FE_BIT_POPCOUNT,64,5},
    {"__builtin_bswap16",FE_BIT_BSWAP,16,2},{"__builtin_bswap32",FE_BIT_BSWAP,32,3},{"__builtin_bswap64",FE_BIT_BSWAP,64,4},
    {"__builtin_ffs",FE_BIT_FFS,32,3},{"__builtin_ffsl",FE_BIT_FFS,64,4},{"__builtin_ffsll",FE_BIT_FFS,64,5},
    {"__builtin_parity",FE_BIT_PARITY,32,3},{"__builtin_parityl",FE_BIT_PARITY,64,4},{"__builtin_parityll",FE_BIT_PARITY,64,5},
    {"__builtin_clrsb",FE_BIT_CLRSB,32,3},{"__builtin_clrsbl",FE_BIT_CLRSB,64,4},{"__builtin_clrsbll",FE_BIT_CLRSB,64,5}
  };
  for(unsigned n=0;n<sizeof names/sizeof *names;n++)if(!strcmp(name,names[n].name)){
    if(bits)*bits=names[n].bits;
    if(rank)*rank=names[n].rank;
    return names[n].op;
  }
  return FE_BIT_NONE;
}

#endif
