#ifndef AIR_C23_BIT_INTRINSICS_H
#  define AIR_C23_BIT_INTRINSICS_H

#  include <stdbool.h>
#  include <string.h>

/* The input's converted unsigned type carries the width into CIR. */
typedef enum {
  FE_BIT_NONE, FE_BIT_CTZ, FE_BIT_CLZ, FE_BIT_POPCOUNT, FE_BIT_BSWAP,
  FE_BIT_FFS, FE_BIT_PARITY, FE_BIT_CLRSB, FE_BIT_BSR32, FE_BIT_BSR64,
  FE_BIT_FIRST_LEADING_ONE
} FeBitOp;

static inline bool fe_bit_width_suffix(const char *tail, unsigned *bits,
                                       unsigned *rank) {
  unsigned b, r;
  if (!tail[0]) {
    b = 32;
    r = 3;
  } else if (tail[0] == 'l' && !tail[1]) {
    b = 64;
    r = 4;
  } else if (tail[0] == 'l' && tail[1] == 'l' && !tail[2]) {
    b = 64;
    r = 5;
  } else {
    return false;
  }
  if (bits)
  *bits = b;
  if (rank)
  *rank = r;
  return true;
}

/* Match the suffix following "__builtin_ia32_". */
static inline FeBitOp fe_bit_ia32_suffix(const char *s, unsigned *bits,
                                         unsigned *rank) {
  if (s[0] != 'b' || s[1] != 's' || s[2] != 'r')
  return FE_BIT_NONE;
  if (s[3] == 's' && s[4] == 'i' && !s[5]) {
    if (bits)
    *bits = 32;
    if (rank)
    *rank = 3;
    return FE_BIT_BSR32;
  }
  if (s[3] == 'd' && s[4] == 'i' && !s[5]) {
    if (bits)
    *bits = 64;
    if (rank)
    *rank = 5;
    return FE_BIT_BSR64;
  }
  return FE_BIT_NONE;
}

/* Match the suffix following "__builtin_". */
static inline FeBitOp fe_bit_intrinsic_suffix(const char *s, unsigned *bits,
                                              unsigned *rank) {
  switch (s[0]) {
    case 'b' :
    if (strncmp(s, "bswap", 5))
    return FE_BIT_NONE;
    s += 5;
    if (s[0] == '1' && s[1] == '6' && !s[2]) {
      if (bits)
      *bits = 16;
      if (rank)
      *rank = 2;
      return FE_BIT_BSWAP;
    }
    if (s[0] == '3' && s[1] == '2' && !s[2]) {
      if (bits)
      *bits = 32;
      if (rank)
      *rank = 3;
      return FE_BIT_BSWAP;
    }
    if (s[0] == '6' && s[1] == '4' && !s[2]) {
      if (bits)
      *bits = 64;
      if (rank)
      *rank = 4;
      return FE_BIT_BSWAP;
    }
    return FE_BIT_NONE;
    case 'c' :
    if (s[1] == 't' && s[2] == 'z')
    return fe_bit_width_suffix(s + 3, bits, rank) ? FE_BIT_CTZ : FE_BIT_NONE;
    if (s[1] == 'l') {
      if (s[2] == 'z')
      return fe_bit_width_suffix(s + 3, bits, rank) ? FE_BIT_CLZ
      : FE_BIT_NONE;
      if (s[2] == 'r' && s[3] == 's' && s[4] == 'b')
      return fe_bit_width_suffix(s + 5, bits, rank) ? FE_BIT_CLRSB
      : FE_BIT_NONE;
    }
    return FE_BIT_NONE;
    case 'f' :
    if (s[1] == 'f' && s[2] == 's')
    return fe_bit_width_suffix(s + 3, bits, rank) ? FE_BIT_FFS : FE_BIT_NONE;
    return FE_BIT_NONE;
    case 'i' :
    if (!strncmp(s, "ia32_", 5))
    return fe_bit_ia32_suffix(s + 5, bits, rank);
    return FE_BIT_NONE;
    case 'p' :
    if (!strncmp(s, "popcount", 8))
    return fe_bit_width_suffix(s + 8, bits, rank) ? FE_BIT_POPCOUNT
    : FE_BIT_NONE;
    if (!strncmp(s, "parity", 6))
    return fe_bit_width_suffix(s + 6, bits, rank) ? FE_BIT_PARITY
    : FE_BIT_NONE;
    return FE_BIT_NONE;
    case 's' :
    if (!strcmp(s, "stdc_first_leading_one")) {
      if (bits)
      *bits = 0;
      if (rank)
      *rank = 0;
      return FE_BIT_FIRST_LEADING_ONE;
    }
    return FE_BIT_NONE;
    default :
    return FE_BIT_NONE;
  }
}

static inline FeBitOp fe_bit_intrinsic(const char *name, unsigned *bits,
                                       unsigned *rank) {
  if (strncmp(name, "__builtin_", 10))
  return FE_BIT_NONE;
  return fe_bit_intrinsic_suffix(name + 10, bits, rank);
}

#endif
